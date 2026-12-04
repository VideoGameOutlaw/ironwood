// Node allocation shared by all reclamation domains.
//
// Every node gets a small header in front of it that records whether it is live. In normal
// mode a freed node goes straight back to operator delete. In quarantine mode (for tests) a
// freed node is destroyed, its bytes are overwritten with 0xDD, and the memory is kept until
// the heap itself is destroyed: any later access reads poison, and an access through a
// hooked_atomic is reported as a use after free. Recycle mode (only for the planted ABA bug)
// keeps freed blocks in a LIFO pool and hands the same address out again on the next create.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "ironwood/thread_slot.hpp"

namespace iw {

struct heap_options {
  bool quarantine = false;
  bool recycle = false;  // implies quarantine
};

class node_heap {
 public:
  explicit node_heap(heap_options o = {}) : quarantine_(o.quarantine || o.recycle), recycle_(o.recycle) {
    if (quarantine_) tracked_.resize(max_threads);
  }
  node_heap(const node_heap&) = delete;
  node_heap& operator=(const node_heap&) = delete;
  ~node_heap() {
    for (auto& list : tracked_) {
      for (header* h : list) {
        if (h->state == live) h->destroy(payload(h));
        ::operator delete(static_cast<void*>(h), std::align_val_t{align});
      }
    }
  }

  bool quarantine() const noexcept { return quarantine_; }

  template <class N, class... A>
  N* create(A&&... args) {
    static_assert(alignof(N) <= align, "node over-aligned");
    header* h = nullptr;
    if (recycle_) {
      std::lock_guard<std::mutex> lock(pool_mutex_);
      // Oldest first (FIFO), so the first node freed is the first reused: that is what turns a
      // stale pointer into an ABA hit in the planted Treiber scenario.
      for (std::size_t i = 0; i < pool_.size(); ++i) {
        if (pool_[i]->size == sizeof(N)) {
          h = pool_[i];
          pool_.erase(pool_.begin() + static_cast<std::ptrdiff_t>(i));
          break;
        }
      }
    }
    bool fresh = h == nullptr;
    if (fresh) h = static_cast<header*>(::operator new(sizeof(header) + sizeof(N), std::align_val_t{align}));
    h->size = sizeof(N);
    h->destroy = [](void* p) { static_cast<N*>(p)->~N(); };
    N* n = ::new (payload(h)) N(std::forward<A>(args)...);
    h->state = live;
    if (quarantine_ && fresh) tracked_[this_thread_slot()].push_back(h);
    return n;
  }

  // Frees a node nobody can reach any more. Returns false on a double free.
  template <class N>
  bool free(N* n) noexcept {
    header* h = header_of(n);
    if (h->state != live) return false;
    if (!quarantine_) {
      n->~N();
      ::operator delete(static_cast<void*>(h), std::align_val_t{align});
      return true;
    }
    n->~N();
    std::memset(static_cast<void*>(n), 0xDD, sizeof(N));
    h->state = dead;
    if (recycle_) {
      std::lock_guard<std::mutex> lock(pool_mutex_);
      pool_.push_back(h);
    }
    return true;
  }

  // True when p is a node this heap has freed (quarantine mode only).
  static bool is_dead(const void* p) noexcept {
    return p != nullptr && header_of(p)->state == dead;
  }

 private:
  static constexpr std::size_t align = 16;
  static constexpr std::uint32_t live = 0x11FE11FEu;
  static constexpr std::uint32_t dead = 0xDEADDEADu;
  struct alignas(align) header {
    void (*destroy)(void*);
    std::size_t size;
    std::uint32_t state;
  };
  static void* payload(header* h) noexcept { return reinterpret_cast<char*>(h) + sizeof(header); }
  static header* header_of(const void* p) noexcept {
    return reinterpret_cast<header*>(const_cast<char*>(static_cast<const char*>(p)) - sizeof(header));
  }

  bool quarantine_;
  bool recycle_;
  std::vector<std::vector<header*>> tracked_;  // per thread slot, quarantine mode only
  std::mutex pool_mutex_;
  std::vector<header*> pool_;
};

}  // namespace iw
