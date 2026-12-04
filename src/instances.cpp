#include "instances.hpp"

namespace iw::sim::detail {

std::string quote(const std::string& s) {
  std::string r = "\"";
  for (char c : s) {
    if (c == '"' || c == '\\') {
      r += '\\';
      r += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      r += ' ';
    } else {
      r += c;
    }
  }
  return r + "\"";
}

// Simulation domains reclaim as eagerly as possible (every retire tries to advance or scan)
// and quarantine freed nodes, so a premature free shows up as a use after free right away.
template <>
ebr_domain<sp>* make_domain<ebr_domain<sp>>() {
  ebr_options o;
  o.heap.quarantine = true;
  o.advance_every = 1;
  return new ebr_domain<sp>(o);
}
template <>
hp_domain<sp>* make_domain<hp_domain<sp>>() {
  hp_options o;
  o.heap.quarantine = true;
  o.scan_every = 1;
  return new hp_domain<sp>(o);
}
template <>
immediate_domain<sp>* make_domain<immediate_domain<sp>>() {
  return new immediate_domain<sp>();
}

}  // namespace iw::sim::detail
