// Memory orders used by every atomic operation in Ironwood.
//
// Code never names std::memory_order_* directly: it uses iw::mo::acquire and friends, so one
// macro (IRONWOOD_FORCE_SEQ_CST) can turn every order into seq_cst. CI builds both ways to
// compare behaviour and speed; if the relaxed build ever failed where the seq_cst one passed,
// one of the justifications written next to the operations would be wrong.
#pragma once
#include <atomic>

namespace iw {

#ifdef IRONWOOD_FORCE_SEQ_CST
inline constexpr bool forced_seq_cst = true;
#else
inline constexpr bool forced_seq_cst = false;
#endif

namespace mo {
constexpr std::memory_order pick(std::memory_order o) noexcept {
  return forced_seq_cst ? std::memory_order_seq_cst : o;
}
inline constexpr std::memory_order relaxed = pick(std::memory_order_relaxed);
inline constexpr std::memory_order acquire = pick(std::memory_order_acquire);
inline constexpr std::memory_order release = pick(std::memory_order_release);
inline constexpr std::memory_order acq_rel = pick(std::memory_order_acq_rel);
inline constexpr std::memory_order seq_cst = std::memory_order_seq_cst;
}  // namespace mo

}  // namespace iw
