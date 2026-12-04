// Linearizability checking of recorded histories (Herlihy and Wing 1990).
//
// A history is a set of operations, each with an invocation time and, when it completed, a
// response time and its observed result. It is linearizable if some total order of the
// completed operations, plus any subset of the pending ones, respects real time (an operation
// that returned before another was invoked comes first) and is a legal run of the sequential
// specification. A pending operation that is included returns whatever the specification
// says at its place in the order.
//
// check() is the Wing-Gong search with Lowe's memoisation (Lowe 2017, "Testing for
// linearizability"): walk the time-ordered list of call and return events, tentatively
// linearize a pending call when the specification accepts it, backtrack at a return whose
// operation has not been linearized, and never revisit a (set of linearized operations,
// specification state) pair that already failed.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace iw::check {

enum class op_type : std::uint8_t { enq, deq, push, pop, insert, remove, contains, put, get, erase };

struct op {
  int thread = 0;
  op_type type = op_type::enq;
  std::int64_t arg = 0;    // value (enq, push), key (set and map ops)
  std::int64_t arg2 = 0;   // value for put
  bool ok = false;         // result flag: dequeued something, inserted, found, ...
  std::int64_t value = 0;  // returned value when ok (deq, pop, get)
  std::uint64_t call = 0;  // invocation time
  std::uint64_t ret = 0;   // response time, > call; ignored when pending
  bool pending = false;    // invoked but never returned: ok and value are unknown
};

enum class model_kind : std::uint8_t { queue, stack, set, map, bounded_queue };

struct model {
  model_kind kind = model_kind::queue;
  std::size_t capacity = 0;        // bounded_queue only
  bool spurious_failures = false;  // a failed try_push / try_pop is always allowed
};

struct result {
  bool linearizable = false;
  bool gave_up = false;            // hit the state limit; linearizable is then false
  std::vector<std::size_t> order;  // a witness order of operation indices when linearizable
  std::size_t states = 0;          // search states visited
};

result check(const std::vector<op>& h, const model& m, std::size_t max_states = std::size_t{1} << 22);

// Greedily drops operations from a non-linearizable history while it stays non-linearizable,
// never dropping a write whose key or value another remaining operation refers to (that would
// manufacture a violation), and repeats until no allowed single removal keeps it failing.
// Returns the indices kept, a small witness of the violation.
std::vector<std::size_t> shrink(const std::vector<op>& h, const model& m);

// "enq(1) -> full", "deq() -> 2", ... and the invocation alone: "enq(1)", "deq()".
std::string describe(const op& o);
std::string describe_call(const op& o);
const char* model_name(model_kind k) noexcept;

}  // namespace iw::check
