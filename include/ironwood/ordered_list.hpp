// The Harris-Michael lock-free ordered linked list (Harris 2001, "A pragmatic implementation
// of non-blocking linked-lists"; Michael 2002, "High performance dynamic lock-free hash
// tables and list-based sets"), shared by harris_set and so_map.
//
// Removal is two steps: first set the low bit of the victim's next field (the mark), which
// linearizes the removal and freezes the field, then CAS the predecessor past it. A marked
// node can no longer get a successor, so a concurrent insert after it fails its CAS and
// retries. Traversals unlink any marked node they meet. Michael's form of the traversal
// re-validates the predecessor after protecting each node, which makes it safe with hazard
// pointers (three slots: next, cur, prev) as well as with epochs.
//
// Nodes are ordered by the pair (okey, key). The set stores a sign-flipped key in both; the
// split-ordered map stores the bit-reversed hash in okey and the user key in key.
#pragma once
#include <cstdint>

#include "ironwood/order.hpp"
#include "ironwood/plant.hpp"
#include "ironwood/policy.hpp"

namespace iw::detail {

template <class Node, class D>
struct list_core {
  using word = std::uintptr_t;
  using link = typename D::template atomic<word>;
  using guard = typename D::guard;

  static bool marked(word w) noexcept { return (w & 1) != 0; }
  static Node* ptr(word w) noexcept { return reinterpret_cast<Node*>(w & ~word{1}); }
  static word bits(const Node* n) noexcept { return reinterpret_cast<word>(n); }
  static bool less(const Node* n, std::uint64_t okey, std::uint64_t key) noexcept {
    return n->okey < okey || (n->okey == okey && n->key < key);
  }

  struct position {
    link* prev;
    Node* cur;   // first node not less than the target, or null
    Node* next;  // cur's successor (unmarked) when cur is non-null
  };

  // Positions on (okey, key) starting from the link `head`, unlinking marked nodes on the
  // way. Returns true if cur holds exactly the target. On return slot 1 protects cur and
  // slot 2 the node that owns *prev.
  static bool find(D& d, guard& g, link& head, std::uint64_t okey, std::uint64_t key, position& out) {
  retry:
    link* prev = &head;
    word cw = g.protect(1, *prev, 1);
    for (;;) {
      Node* cur = ptr(cw);
      if (cur == nullptr) {
        out = {prev, nullptr, nullptr};
        return false;
      }
      word nw = g.protect(0, cur->next, 1);
      // Acquire: confirms prev still links to cur unmarked, so cur was reachable after we
      // protected it and is not yet retired (Michael's validation step).
      if (prev->load(mo::acquire) != bits(cur)) goto retry;
      if (!marked(nw)) {
        if (!less(cur, okey, key)) {
          out = {prev, cur, ptr(nw)};
          return cur->okey == okey && cur->key == key;
        }
        prev = &cur->next;
        g.set(2, cur);
      } else {
        word expected = bits(cur);
        // Release: the successor we link in was acquired by protect(), and threads that
        // follow the new link must see its fields. Failure relaxed: we start over.
        if (prev->compare_exchange_strong(expected, nw & ~word{1}, mo::release, mo::relaxed))
          d.retire(cur);
        else
          goto retry;
      }
      cw = nw & ~word{1};
      g.set(1, ptr(cw));
    }
  }

  // Inserts the node made by make() unless the key is present. Returns the node that holds
  // the key afterwards (ours or the existing one; protected by slot 1) and whether we added it.
  template <class Make>
  static Node* insert(D& d, guard& g, link& head, std::uint64_t okey, std::uint64_t key, Make make,
                      bool& added) {
    Node* n = nullptr;
    for (;;) {
      position p;
      if (find(d, g, head, okey, key, p)) {
        if (n) d.discard(n);
        added = false;
        return p.cur;
      }
      if (!n) n = make();
      // Relaxed: n is private until the release CAS below publishes it.
      n->next.store(bits(p.cur), mo::relaxed);
      word expected = bits(p.cur);
      // Release: publishes n's key, value and next. Failure relaxed: find again.
      if (p.prev->compare_exchange_strong(expected, bits(n), mo::release, mo::relaxed)) {
        g.set(1, n);
        added = true;
        return n;
      }
    }
  }

  static bool remove(D& d, guard& g, link& head, std::uint64_t okey, std::uint64_t key) {
    for (;;) {
      position p;
      if (!find(d, g, head, okey, key, p)) return false;
      word nw = bits(p.next);
      if (planted(plant::list_no_mark)) {
        word expected = bits(p.cur);
        if (p.prev->compare_exchange_strong(expected, nw, mo::release, mo::relaxed)) {
          d.retire(p.cur);
          return true;
        }
        continue;
      }
      // The mark is the linearization point of a successful remove. acq_rel: acquire so the
      // successor we may link into prev is visible; release so a thread that sees the mark
      // and unlinks cur on our behalf is ordered after our reads of cur.
      if (!p.cur->next.compare_exchange_strong(nw, nw | 1, mo::acq_rel, mo::relaxed)) continue;
      word expected = bits(p.cur);
      if (p.prev->compare_exchange_strong(expected, nw, mo::release, mo::relaxed))
        d.retire(p.cur);
      else
        find(d, g, head, okey, key, p);  // let a traversal unlink (and retire) it
      return true;
    }
  }
};

}  // namespace iw::detail
