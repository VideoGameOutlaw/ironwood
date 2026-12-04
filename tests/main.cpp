#include <chrono>
#include <cstdio>
#include <cstring>

#include "harness.hpp"

namespace iwtest {
std::vector<test_case>& registry() {
  static std::vector<test_case> r;
  return r;
}
int& failures() {
  static int n = 0;
  return n;
}
}  // namespace iwtest

int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : "";
  int ran = 0, failed_tests = 0;
  for (auto& t : iwtest::registry()) {
    if (std::strstr(t.name, filter) == nullptr) continue;
    int before = iwtest::failures();
    auto t0 = std::chrono::steady_clock::now();
    std::printf("%s\n", t.name);
    std::fflush(stdout);
    t.fn();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    ++ran;
    if (iwtest::failures() != before) ++failed_tests;
    std::printf("  ok (%lld ms)\n", static_cast<long long>(ms));
  }
  std::printf("%d tests, %d failed\n", ran, failed_tests);
  return failed_tests == 0 && ran > 0 ? 0 : 1;
}
