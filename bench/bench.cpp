// Throughput against thread count, lock-free structures against a std:: container behind a
// std::mutex. Usage: ironwood-bench [max_threads] [milliseconds_per_point]
// Prints one CSV line per measurement: structure,threads,mops (million operations per second,
// median of three runs).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ironwood/harris_set.hpp"
#include "ironwood/ms_queue.hpp"
#include "ironwood/reclaim/ebr.hpp"
#include "ironwood/reclaim/hazard.hpp"
#include "ironwood/ring_queue.hpp"
#include "ironwood/sim/strategies.hpp"
#include "ironwood/so_map.hpp"
#include "ironwood/treiber_stack.hpp"

namespace {

using clock_type = std::chrono::steady_clock;

// Runs work(thread, rng) in a loop on n threads for ms milliseconds; returns Mops/s.
double measure(int n, int ms, const std::function<void(int, iw::sim::rng&)>& work) {
  std::atomic<bool> go{false}, stop{false};
  std::atomic<int> ready{0};
  std::vector<std::uint64_t> counts(static_cast<std::size_t>(n) * 16, 0);
  std::vector<std::thread> ts;
  for (int t = 0; t < n; ++t)
    ts.emplace_back([&, t] {
      iw::sim::rng g(static_cast<std::uint64_t>(t) + 1);
      ready.fetch_add(1);
      while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
      std::uint64_t c = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        for (int i = 0; i < 64; ++i) work(t, g);
        c += 64;
      }
      counts[static_cast<std::size_t>(t) * 16] = c;
    });
  while (ready.load() < n) std::this_thread::yield();
  auto t0 = clock_type::now();
  go.store(true, std::memory_order_release);
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  stop.store(true);
  for (auto& th : ts) th.join();
  double secs = std::chrono::duration<double>(clock_type::now() - t0).count();
  std::uint64_t total = 0;
  for (int t = 0; t < n; ++t) total += counts[static_cast<std::size_t>(t) * 16];
  return static_cast<double>(total) / secs / 1e6;
}

template <class Make>
void series(const char* name, const std::vector<int>& threads, int ms, Make make) {
  for (int n : threads) {
    std::vector<double> r;
    for (int rep = 0; rep < 3; ++rep) {
      auto work = make();  // fresh structure per run
      r.push_back(measure(n, ms, *work));
    }
    std::sort(r.begin(), r.end());
    std::printf("%s,%d,%.2f\n", name, n, r[1]);
    std::fflush(stdout);
  }
}

using fn = std::function<void(int, iw::sim::rng&)>;

template <class D>
std::shared_ptr<fn> msq() {
  auto d = std::make_shared<D>();
  auto q = std::make_shared<iw::ms_queue<std::int64_t, D>>(*d);
  for (int i = 0; i < 1000; ++i) q->enqueue(i);
  return std::make_shared<fn>([d, q](int t, iw::sim::rng&) {
    q->enqueue(t);
    (void)q->dequeue();
  });
}
template <class D>
std::shared_ptr<fn> treiber() {
  auto d = std::make_shared<D>();
  auto s = std::make_shared<iw::treiber_stack<std::int64_t, D>>(*d);
  for (int i = 0; i < 1000; ++i) s->push(i);
  return std::make_shared<fn>([d, s](int t, iw::sim::rng&) {
    s->push(t);
    (void)s->pop();
  });
}
template <class D>
std::shared_ptr<fn> somap() {
  auto d = std::make_shared<D>();
  auto m = std::make_shared<iw::so_map<std::int64_t, D>>(*d);
  for (std::uint64_t k = 0; k < 4096; k += 2) m->put(k, 1);
  // 90% get, 5% put, 5% erase over 4096 keys.
  return std::make_shared<fn>([d, m](int, iw::sim::rng& g) {
    std::uint64_t k = g.below(4096), c = g.below(20);
    if (c == 0) m->put(k, 1);
    else if (c == 1) m->erase(k);
    else (void)m->get(k);
  });
}

}  // namespace

int main(int argc, char** argv) {
  int hw = static_cast<int>(std::thread::hardware_concurrency());
  int max_threads = argc > 1 ? std::atoi(argv[1]) : (hw > 0 ? hw : 4);
  int ms = argc > 2 ? std::atoi(argv[2]) : 200;
  std::vector<int> threads;
  for (int n = 1; n < max_threads; n *= 2) threads.push_back(n);
  threads.push_back(max_threads);
  std::printf("structure,threads,mops\n");

  series("ms_queue/ebr", threads, ms, [] { return msq<iw::ebr_domain<>>(); });
  series("ms_queue/hp", threads, ms, [] { return msq<iw::hp_domain<>>(); });
  series("ring_queue", threads, ms, [] {
    auto r = std::make_shared<iw::ring_queue<std::int64_t>>(1024);
    for (int i = 0; i < 512; ++i) r->try_push(i);
    // Retry until each call succeeds, so only completed pairs are counted (a failed call on a
    // ring with a stalled ticket returns at once and would inflate the count).
    return std::make_shared<fn>([r](int t, iw::sim::rng&) {
      while (!r->try_push(t)) std::this_thread::yield();
      while (!r->try_pop()) std::this_thread::yield();
    });
  });
  series("mutex std::queue", threads, ms, [] {
    auto m = std::make_shared<std::mutex>();
    auto q = std::make_shared<std::queue<std::int64_t>>();
    for (int i = 0; i < 1000; ++i) q->push(i);
    return std::make_shared<fn>([m, q](int t, iw::sim::rng&) {
      {
        std::lock_guard<std::mutex> l(*m);
        q->push(t);
      }
      std::lock_guard<std::mutex> l(*m);
      if (!q->empty()) q->pop();
    });
  });
  series("treiber/ebr", threads, ms, [] { return treiber<iw::ebr_domain<>>(); });
  series("treiber/hp", threads, ms, [] { return treiber<iw::hp_domain<>>(); });
  series("mutex std::vector stack", threads, ms, [] {
    auto m = std::make_shared<std::mutex>();
    auto v = std::make_shared<std::vector<std::int64_t>>(1000, 1);
    return std::make_shared<fn>([m, v](int t, iw::sim::rng&) {
      {
        std::lock_guard<std::mutex> l(*m);
        v->push_back(t);
      }
      std::lock_guard<std::mutex> l(*m);
      if (!v->empty()) v->pop_back();
    });
  });
  series("so_map/ebr", threads, ms, [] { return somap<iw::ebr_domain<>>(); });
  series("so_map/hp", threads, ms, [] { return somap<iw::hp_domain<>>(); });
  series("mutex std::unordered_map", threads, ms, [] {
    auto m = std::make_shared<std::mutex>();
    auto u = std::make_shared<std::unordered_map<std::uint64_t, std::int64_t>>();
    for (std::uint64_t k = 0; k < 4096; k += 2) (*u)[k] = 1;
    return std::make_shared<fn>([m, u](int, iw::sim::rng& g) {
      std::uint64_t k = g.below(4096), c = g.below(20);
      std::lock_guard<std::mutex> l(*m);
      if (c == 0) u->emplace(k, 1);
      else if (c == 1) u->erase(k);
      else (void)u->count(k);
    });
  });
  return 0;
}
