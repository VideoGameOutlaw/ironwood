// No deferred reclamation at all: a retired node is freed at once and its memory is handed
// out again by the next create (LIFO). This is deliberately unsafe. It exists so the planted
// ABA bug in the Treiber stack can be reproduced: with a node's address reused while another
// thread still holds it, a compare-and-swap on the top pointer succeeds when it should fail.
#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>

#include "ironwood/order.hpp"
#include "ironwood/policy.hpp"
#include "ironwood/reclaim/heap.hpp"

namespace iw {

template <class P = native_policy>
class immediate_domain {
 public:
  using policy = P;
  template <class T>
  using atomic = typename P::template atomic<T>;
  static constexpr const char* name = "none";

  immediate_domain() : heap_(heap_options{true, true}) {}

  class guard {
   public:
    explicit guard(immediate_domain&) {}
    template <class W>
    W protect(int, const atomic<W>& src, std::uintptr_t = 0) {
      // Acquire: pairs with the release that published the node.
      return src.load(mo::acquire);
    }
    template <class W>
    void set(int, W) noexcept {}
    void clear(int) noexcept {}
  };

  template <class N, class... A>
  N* create(A&&... args) {
    return heap_.template create<N>(std::forward<A>(args)...);
  }
  template <class N>
  void discard(N* n) {
    heap_.free(n);
  }
  template <class N>
  void retire(N* n) {
    heap_.free(n);
  }
  void collect() {}
  std::size_t pending() const noexcept { return 0; }
  std::size_t double_frees() const noexcept { return 0; }
  bool quarantine() const noexcept { return true; }

 private:
  node_heap heap_;
};

}  // namespace iw
