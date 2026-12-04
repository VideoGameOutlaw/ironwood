// Hazard pointers (Michael 2004, "Hazard pointers: safe memory reclamation for lock-free
// objects").
//
// Each thread owns K single-writer slots. Before dereferencing a shared pointer a thread
// publishes it in a slot and then re-reads the location it came from: if the location still
// holds the pointer, the node was reachable after the publication became visible, so any
// thread that unlinks it later will see the hazard when it scans. A retiring thread frees a
// node only if no slot holds it.
//
// Unlike EBR, a stalled thread pins at most K nodes, but every traversal step costs a store,
// a fence and a re-load.
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <vector>

#include "ironwood/order.hpp"
#include "ironwood/plant.hpp"
#include "ironwood/policy.hpp"
#include "ironwood/reclaim/heap.hpp"
#include "ironwood/thread_slot.hpp"

namespace iw {

struct hp_options {
  heap_options heap{};
  std::size_t scan_every = 64;  // retired nodes per thread before a scan
};

template <class P = native_policy>
class hp_domain {
 private:
  struct record;

 public:
  using policy = P;
  template <class T>
  using atomic = typename P::template atomic<T>;
  static constexpr const char* name = "hp";
  static constexpr int slots = 3;

  explicit hp_domain(hp_options o = {}) : opt_(o), heap_(o.heap) {}
  hp_domain(const hp_domain&) = delete;
  hp_domain& operator=(const hp_domain&) = delete;
  ~hp_domain() {
    for (auto& r : records_)
      for (auto& item : r.retired) item.free(heap_, item.node);
  }

  class guard {
   public:
    explicit guard(hp_domain& d) : rec_(d.enter()) {}
    ~guard() {
      [[maybe_unused]] typename P::quiet_scope quiet;
      // Release: our reads of a node happen before a scanner that no longer sees the hazard
      // (it loads the slots after a seq_cst fence) frees it.
      for (auto& h : rec_.hp) h.store(nullptr, mo::release);
    }
    guard(const guard&) = delete;
    guard& operator=(const guard&) = delete;

    // Loads src, publishes the pointer it holds (low bits in `mask` cleared) in slot i, and
    // retries until a re-read of src confirms the value. Returns the confirmed value.
    template <class W>
    W protect(int i, const atomic<W>& src, std::uintptr_t mask = 0) {
      // Relaxed: this value is only a candidate; the acquire re-read below confirms it.
      W w = src.load(mo::relaxed);
      for (;;) {
        publish(i, w, mask);
        if (planted(plant::hp_no_validate)) return w;
        // Acquire: pairs with the release that published the node, so its fields are
        // visible; it also comes after the seq_cst fence in publish(), so a scanner that
        // retired the node after this read sees our hazard.
        W again = src.load(mo::acquire);
        if (again == w) return w;
        w = again;
      }
    }
    // Copies an already protected pointer into another slot (no validation needed: the
    // source slot keeps protecting it while we copy).
    template <class W>
    void set(int i, W w, std::uintptr_t mask = 0) {
      // Release is enough: the node is already protected by another slot of ours, so the
      // store-load barrier is not needed here.
      rec_.hp[i].store(to_ptr(w, mask), mo::release);
    }
    void clear(int i) { rec_.hp[i].store(nullptr, mo::release); }

