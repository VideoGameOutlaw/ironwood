// The deterministic scheduler behind the schedule explorer.
//
// A scenario runs on real threads, but only one of them is allowed to run at a time. Every
// operation on a sim atomic (sim_policy) first parks the calling thread and hands control
// back to the scheduler, which asks a strategy which parked thread performs its next atomic
// operation. Between two atomic operations a thread runs alone, so an execution is fully
// determined by the sequence of picks: re-running the same picks reproduces it exactly, which
// is what makes depth-first enumeration, PCT and trace replay possible.
//
// Because the threads take turns, every execution is sequentially consistent. The explorer
// finds interleaving bugs (lost updates, ABA, use after free, missing helping); bugs that need
// a weaker memory model to show are left to ThreadSanitizer and to running on arm64.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "ironwood/hooked_atomic.hpp"

namespace iw::sim {

struct event {
  enum class type : std::uint8_t { atomic, call, ret };
  type t = type::atomic;
  int thread = -1;
  op_kind kind = op_kind::load;
  const void* addr = nullptr;
  std::memory_order order = std::memory_order_relaxed;
  std::uint64_t read = 0;
  std::uint64_t written = 0;
  bool ok = true;
  std::uint64_t clock = 0;
  std::size_t op = 0;  // call/ret: the operation's index in its thread's script
};

struct failure {
  std::string kind;  // use-after-free, no-progress, double-free, linearizability, quiescent
  std::string message;
  int thread = -1;
  std::uint64_t clock = 0;          // the last event before the failure
  const void* addr = nullptr;       // use-after-free: the atomic that was about to be used
};

// Chooses which parked thread runs next. enabled is sorted; last is the thread that ran the
// previous step, or -1 at the start of an execution.
class strategy {
 public:
  virtual ~strategy() = default;
  virtual void begin() {}
  virtual int pick(const std::vector<int>& enabled, int last) = 0;
};

class scheduler {
 public:
  struct options {
    std::size_t max_steps = 400;      // more steps than this means some thread does not progress
    std::function<void()> on_step;    // called after every step while all threads are parked
  };

  // Runs body(0..n-1) on n threads under s. Returns the first failure, if any.
  std::optional<failure> run(int n, const std::function<void(int)>& body, strategy& s, const options& o);

  const std::vector<event>& trace() const noexcept { return trace_; }
  const std::vector<int>& picks() const noexcept { return picks_; }

  // For the scenario body: stamp the start or end of an operation. Returns the clock value.
  std::uint64_t mark(event::type t, std::size_t op);

  // Hook entry points (see sim_hook).
  void before(const void* addr, bool alive);
  void after(const void* addr, op_kind k, std::memory_order o, std::uint64_t read, std::uint64_t written, bool ok);
  void fail(failure f);

  static scheduler* current() noexcept;
  static int current_thread() noexcept;

 private:
  enum class tstate : std::uint8_t { running, parked, done };
  void park(int tid);
  void grant(int tid);

  std::mutex m_;
  std::condition_variable cv_;
  int turn_ = -1;
  std::vector<tstate> state_;
  std::vector<event> trace_;
  std::vector<int> picks_;
  std::optional<failure> failure_;
  bool aborting_ = false;
  std::uint64_t clock_ = 0;
};

// Thrown at a scheduling point to unwind a thread once an execution has failed.
struct abort_execution {};

struct sim_hook {
  static void before(const void* addr, op_kind, bool alive);
  static void after(const void* addr, op_kind k, std::memory_order o, std::uint64_t read, std::uint64_t written, bool ok);
};

// Suppresses abort_execution inside destructors (which must not throw).
class quiet_scope {
 public:
  quiet_scope() noexcept;
  ~quiet_scope();
  quiet_scope(const quiet_scope&) = delete;
  quiet_scope& operator=(const quiet_scope&) = delete;
};

struct sim_policy {
  template <class T>
  using atomic = hooked_atomic<T, sim_hook>;
  static void fence(std::memory_order o) {
    sim_hook::before(nullptr, op_kind::fence, true);
    std::atomic_thread_fence(o);
    sim_hook::after(nullptr, op_kind::fence, o, 0, 0, true);
  }
  using quiet_scope = sim::quiet_scope;
  static constexpr bool simulated = true;
};

}  // namespace iw::sim
