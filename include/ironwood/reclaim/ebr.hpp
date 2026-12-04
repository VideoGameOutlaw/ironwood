// Epoch-based reclamation (Fraser 2004, "Practical lock-freedom", section 5.2.3).
//
// A global epoch E counts up. A thread inside an operation announces the epoch it saw; a
// node unlinked from a structure is retired with the epoch current at that time. The global
// epoch advances from e to e+1 only when every announcing thread has announced e. So once E
// has reached r+2, every thread that might have seen a node retired at r has left its
// critical section, and the node can be freed.
//
// Readers pay one store and one fence per operation, nothing per node. The cost is that one
// stalled thread inside a critical section stops all reclamation.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "ironwood/order.hpp"
#include "ironwood/policy.hpp"
#include "ironwood/reclaim/heap.hpp"
#include "ironwood/thread_slot.hpp"

namespace iw {

struct ebr_options {
  heap_options heap{};
  std::size_t advance_every = 64;  // retires between attempts to advance the epoch
};

template <class P = native_policy>
class ebr_domain {
 private:
  struct record;

 public:
  using policy = P;
  template <class T>
  using atomic = typename P::template atomic<T>;
  static constexpr const char* name = "ebr";

  explicit ebr_domain(ebr_options o = {}) : opt_(o), heap_(o.heap) {}
  ebr_domain(const ebr_domain&) = delete;
  ebr_domain& operator=(const ebr_domain&) = delete;
  ~ebr_domain() {
    // Quiescent: no thread may be inside a guard. Free everything still in limbo.
    for (auto& r : records_)
      for (auto& item : r.limbo) item.free(heap_, item.node);
  }

  class guard {
   public:
    explicit guard(ebr_domain& d) : d_(d), rec_(d.enter()) {
      // seq_cst: this load takes part in the single order S that the retire-side argument
      // relies on (an advance we read is ordered before our fence, and so before any retire
      // whose fence follows ours). On x86 it is a plain load.
      std::uint64_t e = d_.epoch_.load(mo::seq_cst);
      // Store + seq_cst fence: together they form the store-load barrier that keeps a
      // reclaimer from missing our announcement while we read nodes it is about to free.
      // Release, not relaxed: an advancer may read this announcement instead of the 0 stored
      // when our previous critical section ended, and since C++20 a later store by the same
      // thread no longer continues that store's release sequence. Release here orders the
      // previous section's reads of nodes before any free that follows the advance (on arm64
      // the reads could otherwise still be pending when the new announcement is visible).
      rec_.local.store((e << 1) | 1, mo::release);
      P::fence(mo::seq_cst);
    }
    ~guard() {
      [[maybe_unused]] typename P::quiet_scope quiet;
      // Release: every read of a node made in this critical section happens before a
      // reclaimer that observes us inactive (with acquire) frees that node.
      rec_.local.store(0, mo::release);
    }
    guard(const guard&) = delete;
    guard& operator=(const guard&) = delete;

    // Under EBR a guard protects everything; protect is just a load. Acquire pairs with the
    // release (or acq_rel) operation that published the pointer, so the node's fields are
    // visible.
    template <class W>
    W protect(int, const atomic<W>& src, std::uintptr_t = 0) {
      return src.load(mo::acquire);
    }
    template <class W>
    void set(int, W) noexcept {}
    void clear(int) noexcept {}

   private:
    ebr_domain& d_;
    record& rec_;
  };

  template <class N, class... A>
  N* create(A&&... args) {
    return heap_.template create<N>(std::forward<A>(args)...);
  }

  // A node that was never published can be freed at once.
  template <class N>
  void discard(N* n) {
    if (!heap_.free(n)) note_double_free();
  }

  // Called by a thread that has just unlinked n (inside or outside a guard).
  template <class N>
  void retire(N* n) {
    record& r = records_[this_thread_slot()];
    // Tag the node with the global epoch, read after a seq_cst fence that follows the unlink
    // (as crossbeam-epoch does). With the seq_cst load in guard() and the seq_cst advance, a
    // reader that could still see the node linked has announced at most this epoch, so the
    // epoch cannot reach tag + 2 while that reader is active (argument in docs/DESIGN.md).
    P::fence(mo::seq_cst);
    std::uint64_t e = epoch_.load(mo::seq_cst);
    r.limbo.push_back(item{n, e, [](node_heap& h, void* p) { return h.free(static_cast<N*>(p)); }});
    if (++r.since_advance >= opt_.advance_every) {
      r.since_advance = 0;
      collect();
    }
  }

