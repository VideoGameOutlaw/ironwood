// Planted bugs, for proving that the checkers catch real mistakes.
//
// In a normal build every plant is a compile-time false and costs nothing. A build with
// -DIRONWOOD_PLANTS turns them into runtime flags, so one explorer binary can run each
// scenario with and without each bug (tools/planted.sh, and the web page's recorded traces).
#pragma once
#include <string_view>

namespace iw {

enum class plant : unsigned {
  none = 0,
  msq_no_help = 1u << 0,         // MS queue: a lagging tail is not swung by other threads
  treiber_aba = 1u << 1,         // Treiber stack: nodes recycled at once (no deferred reclamation)
  list_no_mark = 1u << 2,        // Harris-Michael list: unlink without marking first
  hp_no_validate = 1u << 3,      // hazard pointers: publish without re-reading the source
  ring_seq_off_by_one = 1u << 4  // Vyukov ring: a freed cell gets sequence pos + capacity - 1
};

#ifdef IRONWOOD_PLANTS
inline unsigned& active_plants() noexcept {
  static unsigned bits = 0;
  return bits;
}
inline bool planted(plant p) noexcept { return (active_plants() & static_cast<unsigned>(p)) != 0; }
#else
constexpr bool planted(plant) noexcept { return false; }
#endif

constexpr std::string_view plant_name(plant p) noexcept {
  switch (p) {
    case plant::msq_no_help: return "msq-no-help";
    case plant::treiber_aba: return "treiber-aba";
    case plant::list_no_mark: return "list-no-mark";
    case plant::hp_no_validate: return "hp-no-validate";
    case plant::ring_seq_off_by_one: return "ring-seq-off-by-one";
    case plant::none: break;
  }
  return "none";
}

}  // namespace iw
