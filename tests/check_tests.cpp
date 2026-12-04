// Known truths for the linearizability checker.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#include "harness.hpp"
#include "ironwood/check/linearizability.hpp"
#include "ironwood/sim/strategies.hpp"

using namespace iw::check;

namespace {
op o(int th, op_type t, std::int64_t a, bool ok, std::int64_t v, std::uint64_t c, std::uint64_t r) {
  op x;
  x.thread = th;
  x.type = t;
  x.arg = a;
  x.ok = ok;
  x.value = v;
  x.call = c;
  x.ret = r;
  return x;
}
}  // namespace

TEST(checker_queue_order) {
  model q{model_kind::queue};
  // enq(1) finishes before enq(2) starts, so a dequeue must see 1 first.
  std::vector<op> bad{o(0, op_type::enq, 1, true, 0, 1, 2), o(1, op_type::enq, 2, true, 0, 3, 4),
                      o(0, op_type::deq, 0, true, 2, 5, 6)};
  CHECK(!check(bad, q).linearizable);
  // Overlapping enqueues may take effect in either order.
  std::vector<op> ok{o(0, op_type::enq, 1, true, 0, 1, 4), o(1, op_type::enq, 2, true, 0, 2, 3),
                     o(0, op_type::deq, 0, true, 2, 5, 6)};
  result r = check(ok, q);
  CHECK(r.linearizable);
  CHECK_EQ(r.order.size(), std::size_t{3});
  CHECK_EQ(r.order.front(), std::size_t{1});  // enq(2) first
  // An empty dequeue overlapping an enqueue is fine; after it, it is not.
  std::vector<op> e1{o(0, op_type::enq, 1, true, 0, 1, 4), o(1, op_type::deq, 0, false, 0, 2, 3)};
  CHECK(check(e1, q).linearizable);
  std::vector<op> e2{o(0, op_type::enq, 1, true, 0, 1, 2), o(1, op_type::deq, 0, false, 0, 3, 4)};
  CHECK(!check(e2, q).linearizable);
}

TEST(checker_stack_set_map) {
  model st{model_kind::stack};
  std::vector<op> s1{o(0, op_type::push, 1, true, 0, 1, 2), o(0, op_type::push, 2, true, 0, 3, 4),
                     o(1, op_type::pop, 0, true, 1, 5, 6)};
  CHECK(!check(s1, st).linearizable);
  s1[2].value = 2;
  CHECK(check(s1, st).linearizable);

  model se{model_kind::set};
  std::vector<op> s2{o(0, op_type::insert, 4, true, 0, 1, 2), o(1, op_type::contains, 4, false, 0, 3, 4)};
  CHECK(!check(s2, se).linearizable);
  s2[1].call = 1;  // overlapping: contains can go first
  CHECK(check(s2, se).linearizable);
  std::vector<op> s3{o(0, op_type::insert, 4, true, 0, 1, 3), o(1, op_type::insert, 4, true, 0, 2, 4)};
  CHECK(!check(s3, se).linearizable);  // two successful inserts of one key

  model mp{model_kind::map};
  op put = o(0, op_type::put, 1, true, 0, 1, 2);
  put.arg2 = 10;
  std::vector<op> m1{put, o(1, op_type::get, 1, true, 11, 3, 4)};
  CHECK(!check(m1, mp).linearizable);
  m1[1].value = 10;
  CHECK(check(m1, mp).linearizable);
}

TEST(checker_bounded_queue_spurious) {
  model strict{model_kind::bounded_queue, 2, false};
  model loose{model_kind::bounded_queue, 2, true};
  std::vector<op> h{o(0, op_type::enq, 1, true, 0, 1, 2), o(0, op_type::enq, 2, false, 0, 3, 4)};
  CHECK(!check(h, strict).linearizable);  // not full yet
  CHECK(check(h, loose).linearizable);
  h.push_back(o(0, op_type::enq, 3, true, 0, 5, 6));
  h.push_back(o(0, op_type::enq, 4, true, 0, 7, 8));
  CHECK(!check(h, loose).linearizable);  // three elements in a queue of two
}