  // Tries to advance the epoch, then frees this thread's nodes that are two epochs old.
  void collect() {
    try_advance();
    record& r = records_[this_thread_slot()];
    // Acquire: pairs with the acq_rel CAS that advanced the epoch, which in turn saw every
    // announcing thread at the old epoch (see try_advance).
    std::uint64_t now = epoch_.load(mo::acquire);
    std::size_t keep = 0;
    for (std::size_t i = 0; i < r.limbo.size(); ++i) {
      item it = r.limbo[i];
      if (it.epoch + 2 <= now) {
        if (!it.free(heap_, it.node)) note_double_free();
      } else {
        r.limbo[keep++] = it;
      }
    }
    r.limbo.resize(keep);
  }

  std::size_t pending() const noexcept {
    std::size_t n = 0;
    for (auto& r : records_) n += r.limbo.size();
    return n;
  }
  std::size_t double_frees() const noexcept { return double_frees_.load(std::memory_order_relaxed); }
  bool quarantine() const noexcept { return heap_.quarantine(); }
  std::uint64_t epoch_peek() const noexcept { return peek(epoch_); }
  // Announced value of a slot: 0 when inactive, else (epoch << 1) | 1.
  std::uint64_t announced_peek(std::size_t slot) const noexcept { return peek(records_[slot].local); }
  const void* epoch_addr() const noexcept { return &epoch_; }
  const void* announced_addr(std::size_t slot) const noexcept { return &records_[slot].local; }

 private:
  struct item {
    void* node;
    std::uint64_t epoch;
    bool (*free)(node_heap&, void*);
  };
  struct alignas(64) record {
    atomic<std::uint64_t> local{0};
    std::size_t since_advance = 0;
    std::vector<item> limbo;
  };

  record& enter() noexcept {
    std::size_t slot = this_thread_slot();
    used_.note(slot);
    return records_[slot];
  }

  template <class A>
  static std::uint64_t peek(const A& a) noexcept {
    if constexpr (requires { a.peek(); })
      return a.peek();
    else
      return a.load(std::memory_order_relaxed);
  }

  void note_double_free() noexcept {
    // Relaxed: a diagnostic counter read after the threads are joined.
    double_frees_.fetch_add(1, mo::relaxed);
  }

  void try_advance() {
    // Read the epoch first, with seq_cst, and only then fence and scan (crossbeam-epoch's
    // order). The other order (fence, then load) let an advancer read an epoch written after a
    // retire and still miss the announcement of a reader that holds the retired node: the
    // fence only says that one of the two fences comes first, and a fence that precedes the
    // reader's says nothing about loads after it. With the load first: if we read e, written
    // by an advance whose CAS follows a retire's epoch load in S, then that retire's fence,
    // and the fence of any reader that could still see the node, precede our load and so our
    // fence, and the scan below sees that reader's announcement (DESIGN.md has the argument).
    std::uint64_t e = epoch_.load(mo::seq_cst);
    // seq_cst fence: the other half of the store-load barrier in guard(). Either we see a
    // thread's announcement, or that thread's later loads see every unlink we did before.
    P::fence(mo::seq_cst);
    // Only slots that have entered a guard of this domain can hold an announcement.
    std::size_t n = used_.bound();
    for (std::size_t i = 0; i < n; ++i) {
      // Acquire: pairs with the release in ~guard so reads of the departing thread happen
      // before our frees.
      std::uint64_t a = records_[i].local.load(mo::acquire);
      if ((a & 1) && (a >> 1) != e) return;
    }
    // seq_cst: part of the order S used by the safety argument; it also releases our scan to
    // threads that read the new epoch in collect(). Failure is fine: another thread advanced.
    epoch_.compare_exchange_strong(e, e + 1, mo::seq_cst, mo::relaxed);
  }

  ebr_options opt_;
  node_heap heap_;
  atomic<std::uint64_t> epoch_{2};
  std::array<record, max_threads> records_{};
  slot_bound used_;
  std::atomic<std::size_t> double_frees_{0};
};

}  // namespace iw
