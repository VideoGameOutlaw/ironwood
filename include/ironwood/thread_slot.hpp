// A small dense index for each live thread.
//
// Reclamation domains keep per-thread records in fixed arrays indexed by this slot, so a
// thread never has to register with a domain. Slots are handed out lowest-first and returned
// when the thread exits; a later thread that gets the same slot inherits the records (and any
// nodes still waiting there to be freed). Each domain bounds its scans by the slots that have
// used it (slot_bound), so a scan's length does not depend on how many threads the process
// ran before.
#pragma once
#include <atomic>
#include <cstddef>

namespace iw {

inline constexpr std::size_t max_threads = 128;

// The calling thread's slot, assigned on first use. Aborts with a message if more than
// max_threads threads hold a slot at the same time.
std::size_t this_thread_slot();

// One more than the largest slot that has used a domain. A plain std::atomic in every policy:
// it is not a scheduling point of the explorer, so the number of explored schedules does not
// depend on slot numbers handed out earlier in the process.
class slot_bound {
 public:
  // Called by slot s before it publishes anything the domain's scans look for (an epoch
  // announcement or a hazard pointer), so before that publication's seq_cst fence. A scanner
  // fences (seq_cst) and then calls bound(). If our fence precedes the scanner's in the single
  // total order S, the scanner's seq_cst load cannot read a value older than the one we read
  // or wrote here (C++20 [atomics.order] p4, cases 4.1 and 4.2), so the scan covers slot s.
  void note(std::size_t s) noexcept {
    std::size_t b = n_.load(std::memory_order_relaxed);
    while (b <= s && !n_.compare_exchange_weak(b, s + 1, std::memory_order_seq_cst, std::memory_order_relaxed)) {
    }
  }
  std::size_t bound() const noexcept { return n_.load(std::memory_order_seq_cst); }

 private:
  std::atomic<std::size_t> n_{0};
};

}  // namespace iw
