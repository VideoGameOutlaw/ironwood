// Treiber's lock-free stack (Treiber 1986, "Systems programming: coping with parallelism").
//
// A singly linked list whose top pointer is changed only by CAS. The classic hazard is ABA:
// pop reads top = A and A->next = B, another thread pops A and B and pushes a node that reuses
// A's address, and the first pop's CAS(A -> B) succeeds and installs a freed B. Ironwood
// prevents it through reclamation rather than tagged pointers: under ebr_domain or hp_domain
// a node cannot be freed, let alone reused, while a popping thread may still hold it.
#pragma once
#include <optional>
#include <type_traits>

#include "ironwood/order.hpp"
#include "ironwood/policy.hpp"

namespace iw {

template <class T, class D>
class treiber_stack {
  static_assert(std::is_trivially_copyable_v<T>, "values are copied out of protected nodes");
  template <class U>
  using atomic = typename D::template atomic<U>;

 public:
  struct node {
    atomic<node*> next{nullptr};
    T value{};
    node() = default;
    explicit node(T v) : value(v) {}
  };

  explicit treiber_stack(D& d) : d_(d) {}
  treiber_stack(const treiber_stack&) = delete;
  treiber_stack& operator=(const treiber_stack&) = delete;
  ~treiber_stack() {
    if (d_.quarantine()) return;
    node* n = detail::peek(top_);
    while (n) {
      node* next = detail::peek(n->next);
      d_.discard(n);
      n = next;
    }
  }

  void push(T v) {
    node* n = d_.template create<node>(v);
    // Relaxed: only the CAS below publishes n, and its expected value is re-read on failure.
    node* t = top_.load(mo::relaxed);
    for (;;) {
      // Relaxed: n is private until the release CAS publishes it together with this field.
      n->next.store(t, mo::relaxed);
      // Release: poppers that acquire top see n->value and n->next. Failure relaxed: t is
      // refreshed and n is still private.
      if (top_.compare_exchange_weak(t, n, mo::release, mo::relaxed)) return;
    }
  }

  std::optional<T> pop() {
    typename D::guard g(d_);
    for (;;) {
      node* t = g.protect(0, top_);
      if (!t) return std::nullopt;
      // Relaxed: next was written before t was published, and protect() acquired t.
      node* next = t->next.load(mo::relaxed);
      // Acquire on success is not needed for t (already acquired) but keeps the value read
      // below after the CAS that gives us ownership. Failure relaxed: we re-protect.
      if (top_.compare_exchange_weak(t, next, mo::acquire, mo::relaxed)) {
        T v = t->value;
        d_.retire(t);
        return v;
      }
    }
  }

  node* top_peek() const noexcept { return detail::peek(top_); }
  const atomic<node*>& top_link() const noexcept { return top_; }

 private:
  D& d_;
  atomic<node*> top_{nullptr};
};

}  // namespace iw
