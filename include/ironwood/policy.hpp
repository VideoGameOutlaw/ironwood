// The atomic policy: which atomic type a structure is built on.
//
// Every structure and reclaimer is a template over a policy P and declares its shared words as
// `typename P::template atomic<T>`. The native policy is plain std::atomic. The jitter policy
// (hooked_atomic.hpp) adds random yields for stress tests, and the simulation policy
// (sim/scheduler.hpp) turns every atomic operation into a scheduling point of the
// deterministic explorer.
#pragma once
#include <atomic>

namespace iw {

struct native_policy {
  template <class T>
  using atomic = std::atomic<T>;
  static void fence(std::memory_order o) noexcept { std::atomic_thread_fence(o); }
  // Marks code (destructors) where the simulator must not abort the thread. No-op here.
  struct quiet_scope {};
  static constexpr bool simulated = false;
};

}  // namespace iw

namespace iw::detail {
// Reads an atomic without a scheduling point (hooked atomics) or with relaxed order (native).
// Used for single-threaded teardown and for drawing state; never in a concurrent path.
template <class A>
auto peek(const A& a) noexcept {
  if constexpr (requires { a.peek(); })
    return a.peek();
  else
    return a.load(std::memory_order_relaxed);
}
}  // namespace iw::detail