   private:
    template <class W>
    static void* to_ptr(W w, std::uintptr_t mask) noexcept {
      if constexpr (std::is_pointer_v<W>)
        return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(w) & ~mask);
      else
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(w) & ~mask);
    }
    template <class W>
    void publish(int i, W w, std::uintptr_t mask) {
      // Store + seq_cst fence: the store-load barrier between publishing the hazard and
      // re-reading the source. Without it the re-read could be satisfied before the hazard is
      // visible to a scanner (the classic hazard pointer requirement).
      // Release, not relaxed: this store overwrites the slot's previous hazard. A scanner that
      // reads the new value (acquire) and so frees the node the slot used to protect must see
      // our reads of that node as finished; a relaxed overwrite would not order them (load to
      // store reordering is allowed on arm64). Folly's hazptr reset uses release for the same
      // reason.
      rec_.hp[i].store(to_ptr(w, mask), mo::release);
      P::fence(mo::seq_cst);
    }
    record& rec_;
  };

  template <class N, class... A>
  N* create(A&&... args) {
    return heap_.template create<N>(std::forward<A>(args)...);
  }
  template <class N>
  void discard(N* n) {
    if (!heap_.free(n)) note_double_free();
  }
  // Scans once scan_every nodes have been retired since the last scan. Counting from the last
  // scan rather than from zero matters when many nodes stay protected: otherwise, once the
  // nodes kept by a scan reach scan_every, every retire would scan all hazard slots again.
  template <class N>
  void retire(N* n) {
    record& r = records_[this_thread_slot()];
    r.retired.push_back(item{n, [](node_heap& h, void* p) { return h.free(static_cast<N*>(p)); }});
    if (r.retired.size() >= r.kept + opt_.scan_every) collect();
  }

  // Frees every node retired by this thread that no hazard slot holds.
  void collect() {
    record& r = records_[this_thread_slot()];
    // seq_cst fence: pairs with the fence in publish(). Our unlink of each retired node
    // happened before this point, so a thread whose re-read missed the unlink published its
    // hazard before our loads below.
    P::fence(mo::seq_cst);
    std::vector<void*> hazards;
    // Only slots that have entered a guard of this domain can hold a hazard.
    std::size_t n = used_.bound();
    for (std::size_t t = 0; t < n; ++t)
      for (auto& h : records_[t].hp) {
        // Acquire: pairs with every release store to a slot (publish, set, clear, ~guard), so
        // a reader's last accesses happen before we free the node it just stopped protecting.
        void* p = h.load(mo::acquire);
        if (p) hazards.push_back(p);
      }
    std::sort(hazards.begin(), hazards.end());
    std::size_t keep = 0;
    for (std::size_t i = 0; i < r.retired.size(); ++i) {
      item it = r.retired[i];
      if (std::binary_search(hazards.begin(), hazards.end(), it.node))
        r.retired[keep++] = it;
      else if (!it.free(heap_, it.node))
        note_double_free();
    }
    r.retired.resize(keep);
    r.kept = keep;
  }

  std::size_t pending() const noexcept {
    std::size_t n = 0;
    for (auto& r : records_) n += r.retired.size();
    return n;
  }
  std::size_t double_frees() const noexcept { return double_frees_.load(std::memory_order_relaxed); }
  bool quarantine() const noexcept { return heap_.quarantine(); }
  // The pointer held in hazard slot i of a thread slot (for drawing state).
  const void* hazard_addr(std::size_t slot, int i) const noexcept {
    return &records_[slot].hp[static_cast<std::size_t>(i)];
  }
  const void* hazard_peek(std::size_t slot, int i) const noexcept {
    const auto& a = records_[slot].hp[static_cast<std::size_t>(i)];
    if constexpr (requires { a.peek(); })
      return a.peek();
    else
      return a.load(std::memory_order_relaxed);
  }

 private:
  struct item {
    void* node;
    bool (*free)(node_heap&, void*);
  };
  struct alignas(64) record {
    std::array<atomic<void*>, slots> hp{};
    std::vector<item> retired;
    std::size_t kept = 0;  // nodes the last scan could not free
  };
  record& enter() noexcept {
    std::size_t slot = this_thread_slot();
    used_.note(slot);
    return records_[slot];
  }
  void note_double_free() noexcept {
    // Relaxed: a diagnostic counter read after the threads are joined.
    double_frees_.fetch_add(1, mo::relaxed);
  }

  hp_options opt_;
  node_heap heap_;
  std::array<record, max_threads> records_{};
  slot_bound used_;
  std::atomic<std::size_t> double_frees_{0};
};

}  // namespace iw
