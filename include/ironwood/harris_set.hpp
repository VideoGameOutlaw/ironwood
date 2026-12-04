// A lock-free ordered set of 64-bit integers on the Harris-Michael list (ordered_list.hpp).
// Operations are O(n); this is the building block for so_map and a reference structure for
// the checkers, not a fast set.
#pragma once
#include <cstdint>

#include "ironwood/ordered_list.hpp"
#include "ironwood/policy.hpp"

namespace iw {

template <class D>
class harris_set {
  template <class U>
  using atomic = typename D::template atomic<U>;

 public:
  struct node {
    atomic<std::uintptr_t> next{0};
    std::uint64_t okey = 0;
    std::uint64_t key = 0;
    std::int64_t value = 0;  // the user key, for display
    node() = default;
    node(std::uint64_t k, std::int64_t v) : okey(k), key(k), value(v) {}
  };
  using core = detail::list_core<node, D>;

  explicit harris_set(D& d) : d_(d) {}
  harris_set(const harris_set&) = delete;
  harris_set& operator=(const harris_set&) = delete;
  ~harris_set() {
    if (d_.quarantine()) return;
    node* n = core::ptr(detail::peek(head_));
    while (n) {
      node* next = core::ptr(detail::peek(n->next));
      d_.discard(n);
      n = next;
    }
  }

  bool insert(std::int64_t k) {
    typename D::guard g(d_);
    bool added = false;
    std::uint64_t o = order(k);
    core::insert(d_, g, head_, o, o, [&] { return d_.template create<node>(o, k); }, added);
    return added;
  }
  bool remove(std::int64_t k) {
    typename D::guard g(d_);
    std::uint64_t o = order(k);
    return core::remove(d_, g, head_, o, o);
  }
  bool contains(std::int64_t k) {
    typename D::guard g(d_);
    typename core::position p;
    std::uint64_t o = order(k);
    return core::find(d_, g, head_, o, o, p);
  }

  const atomic<std::uintptr_t>& head_link() const noexcept { return head_; }

 private:
  static std::uint64_t order(std::int64_t k) noexcept {
    return static_cast<std::uint64_t>(k) ^ (std::uint64_t{1} << 63);
  }
  D& d_;
  atomic<std::uintptr_t> head_{0};
};

}  // namespace iw
