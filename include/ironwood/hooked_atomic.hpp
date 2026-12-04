// An atomic that calls a hook around every operation.
//
// hooked_atomic<T, Hook> wraps a real std::atomic<T> and carries a liveness tag. The tag is set
// on construction and destroyed by the quarantine heap's poisoning, so an operation on an atomic
// that lives inside a freed node is detected before it happens (Hook::before gets alive=false).
// The jitter hook defined here yields at random for stress runs; the simulation hook in
// sim/scheduler.hpp hands control to the deterministic scheduler.
#pragma once
#include <atomic>
#include <cstdint>
#include <thread>
#include <type_traits>

namespace iw {

enum class op_kind : std::uint8_t { load, store, exchange, cas, fetch_add, fetch_sub, fetch_or, fence };

namespace detail {
template <class T>
std::uint64_t to_word(T v) noexcept {
  if constexpr (std::is_pointer_v<T>)
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(v));
  else
    return static_cast<std::uint64_t>(v);
}
inline constexpr std::uint32_t live_tag = 0x1A7E1A7Eu;
}  // namespace detail

template <class T, class Hook>
class hooked_atomic {
 public:
  hooked_atomic() noexcept : v_{} {}
  hooked_atomic(T v) noexcept : v_(v) {}  // NOLINT: mirrors std::atomic
  ~hooked_atomic() { tag_ = 0; }
  hooked_atomic(const hooked_atomic&) = delete;
  hooked_atomic& operator=(const hooked_atomic&) = delete;

  T load(std::memory_order o = std::memory_order_seq_cst) const {
    Hook::before(this, op_kind::load, alive());
    T r = v_.load(o);
    Hook::after(this, op_kind::load, o, detail::to_word(r), 0, true);
    return r;
  }
  void store(T v, std::memory_order o = std::memory_order_seq_cst) {
    Hook::before(this, op_kind::store, alive());
    v_.store(v, o);
    Hook::after(this, op_kind::store, o, 0, detail::to_word(v), true);
  }
  T exchange(T v, std::memory_order o = std::memory_order_seq_cst) {
    Hook::before(this, op_kind::exchange, alive());
    T r = v_.exchange(v, o);
    Hook::after(this, op_kind::exchange, o, detail::to_word(r), detail::to_word(v), true);
    return r;
  }
  bool compare_exchange_strong(T& expected, T desired, std::memory_order s, std::memory_order f) {
    Hook::before(this, op_kind::cas, alive());
    T seen = expected;
    bool ok = v_.compare_exchange_strong(expected, desired, s, f);
    Hook::after(this, op_kind::cas, ok ? s : f, detail::to_word(ok ? seen : expected),
                detail::to_word(desired), ok);
    return ok;
  }
  // The simulator never fails spuriously, so weak is strong here; real runs use std::atomic.
  bool compare_exchange_weak(T& expected, T desired, std::memory_order s, std::memory_order f) {
    return compare_exchange_strong(expected, desired, s, f);
  }
  T fetch_add(T d, std::memory_order o = std::memory_order_seq_cst) {
    Hook::before(this, op_kind::fetch_add, alive());
    T r = v_.fetch_add(d, o);
    Hook::after(this, op_kind::fetch_add, o, detail::to_word(r), detail::to_word(static_cast<T>(r + d)), true);
    return r;
  }
  T fetch_sub(T d, std::memory_order o = std::memory_order_seq_cst) {
    Hook::before(this, op_kind::fetch_sub, alive());
    T r = v_.fetch_sub(d, o);
    Hook::after(this, op_kind::fetch_sub, o, detail::to_word(r), detail::to_word(static_cast<T>(r - d)), true);
    return r;
  }

  // Reads without a scheduling point or a liveness check. Only for drawing state while every
  // simulated thread is parked, and for single-threaded teardown.
  T peek() const noexcept { return v_.load(std::memory_order_relaxed); }
  bool alive() const noexcept { return tag_ == detail::live_tag; }

 private:
  std::uint32_t tag_ = detail::live_tag;
  std::atomic<T> v_;
};

// Hook for real-thread stress runs: before roughly one operation in eight the thread yields,
// which shakes up interleavings a little. Operations on freed memory are counted.
struct jitter_hook {
  static std::atomic<std::uint64_t>& use_after_free_count() noexcept {
    static std::atomic<std::uint64_t> n{0};
    return n;
  }
  static std::uint64_t& rng() noexcept {
    thread_local std::uint64_t s = 0;
    return s;
  }
  static void seed_thread(std::uint64_t seed) noexcept { rng() = seed * 0x9E3779B97F4A7C15ull + 1; }
  static void before(const void*, op_kind, bool alive) noexcept {
    if (!alive) use_after_free_count().fetch_add(1, std::memory_order_relaxed);
    std::uint64_t& s = rng();
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    if ((s & 7) == 0) std::this_thread::yield();
  }
  static void after(const void*, op_kind, std::memory_order, std::uint64_t, std::uint64_t, bool) noexcept {}
};

struct jitter_policy {
  template <class T>
  using atomic = hooked_atomic<T, jitter_hook>;
  static void fence(std::memory_order o) noexcept {
    jitter_hook::before(nullptr, op_kind::fence, true);
    std::atomic_thread_fence(o);
  }
  struct quiet_scope {};
  static constexpr bool simulated = false;
};

}  // namespace iw
