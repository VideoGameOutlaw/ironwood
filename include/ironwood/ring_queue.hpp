// Dmitry Vyukov's bounded multi-producer multi-consumer ring queue (2010, published on his
// site 1024cores.net).
//
// Each cell carries a sequence number. A producer at ticket pos may fill cell pos % N only
// when its sequence equals pos; after writing it stores pos + 1, which lets the consumer with
// ticket pos take it; that consumer stores pos + N, readying the cell for the producer one
// lap later. Tickets are claimed by CAS on two counters. Needs no memory reclamation.
//
// Not lock-free in the strict sense (a producer stalled after claiming a ticket blocks the
// consumer of that ticket). Successful operations linearize at the CAS that claims their
// ticket, but failed ones need not: try_pop can report empty while a later push has completed
// behind a stalled earlier one (the schedule explorer shows this, see docs/DESIGN.md), and
// try_push can report full while a consumer holds a claimed cell. So the specification it is
// checked against lets try_push/try_pop fail spuriously, and a quiescent drain check is added.
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>

#include "ironwood/order.hpp"
#include "ironwood/plant.hpp"
#include "ironwood/policy.hpp"

namespace iw {

template <class T, class P = native_policy>
class ring_queue {
  static_assert(std::is_trivially_copyable_v<T>, "values are copied in and out of cells");
  template <class U>
  using atomic = typename P::template atomic<U>;

 public:
  struct cell {
    atomic<std::uint64_t> seq{0};
    T value{};
  };

  static constexpr std::uint64_t max_capacity = std::uint64_t{1} << 32;

  // capacity is rounded up to a power of two, at least 2. Throws std::length_error above
  // max_capacity (the rounding loop used to spin forever above 2^63). first_ticket is where
  // the 64-bit ticket counters start; it exists so tests can cross their wraparound, which is
  // harmless: every comparison is a difference taken modulo 2^64, and capacity < 2^63.
  explicit ring_queue(std::uint64_t capacity, std::uint64_t first_ticket = 0)
      : enq_(first_ticket), deq_(first_ticket) {
    if (capacity > max_capacity) throw std::length_error("ring_queue: capacity above 2^32");
    std::uint64_t n = 2;
    while (n < capacity) n <<= 1;
    mask_ = n - 1;
    cells_ = std::make_unique<cell[]>(n);
    // Relaxed: not shared until construction finishes. Cell i % n first serves ticket i.
    for (std::uint64_t i = 0; i < n; ++i) {
      std::uint64_t t = first_ticket + i;
      cells_[t & mask_].seq.store(t, mo::relaxed);
    }
  }

  bool try_push(T v) {
    // Relaxed: the ticket is only a guess; the CAS below decides.
    std::uint64_t pos = enq_.load(mo::relaxed);
    for (;;) {
      cell& c = cells_[pos & mask_];
      // Acquire: pairs with the consumer's release store of pos (one lap earlier), so its read
      // of the old value happens before our write.
      std::uint64_t seq = c.seq.load(mo::acquire);
      auto diff = static_cast<std::int64_t>(seq - pos);
      if (diff == 0) {
        // Relaxed: the ticket counter orders nothing; the cell's sequence does.
        if (enq_.compare_exchange_weak(pos, pos + 1, mo::relaxed, mo::relaxed)) {
          c.value = v;
          // Release: publishes the value to the consumer that acquires seq == pos + 1.
          c.seq.store(pos + 1, mo::release);
          return true;
        }
      } else if (diff < 0) {
        return false;  // the cell still holds last lap's element: full
      } else {
        pos = enq_.load(mo::relaxed);  // another producer took this ticket
      }
    }
  }

  std::optional<T> try_pop() {
    std::uint64_t pos = deq_.load(mo::relaxed);
    for (;;) {
      cell& c = cells_[pos & mask_];
      // Acquire: pairs with the producer's release store of pos + 1, so the value is visible.
      std::uint64_t seq = c.seq.load(mo::acquire);
      auto diff = static_cast<std::int64_t>(seq - (pos + 1));
      if (diff == 0) {
        if (deq_.compare_exchange_weak(pos, pos + 1, mo::relaxed, mo::relaxed)) {
          T v = c.value;
          std::uint64_t next = pos + mask_ + 1;
          if (planted(plant::ring_seq_off_by_one)) next = pos + mask_;
          // Release: our read of the value happens before the next producer's write.
          c.seq.store(next, mo::release);
          return v;
        }
      } else if (diff < 0) {
        return std::nullopt;  // nothing published at this ticket yet: empty
      } else {
        pos = deq_.load(mo::relaxed);
      }
    }
  }

  std::uint64_t capacity() const noexcept { return mask_ + 1; }
  const cell& cell_at(std::uint64_t i) const noexcept { return cells_[i]; }
  std::uint64_t enq_peek() const noexcept { return detail::peek(enq_); }
  std::uint64_t deq_peek() const noexcept { return detail::peek(deq_); }
  const atomic<std::uint64_t>& enq_counter() const noexcept { return enq_; }
  const atomic<std::uint64_t>& deq_counter() const noexcept { return deq_; }

 private:
  std::uint64_t mask_ = 1;
  std::unique_ptr<cell[]> cells_;
  alignas(64) atomic<std::uint64_t> enq_{0};
  alignas(64) atomic<std::uint64_t> deq_{0};
};

}  // namespace iw
