// Scenario instances for the explorer: each wraps one structure on sim atomics, applies
// recorded operations, and draws its state as JSON for the trace viewer. Internal header.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "ironwood/check/linearizability.hpp"
#include "ironwood/harris_set.hpp"
#include "ironwood/ms_queue.hpp"
#include "ironwood/reclaim/ebr.hpp"
#include "ironwood/reclaim/hazard.hpp"
#include "ironwood/reclaim/immediate.hpp"
#include "ironwood/ring_queue.hpp"
#include "ironwood/sim/scheduler.hpp"
#include "ironwood/so_map.hpp"
#include "ironwood/thread_slot.hpp"
#include "ironwood/treiber_stack.hpp"

namespace iw::sim::detail {

std::string quote(const std::string& s);

// Names addresses for the trace: nodes n1, n2, .. in order of first sight, and their fields.
class labeler {
 public:
  std::string node(const void* p) {
    if (p == nullptr) return "null";
    auto it = names_.find(p);
    if (it != names_.end()) return it->second;
    std::string n = "n" + std::to_string(next_++);
    names_[p] = n;
    return n;
  }
  // Names a field (an atomic) at addr. Kept apart from node names: a node's first field
  // shares the node's address.
  void name(const void* addr, const std::string& n) { fields_[addr] = n; }
  std::string loc(const void* addr) const {
    if (addr == nullptr) return "fence";
    auto it = fields_.find(addr);
    return it == fields_.end() ? "?" : it->second;
  }
  // Names of nodes seen so far that are now freed (quarantine keeps their memory).
  std::string freed_json() const {
    std::string s = "[";
    for (auto& [p, n] : names_)
      if (node_heap::is_dead(p)) s += (s.size() > 1 ? ",\"" : "\"") + n + "\"";
    return s + "]";
  }
  // A word read or written by an atomic: a node name (with |mark) when it is one, else a number.
  std::string value(std::uint64_t w) const {
    if (w == 0) return "null";
    auto it = names_.find(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(w & ~std::uint64_t{1})));
    if (it != names_.end() && it->second[0] == 'n') return it->second + ((w & 1) ? "|mark" : "");
    return std::to_string(w);
  }

 private:
  std::map<const void*, std::string> names_;
  std::map<const void*, std::string> fields_;
  int next_ = 1;
};

class instance {
 public:
  virtual ~instance() = default;
  virtual void apply(check::op& o) = 0;
  // Draws the state as a JSON object. Only while every simulated thread is parked.
  virtual std::string dump(labeler& l) = 0;
  // Checked after all threads finished; returns a message on failure. Every operation goes
  // through exec (which applies it, and records it when a trace is being made).
  virtual std::string quiescent(const std::function<void(check::op&)>& exec) {
    (void)exec;
    return {};
  }
  virtual std::size_t double_frees() const = 0;

  std::vector<std::size_t> slots = std::vector<std::size_t>(4, max_threads);  // tid -> thread slot
 protected:
  void note_slot(int tid) {
    if (tid >= 0) slots[static_cast<std::size_t>(tid)] = this_thread_slot();
  }
};

using sp = sim_policy;

template <class D>
D* make_domain();

// JSON for one node of a linked structure.
inline std::string node_json(labeler& l, const void* n, const std::string& text, std::uint64_t next_word,
                             bool dummy) {
  bool dead = node_heap::is_dead(n);
  std::string s = "{\"id\":" + quote(l.node(n)) + ",\"text\":" + quote(dead ? "freed" : text);
  if (!dead) {
    auto* nx = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(next_word & ~std::uint64_t{1}));
    s += ",\"next\":" + quote(nx ? l.node(nx) : "null");
    if (next_word & 1) s += ",\"marked\":true";
  }
  if (dead) s += ",\"dead\":true";
  if (dummy) s += ",\"dummy\":true";
  return s + "}";
}

template <class D>
std::string reclaim_json(const D& d, const instance& in, labeler& l) {
  std::string s = "{\"kind\":\"" + std::string(D::name) + "\",\"pending\":" + std::to_string(d.pending());
  if constexpr (requires { d.epoch_peek(); }) {
    l.name(d.epoch_addr(), "epoch");
    for (std::size_t t = 0; t < 3; ++t)
      if (in.slots[t] != max_threads) l.name(d.announced_addr(in.slots[t]), "T" + std::to_string(t) + ".epoch");
    s += ",\"epoch\":" + std::to_string(d.epoch_peek()) + ",\"threads\":[";
    for (std::size_t t = 0; t < 3; ++t) {
      if (in.slots[t] == max_threads) continue;
      std::uint64_t a = d.announced_peek(in.slots[t]);
      if (s.back() != '[') s += ",";
      s += "{\"t\":" + std::to_string(t) + ",\"active\":" + ((a & 1) ? "true" : "false") +
           ",\"epoch\":" + std::to_string(a >> 1) + "}";
    }
    s += "]";
  }
  if constexpr (requires { d.hazard_peek(0, 0); }) {
    s += ",\"threads\":[";
    for (std::size_t t = 0; t < 3; ++t) {
      if (in.slots[t] == max_threads) continue;
      if (s.back() != '[') s += ",";
      s += "{\"t\":" + std::to_string(t) + ",\"hazards\":[";
      for (int i = 0; i < D::slots; ++i) {
        l.name(d.hazard_addr(in.slots[t], i), "T" + std::to_string(t) + ".hp" + std::to_string(i));
        const void* p = d.hazard_peek(in.slots[t], i);
        s += (i ? "," : "") + quote(p ? l.node(p) : "");
      }
      s += "]}";
    }
    s += "]";
  }
  return s + "}";
}

// Walks a chain of nodes from a first node, stopping at null, a freed node or a repeat.
template <class Node, class Next, class Text>
std::string chain_json(const Node* first, Next next_word, Text text, std::size_t limit = 24) {
  std::string s = "[";
  std::vector<const void*> seen;
  const Node* n = first;
  while (n && seen.size() < limit) {
    for (const void* p : seen)
      if (p == n) return s + "]";
    seen.push_back(n);
    bool dead = node_heap::is_dead(n);
    std::uint64_t w = dead ? 0 : next_word(n);
    if (s.size() > 1) s += ",";
    s += text(n, w);
    if (dead) break;
    n = reinterpret_cast<const Node*>(static_cast<std::uintptr_t>(w & ~std::uint64_t{1}));
  }
  return s + "]";
}

}  // namespace iw::sim::detail
