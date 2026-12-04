#include "ironwood/thread_slot.hpp"

#include <bitset>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace iw {
namespace {

std::mutex registry_mutex;
std::bitset<max_threads> taken;

struct slot_holder {
  std::size_t slot = max_threads;
  ~slot_holder() {
    if (slot == max_threads) return;
    std::lock_guard<std::mutex> lock(registry_mutex);
    taken.reset(slot);
  }
};

std::size_t claim() {
  std::lock_guard<std::mutex> lock(registry_mutex);
  for (std::size_t i = 0; i < max_threads; ++i) {
    if (!taken.test(i)) {
      taken.set(i);
      return i;
    }
  }
  std::fprintf(stderr, "ironwood: more than %zu threads use Ironwood at the same time (iw::max_threads)\n",
               max_threads);
  std::abort();
}

}  // namespace

std::size_t this_thread_slot() {
  thread_local slot_holder holder;
  if (holder.slot == max_threads) holder.slot = claim();
  return holder.slot;
}

}  // namespace iw
