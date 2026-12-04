#include "ironwood/sim/strategies.hpp"

#include <algorithm>
#include <utility>

namespace iw::sim {

int dfs_strategy::pick(const std::vector<int>& enabled, int last) {
  if (depth_ < stack_.size()) {
    // Replaying the prefix chosen by advance(). The program is deterministic, so the same
    // threads are enabled as when this point was first reached.
    const point& p = stack_[depth_++];
    return p.options[p.chosen];
  }
  point p;
  p.last_enabled = std::find(enabled.begin(), enabled.end(), last) != enabled.end();
  if (p.last_enabled) p.options.push_back(last);
  for (int e : enabled)
    if (e != last) p.options.push_back(e);
  if (!stack_.empty()) {
    const point& q = stack_.back();
    p.preemptions_before = cost(q, q.chosen);
  }
  stack_.push_back(std::move(p));
  ++depth_;
  return stack_.back().options[0];
}

bool dfs_strategy::advance() {
  while (!stack_.empty()) {
    point& p = stack_.back();
    for (std::size_t c = p.chosen + 1; c < p.options.size(); ++c) {
      if (cost(p, c) <= bound_) {
        p.chosen = c;
        return true;
      }
    }
    stack_.pop_back();
  }
  return false;
}

pct_strategy::pct_strategy(std::uint64_t seed, int threads, int depth, std::uint64_t steps)
    : rng_(seed), threads_(threads), depth_(depth), steps_(steps ? steps : 1) {}

void pct_strategy::begin() {
  step_ = 0;
  // Initial priorities depth .. depth + n - 1 in a random order (Fisher-Yates).
  prio_.assign(static_cast<std::size_t>(threads_), 0);
  for (int i = 0; i < threads_; ++i) prio_[static_cast<std::size_t>(i)] = depth_ + i;
  for (int i = threads_ - 1; i > 0; --i) {
    auto j = static_cast<std::size_t>(rng_.below(static_cast<std::uint64_t>(i) + 1));
    std::swap(prio_[static_cast<std::size_t>(i)], prio_[j]);
  }
  change_.clear();
  for (int i = 0; i + 1 < depth_; ++i) change_.push_back(1 + rng_.below(steps_));
}

int pct_strategy::pick(const std::vector<int>& enabled, int) {
  ++step_;
  auto best = [&] {
    int b = enabled.front();
    for (int e : enabled)
      if (prio_[static_cast<std::size_t>(e)] > prio_[static_cast<std::size_t>(b)]) b = e;
    return b;
  };
  int t = best();
  // At the i-th change point the running thread drops to priority depth - 1 - i, below every
  // initial priority and below earlier demotions.
  for (std::size_t i = 0; i < change_.size(); ++i) {
    if (change_[i] == step_) {
      prio_[static_cast<std::size_t>(t)] = depth_ - 1 - static_cast<std::int64_t>(i);
      t = best();
    }
  }
  return t;
}

}  // namespace iw::sim
