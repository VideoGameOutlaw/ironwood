// A tiny test registry: TEST(name) { CHECK(cond); } and a main that runs them all, or the ones
// whose names contain the first argument.
#pragma once
#include <cstdio>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace iwtest {

struct test_case {
  const char* name;
  std::function<void()> fn;
};
std::vector<test_case>& registry();
int& failures();

struct registrar {
  registrar(const char* n, std::function<void()> f) { registry().push_back({n, std::move(f)}); }
};

}  // namespace iwtest

#define IW_CAT2(a, b) a##b
#define IW_CAT(a, b) IW_CAT2(a, b)
#define TEST(name)                                                       \
  static void name();                                                    \
  static const iwtest::registrar IW_CAT(reg_, name)(#name, &name);       \
  static void name()
#define CHECK(cond)                                                                   \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      std::printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
      ++iwtest::failures();                                                           \
    }                                                                                 \
  } while (0)
#define CHECK_EQ(a, b)                                                                                \
  do {                                                                                                \
    auto va_ = (a);                                                                                   \
    auto vb_ = (b);                                                                                   \
    if (!(va_ == vb_)) {                                                                              \
      std::printf("  FAILED %s:%d: %s == %s (%s vs %s)\n", __FILE__, __LINE__, #a, #b,                \
                  std::to_string(va_).c_str(), std::to_string(vb_).c_str());                          \
      ++iwtest::failures();                                                                           \
    }                                                                                                 \
  } while (0)