TEST(checker_long_sequential_history) {
  // A long sequential queue history is linearizable, and corrupting one result breaks it.
  iw::sim::rng g(7);
  std::vector<op> h;
  std::vector<std::int64_t> q;
  std::uint64_t t = 1;
  for (int i = 0; i < 400; ++i) {
    if (g.below(2) == 0 || q.empty()) {
      h.push_back(o(0, op_type::enq, i, true, 0, t, t + 1));
      q.push_back(i);
    } else {
      h.push_back(o(0, op_type::deq, 0, true, q.front(), t, t + 1));
      q.erase(q.begin());
    }
    t += 2;
  }
  CHECK(check(h, model{model_kind::queue}).linearizable);
  for (auto& x : h)
    if (x.type == op_type::deq) {
      x.value += 1000;
      break;
    }
  CHECK(!check(h, model{model_kind::queue}).linearizable);
}

TEST(checker_shrink_keeps_violation) {
  model se{model_kind::set};
  std::vector<op> h{o(0, op_type::insert, 1, true, 0, 1, 2),   o(0, op_type::insert, 3, true, 0, 3, 4),
                    o(1, op_type::insert, 4, true, 0, 5, 10),  o(2, op_type::remove, 3, true, 0, 6, 11),
                    o(1, op_type::remove, 1, true, 0, 12, 13), o(2, op_type::contains, 4, false, 0, 14, 15)};
  CHECK(!check(h, se).linearizable);
  std::vector<std::size_t> w = shrink(h, se);
  std::vector<op> sub;
  for (auto i : w) sub.push_back(h[i]);
  CHECK(!check(sub, se).linearizable);
  // insert(4) and contains(4) are the violation; the key-1 and key-3 groups are not needed.
  CHECK_EQ(w.size(), std::size_t{2});
  CHECK(w.size() == 2 && h[w[0]].arg == 4 && h[w[1]].arg == 4);
}

TEST(checker_pending_operations) {
  model q{model_kind::queue};
  // A pending enqueue may have taken effect: a later dequeue can return its value.
  op pend = o(0, op_type::enq, 1, false, 0, 1, 0);
  pend.pending = true;
  std::vector<op> h{pend, o(1, op_type::deq, 0, true, 1, 2, 3)};
  CHECK(check(h, q).linearizable);
  // ... or not: an empty dequeue is fine too.
  h[1] = o(1, op_type::deq, 0, false, 0, 2, 3);
  CHECK(check(h, q).linearizable);
  // A pending dequeue may have taken the only element, explaining a later empty dequeue.
  op pdeq = o(1, op_type::deq, 0, false, 0, 3, 0);
  pdeq.pending = true;
  std::vector<op> h2{o(0, op_type::enq, 1, true, 0, 1, 2), pdeq, o(0, op_type::deq, 0, false, 0, 4, 5)};
  CHECK(check(h2, q).linearizable);
  // But it cannot take effect before it was called.
  h2[1].call = 6;
  CHECK(!check(h2, q).linearizable);
  // A value nobody enqueued stays impossible.
  std::vector<op> h3{pend, o(1, op_type::deq, 0, true, 2, 2, 3)};
  CHECK(!check(h3, q).linearizable);
}

namespace {

// An independent sequential specification and a brute-force search over every order of every
// subset of pending operations, for comparison with check() on small random histories.
struct oracle {
  model m;
  std::vector<op> h;
  std::vector<bool> used;

