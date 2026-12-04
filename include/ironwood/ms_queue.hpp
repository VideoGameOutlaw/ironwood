// Michael-Scott lock-free FIFO queue (Michael and Scott 1996, "Simple, fast, and practical
// non-blocking and blocking concurrent queue algorithms").
//
// A singly linked list with a dummy node at the head. Enqueue links a node after the last one
// with a CAS on its next field, then swings tail; any thread that finds tail lagging swings it
// on the enqueuer's behalf, which is what makes the queue lock-free. Dequeue swings head to
// head->next and returns that node's value; the old dummy is retired through the domain D
// (ebr_domain or hp_domain), which also rules out ABA on head and tail.
#pragma once
#include <optional>
#include <type_traits>

#include "ironwood/order.hpp"
#include "ironwood/plant.hpp"
#include "ironwood/policy.hpp"

namespace iw {

template <class T, class D>
class ms_queue {
  static_assert(std::is_trivially_copyable_v<T>, "values are copied out before the CAS");
  template <class U>
  using atomic = typename D::template atomic<U>;

 public:
  struct node {
    atomic<node*> next{nullptr};
    T value{};
    node() = default;
    explicit node(T v) : value(v) {}
  };

  explicit ms_queue(D& d) : d_(d) {
    node* dummy = d_.template create<node>();
    // Relaxed: the queue is not shared until the constructor returns, and handing it to other
    // threads (thread start, a release store) orders these stores before their use.
    head_.store(dummy, mo::relaxed);
    tail_.store(dummy, mo::relaxed);
  }
  ms_queue(const ms_queue&) = delete;
  ms_queue& operator=(const ms_queue&) = delete;
  ~ms_queue() {
    if (d_.quarantine()) return;  // the heap owns and frees every node
    node* n = detail::peek(head_);
    while (n) {
      node* next = detail::peek(n->next);
      d_.discard(n);
      n = next;
    }
  }

  void enqueue(T v) {
    node* n = d_.template create<node>(v);
    typename D::guard g(d_);
    for (;;) {
      node* t = g.protect(0, tail_);
      // Acquire: if next is non-null we may CAS it into tail, which hands it to dequeuers;
      // the chain enqueuer-release -> this acquire -> our release CAS keeps its value visible.
      node* next = t->next.load(mo::acquire);
      // Acquire: a consistency re-check of tail; nothing new is dereferenced on its result.
      if (t != tail_.load(mo::acquire)) continue;
      if (next == nullptr) {
        // Release: publishes n->value to whoever reads this link with acquire.
        // Failure relaxed: we retry from a fresh protected load.
        if (t->next.compare_exchange_strong(next, n, mo::release, mo::relaxed)) {
          // Release: tail readers dereference n. Failure is fine: someone helped already.
          tail_.compare_exchange_strong(t, n, mo::release, mo::relaxed);
          return;
        }
      } else if (!planted(plant::msq_no_help)) {
        // Help a lagging enqueuer. Release: next's contents were acquired above.
        tail_.compare_exchange_strong(t, next, mo::release, mo::relaxed);
      }
    }
  }

  std::optional<T> dequeue() {
    typename D::guard g(d_);
    for (;;) {
      node* h = g.protect(0, head_);
      // Acquire: if we swing tail to h->next below, the node must be fully visible.
      node* t = tail_.load(mo::acquire);
      node* next = g.protect(1, h->next);
      // Acquire: head unchanged means next has not been dequeued (and so not retired) after
      // we protected it; this is the check that makes slot 1 a valid hazard.
      if (h != head_.load(mo::acquire)) continue;
      if (next == nullptr) return std::nullopt;
      if (h == t) {
        // Tail lags behind a linked node: swing it before moving head past it, otherwise
        // head could overtake tail and tail would point at a retired node.
        tail_.compare_exchange_strong(t, next, mo::release, mo::relaxed);
        continue;
      }
      T v = next->value;  // read before the CAS: afterwards next is the dummy and is reusable
      // Release: the next dequeuer reads the new head and dereferences it. Failure relaxed.
      if (head_.compare_exchange_strong(h, next, mo::release, mo::relaxed)) {
        d_.retire(h);
        return v;
      }
    }
  }

  // Walk helpers for tests and the trace recorder (quiescent or parked threads only).
  node* head_peek() const noexcept { return detail::peek(head_); }
  node* tail_peek() const noexcept { return detail::peek(tail_); }
  const atomic<node*>& head_link() const noexcept { return head_; }
  const atomic<node*>& tail_link() const noexcept { return tail_; }

 private:
  D& d_;
  alignas(64) atomic<node*> head_{nullptr};
  alignas(64) atomic<node*> tail_{nullptr};
};

}  // namespace iw
