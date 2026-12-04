// Scheduling strategies for the explorer.
//
// dfs_strategy enumerates every schedule with at most `bound` preemptions (a switch away from
// a thread that could have continued), the iterative context bounding of Musuvathi and Qadeer
// (2007): most concurrency bugs need very few preemptions, and the number of schedules grows
// polynomially in the length of the run instead of exponentially.
//
// pct_strategy is Probabilistic Concurrency Testing (Burckhardt, Kothari, Musuvathi and
// Nagarakatte 2010): random distinct thread priorities, always run the highest-priority
// enabled thread, and at d-1 random steps demote the running thread below all others. A bug
// of depth d is found by one run with probability at least 1/(n k^(d-1)) for n threads and k
// steps. Both are deterministic for a given seed.
#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "ironwood/sim/scheduler.hpp"

namespace iw::sim {

// splitmix64: a small, well-mixed, portable generator.
class rng {
 public:
  explicit rng(std::uint64_t seed) : s_(seed) {}
  std::uint64_t next() noexcept {
    std::uint64_t z = (s_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  std::uint64_t below(std::uint64_t n) noexcept { return n ? next() % n : 0; }

 private:
  std::uint64_t s_;
};

class dfs_strategy : public strategy {
 public:
  explicit dfs_strategy(int bound) : bound_(bound) {}
  void begin() override { depth_ = 0; }
  int pick(const std::vector<int>& enabled, int last) override;
  // Moves to the next schedule; false when all schedules within the bound have been run.
  bool advance();

 private:
  struct point {
    std::vector<int> options;  // last (if enabled) first, so choice 0 never preempts
    std::size_t chosen = 0;
    bool last_enabled = false;
    int preemptions_before = 0;
  };
  int cost(const point& p, std::size_t c) const { return p.preemptions_before + (p.last_enabled && c != 0 ? 1 : 0); }
  int bound_;
  std::size_t depth_ = 0;
  std::vector<point> stack_;
};

class pct_strategy : public strategy {
 public:
  pct_strategy(std::uint64_t seed, int threads, int depth, std::uint64_t steps);
  void begin() override;
  int pick(const std::vector<int>& enabled, int last) override;

 private:
  rng rng_;
  int threads_;
  int depth_;
  std::uint64_t steps_;
  std::uint64_t step_ = 0;
  std::vector<std::int64_t> prio_;
  std::vector<std::uint64_t> change_;
};

class random_strategy : public strategy {
 public:
  explicit random_strategy(std::uint64_t seed) : rng_(seed) {}
  int pick(const std::vector<int>& enabled, int) override { return enabled[rng_.below(enabled.size())]; }

 private:
  rng rng_;
};

// Replays a recorded pick sequence (then falls back to the lowest enabled thread).
class replay_strategy : public strategy {
 public:
  explicit replay_strategy(std::vector<int> picks) : picks_(std::move(picks)) {}
  void begin() override { i_ = 0; }
  int pick(const std::vector<int>& enabled, int) override {
    if (i_ < picks_.size()) {
      int t = picks_[i_++];
      for (int e : enabled)
        if (e == t) return t;
    }
    return enabled.front();
  }

 private:
  std::vector<int> picks_;
  std::size_t i_ = 0;
};

}  // namespace iw::sim