  // Applies o (with result res_ok / res_value) to s; false if illegal.
  bool apply(std::vector<std::int64_t>& s, const op& x, bool ok, std::int64_t value) const {
    switch (x.type) {
      case op_type::enq:
        if (!ok) return m.kind == model_kind::bounded_queue && (m.spurious_failures || s.size() >= m.capacity);
        if (m.kind == model_kind::bounded_queue && s.size() >= m.capacity) return false;
        s.push_back(x.arg);
        return true;
      case op_type::deq:
        if (!ok) return s.empty() || (m.kind == model_kind::bounded_queue && m.spurious_failures);
        if (s.empty() || s.front() != value) return false;
        s.erase(s.begin());
        return true;
      case op_type::push: s.push_back(x.arg); return ok;
      case op_type::pop:
        if (!ok) return s.empty();
        if (s.empty() || s.back() != value) return false;
        s.pop_back();
        return true;
      default: break;
    }
    // set and map: s holds keys (set) or key, value pairs (map), unordered
    bool map = m.kind == model_kind::map;
    std::size_t w = map ? 2 : 1, at = s.size();
    for (std::size_t i = 0; i < s.size(); i += w)
      if (s[i] == x.arg) at = i;
    bool present = at < s.size();
    switch (x.type) {
      case op_type::insert:
      case op_type::put:
        if (ok == present) return false;
        if (ok) {
          s.push_back(x.arg);
          if (map) s.push_back(x.arg2);
        }
        return true;
      case op_type::remove:
      case op_type::erase:
        if (ok != present) return false;
        if (ok) s.erase(s.begin() + static_cast<std::ptrdiff_t>(at), s.begin() + static_cast<std::ptrdiff_t>(at + w));
        return true;
      case op_type::contains: return ok == present;
      case op_type::get: return ok == present && (!ok || s[at + 1] == value);
      default: return false;
    }
  }

  bool search(const std::vector<std::int64_t>& s) {
    bool all_done = true;
    for (std::size_t i = 0; i < h.size(); ++i)
      if (!used[i] && !h[i].pending) all_done = false;
    if (all_done) return true;  // pending operations left over never took effect
    for (std::size_t i = 0; i < h.size(); ++i) {
      if (used[i]) continue;
      bool ready = true;  // every operation that returned before i was called is placed
      for (std::size_t k = 0; k < h.size(); ++k)
        if (!used[k] && k != i && !h[k].pending && h[k].ret < h[i].call) ready = false;
      if (!ready) continue;
      used[i] = true;
      if (h[i].pending) {
        // any result: try every outcome the values in play allow
        for (int ok = 0; ok < 2; ++ok)
          for (std::int64_t v = 0; v < 4; ++v) {
            auto ns = s;
            if (apply(ns, h[i], ok != 0, v) && search(ns)) return true;
          }
      } else {
        auto ns = s;
        if (apply(ns, h[i], h[i].ok, h[i].value) && search(ns)) return true;
      }
      used[i] = false;
    }
    return false;
  }
  bool run() {
    used.assign(h.size(), false);
    return search({});
  }
};

// Random small history for model m: random intervals, results from a random legal order
// (linearization points inside the intervals), then sometimes one result corrupted.
std::vector<op> random_history(iw::sim::rng& g, const model& m) {
  std::size_t n = 2 + g.below(5);
  std::vector<op> h(n);
  std::vector<std::uint64_t> point(n);
  for (std::size_t i = 0; i < n; ++i) {
    op& x = h[i];
    x.thread = static_cast<int>(i);
    std::uint64_t c = g.below(3);
    switch (m.kind) {
      case model_kind::queue:
      case model_kind::bounded_queue: x.type = c ? op_type::enq : op_type::deq; break;
      case model_kind::stack: x.type = c ? op_type::push : op_type::pop; break;
      case model_kind::set: x.type = c == 0 ? op_type::insert : c == 1 ? op_type::remove : op_type::contains; break;
      case model_kind::map: x.type = c == 0 ? op_type::put : c == 1 ? op_type::erase : op_type::get; break;
    }
    x.arg = 1 + static_cast<std::int64_t>(g.below(3));
    x.arg2 = static_cast<std::int64_t>(g.below(3));
    x.call = 1 + g.below(12);
    x.ret = x.call + g.below(6);  // equal stamps allowed: such operations overlap
    point[i] = x.call * 2 + g.below(2);
    x.pending = g.below(6) == 0;
  }
  // Results from executing in linearization-point order with a real specification.
  std::vector<std::size_t> idx(n);
  for (std::size_t i = 0; i < n; ++i) idx[i] = i;
  for (std::size_t i = 1; i < n; ++i)
    for (std::size_t k = i; k > 0 && point[idx[k]] < point[idx[k - 1]]; --k) std::swap(idx[k], idx[k - 1]);
  oracle legal{m, {}, {}};
  std::vector<std::int64_t> s;
  for (std::size_t i : idx) {
    op& x = h[i];
    bool done = false;
    for (int ok = 1; ok >= 0 && !done; --ok)
      for (std::int64_t v = 0; v < 4 && !done; ++v) {
        auto ns = s;
        if (legal.apply(ns, x, ok != 0, v)) {
          x.ok = ok != 0;
          x.value = x.ok ? v : 0;
          s = ns;
          done = true;
        }
      }
  }
  if (g.below(3) == 0) {
    op& x = h[g.below(n)];
    x.ok = !x.ok;
    x.value = static_cast<std::int64_t>(g.below(4));
  }
  return h;
}

const model models[] = {{model_kind::queue}, {model_kind::stack}, {model_kind::set}, {model_kind::map},
                        {model_kind::bounded_queue, 2, false}, {model_kind::bounded_queue, 1, true}};

}  // namespace

