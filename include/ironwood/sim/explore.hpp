// The schedule explorer: named scenarios (a structure, a reclamation scheme, a few operations
// per thread) run under the deterministic scheduler, checked after every execution for use
// after free (quarantine), double free, lack of progress, linearizability against the
// sequential specification, and a quiescent consistency check.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "ironwood/sim/scheduler.hpp"

namespace iw::sim {

struct scenario_info {
  std::string name;
  std::string structure;
  std::string reclaim;
  std::string plant;        // the planted bug this scenario is meant to expose, or ""
  std::string description;
  int threads = 0;
  bool expect_violation = false;  // a known property of the algorithm, not a bug
};

const std::vector<scenario_info>& scenarios();

struct explore_options {
  std::string mode = "dfs";       // dfs, pct, random
  int bound = 2;                  // dfs: maximum preemptions (tried 0, 1, .. bound in turn)
  std::uint64_t seed = 1;         // pct, random
  std::size_t runs = 2000;        // pct, random: executions
  int depth = 3;                  // pct: bug depth d
  std::size_t max_schedules = 500000;
  bool trace = false;             // replay the failing (or first) schedule and record JSON
};

struct explore_report {
  bool failed = false;
  bool complete = false;      // dfs: every schedule within the bound was run
  std::size_t schedules = 0;  // executions run
  int preemptions = -1;       // dfs: bound at which the failure appeared
  std::size_t steps = 0;      // atomic steps in the failing (or first) execution
  failure f;
  std::string trace_json;
};

// Throws std::invalid_argument for an unknown scenario name.
explore_report explore(const std::string& scenario, const explore_options& o);

}  // namespace iw::sim
