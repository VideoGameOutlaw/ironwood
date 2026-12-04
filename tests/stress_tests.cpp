// Real threads: thousands of short concurrent histories checked for linearizability, plus
// volume runs that count every element. This is extra evidence; the deterministic explorer is
// what catches the planted bugs.
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "harness.hpp"
#include "ironwood/check/linearizability.hpp"
#include "ironwood/harris_set.hpp"
#include "ironwood/hooked_atomic.hpp"
#include "ironwood/ms_queue.hpp"
#include "ironwood/reclaim/ebr.hpp"
#include "ironwood/reclaim/hazard.hpp"
#include "ironwood/ring_queue.hpp"
#include "ironwood/sim/strategies.hpp"
#include "ironwood/so_map.hpp"
#include "ironwood/treiber_stack.hpp"

using namespace iw::check;
using jp = iw::jitter_policy;

namespace {

constexpr int histories = 1000;
constexpr int threads = 3;
constexpr int ops_per_thread = 4;

// Runs one short history: each thread draws ops with gen and applies them with apply. Call and
// return stamps come from one shared atomic counter, so real-time order is preserved.
std::vector<op> record(std::uint64_t seed, const std::function<op(iw::sim::rng&, int, int)>& gen,
                       const std::function<void(op&)>& apply) {
  std::atomic<std::uint64_t> clock{0};
  std::atomic<int> ready{0};
  std::vector<std::vector<op>> per(threads);
  std::vector<std::thread> ts;
  for (int t = 0; t < threads; ++t) {
    ts.emplace_back([&, t] {
      iw::jitter_hook::seed_thread(seed * 7 + static_cast<std::uint64_t>(t));
      iw::sim::rng g(seed * 131 + static_cast<std::uint64_t>(t));
      ready.fetch_add(1);
      while (ready.load() < threads) std::this_thread::yield();
      for (int i = 0; i < ops_per_thread; ++i) {
        op o = gen(g, t, i);
        o.thread = t;
        o.call = clock.fetch_add(1) + 1;
        apply(o);
        o.ret = clock.fetch_add(1) + 1;
        per[static_cast<std::size_t>(t)].push_back(o);
      }
    });
  }
  for (auto& th : ts) th.join();
  std::vector<op> h;
  for (auto& p : per) h.insert(h.end(), p.begin(), p.end());
  return h;
}

op mk(op_type t, std::int64_t a = 0, std::int64_t b = 0) {
  op o;
  o.type = t;
  o.arg = a;
  o.arg2 = b;
  return o;
}

template <class D>
int run_queue() {
  int bad = 0;
  for (int i = 0; i < histories; ++i) {
    D d({{true, false}, 1});
    iw::ms_queue<std::int64_t, D> q(d);
    auto h = record(
        static_cast<std::uint64_t>(i),
        [](iw::sim::rng& g, int t, int k) { return g.below(2) ? mk(op_type::enq, t * 10 + k) : mk(op_type::deq); },
        [&](op& o) {
          if (o.type == op_type::enq) {
            q.enqueue(o.arg);
            o.ok = true;
          } else {
            auto r = q.dequeue();
            o.ok = r.has_value();
            o.value = r.value_or(0);
          }
        });
    if (!check(h, model{model_kind::queue}).linearizable) ++bad;
  }
  return bad;
}

template <class D>
int run_stack() {
  int bad = 0;
  for (int i = 0; i < histories; ++i) {
    D d({{true, false}, 1});
    iw::treiber_stack<std::int64_t, D> s(d);
    auto h = record(
        static_cast<std::uint64_t>(i) + 5000,
        [](iw::sim::rng& g, int t, int k) { return g.below(2) ? mk(op_type::push, t * 10 + k) : mk(op_type::pop); },
        [&](op& o) {
          if (o.type == op_type::push) {
            s.push(o.arg);
            o.ok = true;
          } else {
            auto r = s.pop();
            o.ok = r.has_value();
            o.value = r.value_or(0);
          }
        });
    if (!check(h, model{model_kind::stack}).linearizable) ++bad;
  }
  return bad;
}

template <class D>
int run_set() {
  int bad = 0;
  for (int i = 0; i < histories; ++i) {
    D d({{true, false}, 1});
    iw::harris_set<D> s(d);
    auto h = record(
        static_cast<std::uint64_t>(i) + 9000,
        [](iw::sim::rng& g, int, int) {
          auto k = static_cast<std::int64_t>(g.below(4));
          std::uint64_t c = g.below(3);
          return mk(c == 0 ? op_type::insert : c == 1 ? op_type::remove : op_type::contains, k);
        },
        [&](op& o) {
          if (o.type == op_type::insert) o.ok = s.insert(o.arg);
          else if (o.type == op_type::remove) o.ok = s.remove(o.arg);
          else o.ok = s.contains(o.arg);
        });
    if (!check(h, model{model_kind::set}).linearizable) ++bad;
  }
  return bad;
}

template <class D>
int run_map() {
  int bad = 0;
  for (int i = 0; i < histories; ++i) {
    D d({{true, false}, 1});
    iw::so_map<std::int64_t, D> m(d, 1, 1);
    auto h = record(
        static_cast<std::uint64_t>(i) + 13000,
        [](iw::sim::rng& g, int t, int k) {
          auto key = static_cast<std::int64_t>(g.below(6));
          std::uint64_t c = g.below(3);
          return c == 0 ? mk(op_type::put, key, t * 100 + k) : mk(c == 1 ? op_type::erase : op_type::get, key);
        },
        [&](op& o) {
          auto k = static_cast<std::uint64_t>(o.arg);
          if (o.type == op_type::put) {
            o.ok = m.put(k, o.arg2);
          } else if (o.type == op_type::erase) {
            o.ok = m.erase(k);
          } else {
            auto r = m.get(k);
            o.ok = r.has_value();
            o.value = r.value_or(0);
          }
        });
    if (!check(h, model{model_kind::map}).linearizable) ++bad;
  }
  return bad;
}

}  // namespace

