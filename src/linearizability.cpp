#include "ironwood/check/linearizability.hpp"

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace iw::check {
namespace {

using state = std::vector<std::int64_t>;

bool step_observed(const model& m, state& s, const op& o);

// Applies o to s under the specification. Returns false if o's observed result is impossible.
// A pending operation has no observed result: it takes the successful result when the
// specification allows one (a dequeue gets the front, an insert of an absent key succeeds),
// and otherwise its result is a failure that leaves the state alone, the same as leaving the
// operation out, which the search covers by never linearizing it.
bool step(const model& m, state& s, const op& o) {
  if (!o.pending) return step_observed(m, s, o);
  op x = o;
  x.ok = true;
  if (x.type == op_type::deq || x.type == op_type::pop) {
    if (s.empty()) return true;
    x.value = x.type == op_type::deq ? s.front() : s.back();
  }
  if (x.type == op_type::get || x.type == op_type::contains) return true;  // reads change nothing
  state ns = s;
  if (step_observed(m, ns, x)) s = std::move(ns);
  return true;
}

bool step_observed(const model& m, state& s, const op& o) {
  switch (m.kind) {
    case model_kind::queue:
    case model_kind::bounded_queue: {
      bool bounded = m.kind == model_kind::bounded_queue;
      if (o.type == op_type::enq) {
        if (!o.ok) return bounded && (m.spurious_failures || s.size() >= m.capacity);
        if (bounded && s.size() >= m.capacity) return false;
        s.push_back(o.arg);
        return true;
      }
      if (o.type != op_type::deq) return false;
      if (!o.ok) return s.empty() || m.spurious_failures;
      if (s.empty() || s.front() != o.value) return false;
      s.erase(s.begin());
      return true;
    }
    case model_kind::stack:
      if (o.type == op_type::push) {
        if (!o.ok) return false;
        s.push_back(o.arg);
        return true;
      }
      if (o.type != op_type::pop) return false;
      if (!o.ok) return s.empty();
      if (s.empty() || s.back() != o.value) return false;
      s.pop_back();
      return true;
    case model_kind::set: {
      auto it = std::lower_bound(s.begin(), s.end(), o.arg);
      bool present = it != s.end() && *it == o.arg;
      switch (o.type) {
        case op_type::insert:
          if (o.ok != !present) return false;
          if (o.ok) s.insert(it, o.arg);
          return true;
        case op_type::remove:
          if (o.ok != present) return false;
          if (o.ok) s.erase(it);
          return true;
        case op_type::contains: return o.ok == present;
        default: return false;
      }
    }
    case model_kind::map: {
      // s holds key, value pairs sorted by key.
      std::size_t i = 0;
      while (i < s.size() && s[i] < o.arg) i += 2;
      bool present = i < s.size() && s[i] == o.arg;
      switch (o.type) {
        case op_type::put:
          if (o.ok != !present) return false;
          if (o.ok) s.insert(s.begin() + static_cast<std::ptrdiff_t>(i), {o.arg, o.arg2});
          return true;
        case op_type::get:
          if (o.ok != present) return false;
          return !present || s[i + 1] == o.value;
        case op_type::erase:
          if (o.ok != present) return false;
          if (o.ok) s.erase(s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(i) + 2);
          return true;
        default: return false;
      }
    }
  }
  return false;
}

struct entry {
  bool call = false;
  std::size_t op = 0;
  std::uint64_t time = 0;
  entry* match = nullptr;
  entry* prev = nullptr;
  entry* next = nullptr;
};

std::string cache_key(const std::vector<std::uint64_t>& bits, const state& s) {
  std::string k(bits.size() * 8 + s.size() * 8, '\0');
  std::memcpy(k.data(), bits.data(), bits.size() * 8);
  if (!s.empty()) std::memcpy(k.data() + bits.size() * 8, s.data(), s.size() * 8);
  return k;
}

}  // namespace

result check(const std::vector<op>& h, const model& m, std::size_t max_states) {
  result r;
  std::vector<entry> ev(h.size() * 2);
  for (std::size_t i = 0; i < h.size(); ++i) {
    ev[2 * i] = entry{true, i, h[i].call, &ev[2 * i + 1], nullptr, nullptr};
    // A pending operation's return goes after every real event: it may take effect at any
    // time after its call, or not at all.
    ev[2 * i + 1] = entry{false, i, h[i].pending ? UINT64_MAX : h[i].ret, &ev[2 * i], nullptr, nullptr};
  }
  std::vector<entry*> sorted;
  sorted.reserve(ev.size());
  for (auto& e : ev) sorted.push_back(&e);
  // Calls before returns at equal times keeps operations with equal stamps concurrent.
  std::stable_sort(sorted.begin(), sorted.end(), [](const entry* a, const entry* b) {
    return a->time != b->time ? a->time < b->time : (a->call && !b->call);
  });
  entry head;
  entry* prev = &head;
  for (entry* e : sorted) {
    prev->next = e;
    e->prev = prev;
    prev = e;
  }

  auto lift = [](entry* c) {
    c->prev->next = c->next;
    if (c->next) c->next->prev = c->prev;
    entry* rr = c->match;
    rr->prev->next = rr->next;
    if (rr->next) rr->next->prev = rr->prev;
  };
  auto unlift = [](entry* c) {
    entry* rr = c->match;
    rr->prev->next = rr;
    if (rr->next) rr->next->prev = rr;
    c->prev->next = c;
    if (c->next) c->next->prev = c;
  };

  std::vector<std::uint64_t> bits((h.size() + 63) / 64, 0);
  std::unordered_set<std::string> seen;
  struct frame {
    entry* e;
    state s;
  };
  std::vector<frame> stack;
  state s;
  entry* e = head.next;
  while (head.next != nullptr) {
    if (++r.states > max_states) {
      r.gave_up = true;
      return r;
    }
    if (e->call) {
      state ns = s;
      if (step(m, ns, h[e->op])) {
        bits[e->op / 64] |= std::uint64_t{1} << (e->op % 64);
        if (seen.insert(cache_key(bits, ns)).second) {
          stack.push_back({e, s});
          s = std::move(ns);
          lift(e);
          e = head.next;
          continue;
        }
        bits[e->op / 64] &= ~(std::uint64_t{1} << (e->op % 64));
      }
      e = e->next;
    } else {
      // Reaching a pending operation's return means every completed operation (whose returns
      // all come earlier) is linearized; the pending ones left over just never took effect.
      if (h[e->op].pending) break;
      if (stack.empty()) return r;
      frame f = std::move(stack.back());
      stack.pop_back();
      bits[f.e->op / 64] &= ~(std::uint64_t{1} << (f.e->op % 64));
      s = std::move(f.s);
      unlift(f.e);
      e = f.e->next;
    }
  }
  r.linearizable = true;
  for (auto& f : stack) r.order.push_back(f.e->op);  // pending operations left out are not listed
  return r;
}

std::vector<std::size_t> shrink(const std::vector<op>& h, const model& m) {
  std::vector<std::size_t> keep(h.size());
  for (std::size_t i = 0; i < h.size(); ++i) keep[i] = i;
  auto is_write = [](op_type t) {
    return t == op_type::enq || t == op_type::push || t == op_type::insert || t == op_type::remove ||
           t == op_type::put || t == op_type::erase;
  };
  auto refers = [&](const op& w, const op& o) {
    switch (o.type) {
      case op_type::deq:
      case op_type::pop: return o.ok && o.value == w.arg;
      case op_type::get: return o.arg == w.arg;
      case op_type::insert:
      case op_type::remove:
      case op_type::contains:
      case op_type::put:
      case op_type::erase: return o.arg == w.arg;
      default: return false;
    }
  };
  auto still_fails = [&](const std::vector<std::size_t>& idx) {
    std::vector<op> sub;
    for (std::size_t k : idx) sub.push_back(h[k]);
    result r = check(sub, m);
    return !r.linearizable && !r.gave_up;
  };
  // First drop whole groups of operations about one key or value (a write together with
  // everything that observes it): such a group can go without inventing a violation.
  auto subject = [](const op& o) {
    if (o.type == op_type::deq || o.type == op_type::pop) return o.ok ? o.value : INT64_MIN;
    return o.arg;
  };
  std::vector<std::int64_t> subjects;
  for (const op& o : h) subjects.push_back(subject(o));
  std::sort(subjects.begin(), subjects.end());
  subjects.erase(std::unique(subjects.begin(), subjects.end()), subjects.end());
  for (std::int64_t sub : subjects) {
    std::vector<std::size_t> rest;
    for (std::size_t k : keep)
      if (subject(h[k]) != sub) rest.push_back(k);
    if (rest.size() < keep.size() && !rest.empty() && still_fails(rest)) keep = rest;
  }
  // Then single operations, repeated until nothing more can go: a removal can make another
  // one possible (a write is no longer referred to, or an operation is no longer needed for
  // the violation), so one pass is not enough for the result to be minimal.
  for (bool changed = true; changed;) {
    changed = false;
    for (std::size_t pos = keep.size(); pos-- > 0;) {
      std::size_t cand = keep[pos];
      if (is_write(h[cand].type)) {
        bool needed = false;
        for (std::size_t k : keep)
          if (k != cand && refers(h[cand], h[k])) needed = true;
        if (needed) continue;
      }
      std::vector<std::size_t> rest;
      for (std::size_t k : keep)
        if (k != cand) rest.push_back(k);
      if (still_fails(rest)) {
        keep.erase(keep.begin() + static_cast<std::ptrdiff_t>(pos));
        changed = true;
      }
    }
  }
  return keep;
}

std::string describe(const op& o) {
  auto n = [](std::int64_t v) { return std::to_string(v); };
  if (o.pending) {
    op done = o;
    done.pending = false;
    return describe_call(done) + " (pending)";
  }
  switch (o.type) {
    case op_type::enq: return "enq(" + n(o.arg) + ")" + (o.ok ? "" : " -> full");
    case op_type::deq: return o.ok ? "deq() -> " + n(o.value) : "deq() -> empty";
    case op_type::push: return "push(" + n(o.arg) + ")";
    case op_type::pop: return o.ok ? "pop() -> " + n(o.value) : "pop() -> empty";
    case op_type::insert: return "insert(" + n(o.arg) + ") -> " + (o.ok ? "true" : "false");
    case op_type::remove: return "remove(" + n(o.arg) + ") -> " + (o.ok ? "true" : "false");
    case op_type::contains: return "contains(" + n(o.arg) + ") -> " + (o.ok ? "true" : "false");
    case op_type::put: return "put(" + n(o.arg) + ", " + n(o.arg2) + ") -> " + (o.ok ? "true" : "false");
    case op_type::get: return o.ok ? "get(" + n(o.arg) + ") -> " + n(o.value) : "get(" + n(o.arg) + ") -> none";
    case op_type::erase: return "erase(" + n(o.arg) + ") -> " + (o.ok ? "true" : "false");
  }
  return "?";
}

const char* model_name(model_kind k) noexcept {
  switch (k) {
    case model_kind::queue: return "queue";
    case model_kind::stack: return "stack";
    case model_kind::set: return "set";
    case model_kind::map: return "map";
    case model_kind::bounded_queue: return "bounded queue";
  }
  return "?";
}

}  // namespace iw::check

namespace iw::check {
std::string describe_call(const op& o) {
  std::string s = describe(o);
  std::size_t close = s.find(')');
  return close == std::string::npos ? s : s.substr(0, close + 1);
}
}  // namespace iw::check
