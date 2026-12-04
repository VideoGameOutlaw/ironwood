#include "ironwood/sim/scheduler.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <exception>
#include <utility>

namespace iw::sim {
namespace {
thread_local scheduler* tl_sched = nullptr;
thread_local int tl_tid = -1;
thread_local int tl_quiet = 0;

bool may_throw() noexcept { return tl_quiet == 0 && std::uncaught_exceptions() == 0; }
}  // namespace

quiet_scope::quiet_scope() noexcept { ++tl_quiet; }
quiet_scope::~quiet_scope() { --tl_quiet; }

scheduler* scheduler::current() noexcept { return tl_sched; }
int scheduler::current_thread() noexcept { return tl_tid; }

void sim_hook::before(const void* addr, op_kind, bool alive) {
  if (scheduler* s = tl_sched) s->before(addr, alive);
}
void sim_hook::after(const void* addr, op_kind k, std::memory_order o, std::uint64_t read, std::uint64_t written,
                     bool ok) {
  if (scheduler* s = tl_sched) s->after(addr, k, o, read, written, ok);
}

void scheduler::park(int tid) {
  std::unique_lock<std::mutex> lock(m_);
  state_[static_cast<std::size_t>(tid)] = tstate::parked;
  turn_ = -1;
  cv_.notify_all();
  cv_.wait(lock, [&] { return turn_ == tid; });
  state_[static_cast<std::size_t>(tid)] = tstate::running;
}

void scheduler::grant(int tid) {
  std::unique_lock<std::mutex> lock(m_);
  turn_ = tid;
  cv_.notify_all();
  cv_.wait(lock, [&] { return turn_ == -1; });
}

void scheduler::before(const void* addr, bool alive) {
  park(tl_tid);
  if (aborting_) {
    if (may_throw()) throw abort_execution{};
    return;
  }
  if (!alive) {
    fail({"use-after-free",
          "thread " + std::to_string(tl_tid) + " operated on an atomic inside a node that was already freed",
          tl_tid, clock_, addr});
    if (may_throw()) throw abort_execution{};
  }
}

void scheduler::after(const void* addr, op_kind k, std::memory_order o, std::uint64_t read, std::uint64_t written,
                      bool ok) {
  event e;
  e.t = event::type::atomic;
  e.thread = tl_tid;
  e.kind = k;
  e.addr = addr;
  e.order = o;
  e.read = read;
  e.written = written;
  e.ok = ok;
  e.clock = ++clock_;
  trace_.push_back(e);
}

std::uint64_t scheduler::mark(event::type t, std::size_t op) {
  event e;
  e.t = t;
  e.thread = tl_tid;
  e.op = op;
  e.clock = ++clock_;
  trace_.push_back(e);
  return e.clock;
}

void scheduler::fail(failure f) {
  if (!failure_) failure_ = std::move(f);
  aborting_ = true;
}

std::optional<failure> scheduler::run(int n, const std::function<void(int)>& body, strategy& s, const options& o) {
  state_.assign(static_cast<std::size_t>(n), tstate::running);
  trace_.clear();
  picks_.clear();
  failure_.reset();
  aborting_ = false;
  clock_ = 0;
  turn_ = -1;
  s.begin();

  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(n));
  for (int t = 0; t < n; ++t) {
    threads.emplace_back([this, t, &body] {
      tl_sched = this;
      tl_tid = t;
      {
        std::unique_lock<std::mutex> lock(m_);
        cv_.wait(lock, [&] { return turn_ == t; });
      }
      try {
        body(t);
      } catch (const abort_execution&) {
      }
      std::unique_lock<std::mutex> lock(m_);
      state_[static_cast<std::size_t>(t)] = tstate::done;
      turn_ = -1;
      cv_.notify_all();
    });
  }
  // Let each thread run up to its first atomic operation, in thread order. Code before the
  // first shared access cannot interact, so this is not a scheduling choice.
  for (int t = 0; t < n; ++t) grant(t);

  std::size_t steps = 0;
  int last = -1;
  std::vector<int> enabled;
  for (;;) {
    enabled.clear();
    for (int t = 0; t < n; ++t)
      if (state_[static_cast<std::size_t>(t)] == tstate::parked) enabled.push_back(t);
    if (enabled.empty()) break;
    int t = enabled.front();
    if (!aborting_) {
      t = s.pick(enabled, last);
      picks_.push_back(t);
      if (++steps > o.max_steps) {
        fail({"no-progress", "an execution took more than " + std::to_string(o.max_steps) +
                                 " steps: some operation is not making progress on its own",
              last, clock_});
        t = enabled.front();
      }
    } else if (++steps > o.max_steps * 4) {
      std::fputs("ironwood: simulated threads did not unwind\n", stderr);
      std::abort();
    }
    bool was_aborting = aborting_;
    grant(t);
    last = t;
    if (o.on_step && !was_aborting) o.on_step();
  }
  for (auto& th : threads) th.join();
  return failure_;
}

}  // namespace iw::sim