TEST(stress_histories_linearizable) {
  std::uint64_t uaf_before = iw::jitter_hook::use_after_free_count().load();
  CHECK_EQ(run_queue<iw::ebr_domain<jp>>(), 0);
  CHECK_EQ(run_queue<iw::hp_domain<jp>>(), 0);
  CHECK_EQ(run_stack<iw::ebr_domain<jp>>(), 0);
  CHECK_EQ(run_stack<iw::hp_domain<jp>>(), 0);
  CHECK_EQ(run_set<iw::ebr_domain<jp>>(), 0);
  CHECK_EQ(run_set<iw::hp_domain<jp>>(), 0);
  CHECK_EQ(run_map<iw::ebr_domain<jp>>(), 0);
  CHECK_EQ(run_map<iw::hp_domain<jp>>(), 0);
  CHECK_EQ(iw::jitter_hook::use_after_free_count().load(), uaf_before);
}

TEST(stress_ring_histories) {
  // Checked against the bounded queue with spurious failures allowed (see ring_queue.hpp).
  int bad = 0;
  for (int i = 0; i < histories; ++i) {
    iw::ring_queue<std::int64_t, jp> r(2);
    auto h = record(
        static_cast<std::uint64_t>(i) + 17000,
        [](iw::sim::rng& g, int t, int k) { return g.below(2) ? mk(op_type::enq, t * 10 + k) : mk(op_type::deq); },
        [&](op& o) {
          if (o.type == op_type::enq) {
            o.ok = r.try_push(o.arg);
          } else {
            auto v = r.try_pop();
            o.ok = v.has_value();
            o.value = v.value_or(0);
          }
        });
    if (!check(h, model{model_kind::bounded_queue, 2, true}).linearizable) ++bad;
  }
  CHECK_EQ(bad, 0);
}

TEST(stress_volume_every_element_once) {
  // 4 producers and 4 consumers move 4 x 20000 distinct values through each queue and the
  // stack; every value must come out exactly once.
  constexpr int per = 20000, n = 4;
  auto run = [&](auto& push, auto& pop) {
    std::vector<std::atomic<int>> seen(static_cast<std::size_t>(per * n));
    std::atomic<int> got{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < n; ++t)
      ts.emplace_back([&, t] {
        for (int i = 0; i < per; ++i)
          while (!push(static_cast<std::int64_t>(t * per + i))) std::this_thread::yield();
      });
    for (int t = 0; t < n; ++t)
      ts.emplace_back([&] {
        while (got.load() < per * n) {
          auto v = pop();
          if (v) {
            seen[static_cast<std::size_t>(*v)].fetch_add(1);
            got.fetch_add(1);
          } else {
            std::this_thread::yield();
          }
        }
      });
    for (auto& th : ts) th.join();
    int wrong = 0;
    for (auto& s : seen) wrong += s.load() != 1;
    return wrong;
  };
  {
    iw::ebr_domain<> d;
    iw::ms_queue<std::int64_t, iw::ebr_domain<>> q(d);
    auto push = [&](std::int64_t v) { q.enqueue(v); return true; };
    auto pop = [&] { return q.dequeue(); };
    CHECK_EQ(run(push, pop), 0);
  }
  {
    iw::hp_domain<> d;
    iw::treiber_stack<std::int64_t, iw::hp_domain<>> s(d);
    auto push = [&](std::int64_t v) { s.push(v); return true; };
    auto pop = [&] { return s.pop(); };
    CHECK_EQ(run(push, pop), 0);
  }
  {
    iw::ring_queue<std::int64_t> r(64);
    auto push = [&](std::int64_t v) { return r.try_push(v); };
    auto pop = [&] { return r.try_pop(); };
    CHECK_EQ(run(push, pop), 0);
  }
}

TEST(sequential_matches_std) {
  // One thread, random operations, compared with a plain std model.
  iw::sim::rng g(99);
  iw::hp_domain<> d;
  iw::so_map<std::int64_t, iw::hp_domain<>> m(d, 2, 2);
  iw::harris_set<iw::hp_domain<>> s(d);
  std::vector<std::int64_t> mref(512, -1);
  std::vector<bool> sref(512, false);
  int bad = 0;
  for (int i = 0; i < 40000; ++i) {
    auto k = g.below(512);
    std::uint64_t c = g.below(3);
    if (c == 0) {
      bool added = m.put(k, i);
      bad += added != (mref[k] < 0);
      if (added) mref[k] = i;
      bad += s.insert(static_cast<std::int64_t>(k)) == sref[k];
      sref[k] = true;
    } else if (c == 1) {
      bad += m.erase(k) != (mref[k] >= 0);
      mref[k] = -1;
      bad += s.remove(static_cast<std::int64_t>(k)) != sref[k];
      sref[k] = false;
    } else {
      auto r = m.get(k);
      bad += r.has_value() != (mref[k] >= 0) || (r && *r != mref[k]);
      bad += s.contains(static_cast<std::int64_t>(k)) != sref[k];
    }
  }
  CHECK_EQ(bad, 0);
  CHECK(m.bucket_count() >= 64);  // it grew
}
