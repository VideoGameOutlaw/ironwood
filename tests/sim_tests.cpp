// Known truths for the deterministic scheduler and the explorer.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "harness.hpp"
#include "ironwood/sim/explore.hpp"
#include "ironwood/sim/scheduler.hpp"
#include "ironwood/sim/strategies.hpp"

using namespace iw::sim;
using satomic = sim_policy::atomic<std::uint64_t>;

namespace {
// Runs every schedule of body within the bound; returns how many, calling done() after each.
template <class Body, class Done>
std::size_t enumerate(int threads, int bound, Body body, Done done) {
  dfs_strategy s(bound);
  std::size_t n = 0;
  do {
    scheduler sch;
    auto f = sch.run(threads, body, s, {});
    CHECK(!f.has_value());
    done(sch);
    ++n;
  } while (s.advance());
  return n;
}
}  // namespace

TEST(sim_counts_interleavings) {
  // Two threads with two atomic operations each: C(4, 2) = 6 interleavings without a bound.
  satomic a{0}, b{0};
  std::set<std::vector<int>> distinct;
  std::size_t n = enumerate(
      2, 100,
      [&](int t) {
        a.store(static_cast<std::uint64_t>(t), std::memory_order_relaxed);
        b.store(static_cast<std::uint64_t>(t), std::memory_order_relaxed);
      },
      [&](scheduler& s) {
        std::vector<int> order;
        for (auto& e : s.trace()) order.push_back(e.thread);
        distinct.insert(order);
      });
  CHECK_EQ(n, std::size_t{6});
  CHECK_EQ(distinct.size(), std::size_t{6});
  // Three threads with one operation each: 3! = 6.
  CHECK_EQ(enumerate(3, 100, [&](int) { a.fetch_add(1, std::memory_order_relaxed); }, [](scheduler&) {}),
           std::size_t{6});
  // No preemptions: the only choice is which thread starts, then each runs to the end.
  CHECK_EQ(enumerate(2, 0, [&](int) { a.load(std::memory_order_relaxed); a.load(std::memory_order_relaxed); },
                     [](scheduler&) {}),
           std::size_t{2});
}

TEST(sim_finds_lost_update) {
  // A non-atomic increment (load, then store): 4 of the 6 interleavings lose an update.
  satomic c{0};
  std::size_t lost = 0;
  std::size_t n = enumerate(
      2, 100,
      [&](int) {
        std::uint64_t v = c.load(std::memory_order_relaxed);
        c.store(v + 1, std::memory_order_relaxed);
      },
      [&](scheduler&) {
        if (c.peek() != 2) ++lost;
        c.store(0);
      });
  CHECK_EQ(n, std::size_t{6});
  CHECK_EQ(lost, std::size_t{4});
}

TEST(sim_pct_is_deterministic) {
  satomic x{0};
  auto body = [&](int t) {
    for (int i = 0; i < 5; ++i) x.fetch_add(static_cast<std::uint64_t>(t + 1), std::memory_order_relaxed);
  };
  std::vector<int> first;
  for (int round = 0; round < 2; ++round) {
    pct_strategy s(42, 3, 3, 15);
    scheduler sch;
    sch.run(3, body, s, {});
    if (round == 0)
      first = sch.picks();
    else
      CHECK(first == sch.picks());
  }
  // Replaying the picks reproduces the trace exactly.
  replay_strategy r(first);
  scheduler sch;
  sch.run(3, body, r, {});
  CHECK(sch.picks() == first);
}

TEST(sim_detects_no_progress) {
  satomic flag{0};
  random_strategy s(1);
  scheduler sch;
  scheduler::options o;
  o.max_steps = 50;
  // Thread 0 waits for a flag nobody sets.
  auto f = sch.run(2, [&](int t) {
    if (t == 0)
      while (flag.load(std::memory_order_acquire) == 0) {
      }
  }, s, o);
  CHECK(f.has_value() && f->kind == "no-progress");
}

TEST(explorer_correct_scenarios_pass) {
  // Exhaustive within two preemptions (one for the largest state spaces). The counts are
  // deterministic (the same in every process and on every platform) and quoted in the README.
  const std::map<std::string, std::size_t> expected{
      {"msq-ebr", 1464}, {"msq-hp", 2468}, {"msq-3", 285}, {"treiber-ebr", 1925}, {"treiber-hp", 1448},
      {"set-ebr", 1542}, {"set-hp", 4106}, {"map-ebr", 4372}, {"map-hp", 120},  {"ring", 240}};
  for (auto& s : scenarios()) {
    if (s.expect_violation) continue;
    explore_options o;
    o.bound = (s.name == "map-hp" || s.name == "msq-3") ? 1 : 2;
    explore_report r = explore(s.name, o);
    std::printf("  %-12s %zu schedules, bound %d\n", s.name.c_str(), r.schedules, o.bound);
    CHECK(!r.failed);
    CHECK(r.complete);
    CHECK(expected.count(s.name) == 1 && expected.at(s.name) == r.schedules);
    if (r.failed) std::printf("  %s: %s\n", s.name.c_str(), r.f.message.c_str());
  }
}

TEST(explorer_pct_three_threads) {
  explore_options o;
  o.mode = "pct";
  o.runs = 300;
  o.seed = 5;
  explore_report r = explore("msq-3", o);
  CHECK(!r.failed);
  CHECK_EQ(r.schedules, std::size_t{300});
}

TEST(explorer_finds_ring_linearizability_gap) {
  // Vyukov's ring is not linearizable for failed pops: a documented property, found with
  // one preemption.
  explore_options o;
  explore_report r = explore("ring-strict", o);
  CHECK(r.failed);
  CHECK(r.f.kind == "linearizability");
  CHECK_EQ(r.preemptions, 1);
}

TEST(explorer_trace_is_json_like) {
  explore_options o;
  o.trace = true;
  explore_report r = explore("set-ebr", o);
  CHECK(!r.failed);
  CHECK(r.trace_json.rfind("{\"scenario\":\"set-ebr\"", 0) == 0);
  CHECK(r.trace_json.find("\"verdict\":{\"kind\":\"pass\"}") != std::string::npos);
}
