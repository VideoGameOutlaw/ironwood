// ironwood-explore: runs the schedule explorer on a named scenario.
//
//   ironwood-explore list
//   ironwood-explore run <scenario> [--mode dfs|pct|random] [--bound B] [--seed S] [--runs N]
//                        [--depth D] [--plant NAME] [--trace FILE] [--expect pass|fail]
//
// Exit status: 0 when the outcome matches --expect (default: pass), 1 otherwise, 2 on usage
// errors. --plant needs a build with -DIRONWOOD_PLANTS.
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <string>

#include "ironwood/plant.hpp"
#include "ironwood/sim/explore.hpp"

namespace {

int usage() {
  std::fputs(
      "usage: ironwood-explore list\n"
      "       ironwood-explore run <scenario> [--mode dfs|pct|random] [--bound B] [--seed S]\n"
      "                            [--runs N] [--depth D] [--plant NAME] [--trace FILE]\n"
      "                            [--expect pass|fail]\n",
      stderr);
  return 2;
}

bool set_plant(const std::string& name) {
#ifdef IRONWOOD_PLANTS
  for (unsigned b = 1; b <= 16; b <<= 1) {
    if (iw::plant_name(static_cast<iw::plant>(b)) == name) {
      iw::active_plants() |= b;
      return true;
    }
  }
  std::fprintf(stderr, "unknown plant: %s\n", name.c_str());
#else
  std::fprintf(stderr, "this build has no planted bugs (compile with -DIRONWOOD_PLANTS): %s\n", name.c_str());
#endif
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  std::string cmd = argv[1];
  if (cmd == "list") {
    for (auto& s : iw::sim::scenarios())
      std::printf("%-12s %-14s %-5s threads=%d plant=%s%s\n  %s\n", s.name.c_str(), s.structure.c_str(),
                  s.reclaim.c_str(), s.threads, s.plant.empty() ? "-" : s.plant.c_str(),
                  s.expect_violation ? " (violation expected)" : "", s.description.c_str());
    return 0;
  }
  if (cmd != "run" || argc < 3) return usage();
  std::string name = argv[2];
  iw::sim::explore_options o;
  std::string trace_file, expect = "pass";
  for (int i = 3; i < argc; ++i) {
    std::string a = argv[i];
    if (i + 1 >= argc) return usage();
    std::string v = argv[++i];
    if (a == "--mode") o.mode = v;
    else if (a == "--bound") o.bound = std::atoi(v.c_str());
    else if (a == "--seed") o.seed = std::strtoull(v.c_str(), nullptr, 10);
    else if (a == "--runs") o.runs = std::strtoull(v.c_str(), nullptr, 10);
    else if (a == "--depth") o.depth = std::atoi(v.c_str());
    else if (a == "--trace") trace_file = v;
    else if (a == "--expect") expect = v;
    else if (a == "--plant") {
      if (!set_plant(v)) return 2;
    } else {
      return usage();
    }
  }
  o.trace = !trace_file.empty();
  iw::sim::explore_report r;
  try {
    r = iw::sim::explore(name, o);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 2;
  }
  std::printf("%s: %s after %zu schedule%s (%s", name.c_str(), r.failed ? "FAILED" : "passed", r.schedules,
              r.schedules == 1 ? "" : "s", o.mode.c_str());
  if (o.mode == "dfs")
    std::printf(", %s within %d preemption%s", r.complete ? "exhaustive" : "not exhaustive", o.bound, o.bound == 1 ? "" : "s");
  std::printf(")\n");
  if (r.failed) {
    std::printf("  %s: %s\n", r.f.kind.c_str(), r.f.message.c_str());
    if (r.preemptions >= 0) std::printf("  first found with %d preemption%s, %zu atomic steps\n", r.preemptions, r.preemptions == 1 ? "" : "s", r.steps);
  }
  if (!trace_file.empty()) {
    std::ofstream f(trace_file, std::ios::binary);
    f << r.trace_json << '\n';
    if (!f) {
      std::fprintf(stderr, "cannot write %s\n", trace_file.c_str());
      return 2;
    }
  }
  bool want_fail = expect == "fail";
  return r.failed == want_fail ? 0 : 1;
}