TEST(checker_matches_bruteforce_oracle) {
  iw::sim::rng g(2024);
  int disagree = 0, yes = 0, no = 0;
  for (const model& m : models)
    for (int i = 0; i < 4000; ++i) {
      std::vector<op> h = random_history(g, m);
      oracle br{m, h, {}};
      bool want = br.run();
      result r = check(h, m);
      if (r.linearizable != want) {
        if (disagree++ < 3) std::printf("  disagreement: model %s, %zu ops\n", model_name(m.kind), h.size());
      }
      (want ? yes : no)++;
    }
  CHECK_EQ(disagree, 0);
  CHECK(yes > 2000 && no > 2000);  // both outcomes well represented
}

TEST(checker_shrink_is_minimal) {
  // For random failing histories: the witness still fails, and removing any one operation the
  // shrinker may remove makes it linearizable (or is not allowed).
  auto is_write = [](op_type t) {
    return t == op_type::enq || t == op_type::push || t == op_type::insert || t == op_type::remove ||
           t == op_type::put || t == op_type::erase;
  };
  auto refers = [](const op& w, const op& x) {
    if (x.type == op_type::deq || x.type == op_type::pop) return x.ok && x.value == w.arg;
    if (x.type == op_type::enq || x.type == op_type::push) return false;
    return x.arg == w.arg;
  };
  iw::sim::rng g(77);
  int shrunk = 0, not_failing = 0, not_minimal = 0;
  for (const model& m : models)
    for (int i = 0; i < 3000; ++i) {
      std::vector<op> h = random_history(g, m);
      for (int extra = 0; extra < 2; ++extra) {  // longer histories: append a second batch later in time
        std::vector<op> more = random_history(g, m);
        for (op& x : more) {
          x.call += 20 * static_cast<std::uint64_t>(extra + 1);
          x.ret += 20 * static_cast<std::uint64_t>(extra + 1);
          x.thread += 10;
          x.arg += 3;
          if (x.type == op_type::deq || x.type == op_type::pop) x.value += x.ok ? 3 : 0;
          h.push_back(x);
        }
      }
      if (check(h, m).linearizable) continue;
      ++shrunk;
      std::vector<std::size_t> w = shrink(h, m);
      std::vector<op> sub;
      for (auto k : w) sub.push_back(h[k]);
      if (check(sub, m).linearizable) ++not_failing;
      for (std::size_t c = 0; c < w.size(); ++c) {
        bool needed = false;
        if (is_write(h[w[c]].type))
          for (std::size_t k = 0; k < w.size(); ++k)
            if (k != c && refers(h[w[c]], h[w[k]])) needed = true;
        if (needed) continue;
        std::vector<op> less;
        for (std::size_t k = 0; k < w.size(); ++k)
          if (k != c) less.push_back(h[w[k]]);
        if (!check(less, m).linearizable) {
          ++not_minimal;
          break;
        }
      }
    }
  CHECK(shrunk > 1000);
  CHECK_EQ(not_failing, 0);
  CHECK_EQ(not_minimal, 0);
}
