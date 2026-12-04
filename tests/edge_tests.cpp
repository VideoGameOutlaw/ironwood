// Edge cases of the structures and of explorer determinism: bucket counts and keys at the ends
// of their ranges, hash collisions, gets racing erases, ring capacities and ticket wraparound.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include "harness.hpp"
#include "ironwood/reclaim/ebr.hpp"
#include "ironwood/reclaim/hazard.hpp"
#include "ironwood/ring_queue.hpp"
#include "ironwood/sim/explore.hpp"
#include "ironwood/so_map.hpp"
#include "ironwood/thread_slot.hpp"

namespace {

using emap = iw::so_map<std::int64_t, iw::ebr_domain<>>;

// Inverse of so_map's 64-bit mixer, to build two keys with the same 63-bit hash.
std::uint64_t inverse_odd(std::uint64_t a) {
  std::uint64_t x = a;  // Newton's iteration doubles the correct low bits each step
  for (int i = 0; i < 6; ++i) x *= 2 - a * x;
  return x;
}
std::uint64_t undo_xorshift(std::uint64_t y, int s) {
  std::uint64_t x = y;
  for (int k = 0; k < 64; k += s) x = y ^ (x >> s);
  return x;
}
std::uint64_t full_mix(std::uint64_t k) {
  k ^= k >> 30;
  k *= 0xBF58476D1CE4E5B9ull;
  k ^= k >> 27;
  k *= 0x94D049BB133111EBull;
  k ^= k >> 31;
  return k;
}
std::uint64_t unmix(std::uint64_t z) {
  z = undo_xorshift(z, 31);
  z *= inverse_odd(0x94D049BB133111EBull);
  z = undo_xorshift(z, 27);
  z *= inverse_odd(0xBF58476D1CE4E5B9ull);
  return undo_xorshift(z, 30);
}

}  // namespace

TEST(so_map_bucket_count_is_sanitised) {
  // 0 buckets used to make the bucket mask all ones and index far past the segment table.
  iw::ebr_domain<> d;
  emap zero(d, 0, 1);
  CHECK_EQ(zero.bucket_count(), std::uint64_t{1});
  for (std::uint64_t k = 0; k < 100; ++k) CHECK(zero.put(k, static_cast<std::int64_t>(k)));
  for (std::uint64_t k = 0; k < 100; ++k) CHECK(zero.get(k) == std::optional<std::int64_t>(static_cast<std::int64_t>(k)));
  emap three(d, 3);
  CHECK_EQ(three.bucket_count(), std::uint64_t{4});
  emap huge(d, std::uint64_t{1} << 40);
  CHECK_EQ(huge.bucket_count(), std::uint64_t{1} << 20);
  CHECK(huge.put(~std::uint64_t{0}, 5));
  CHECK(huge.get(~std::uint64_t{0}) == std::optional<std::int64_t>(5));
}

TEST(so_map_extreme_keys_and_collisions) {
  // Bit reversal: a known value and an involution.
  CHECK_EQ(emap::reverse(1), std::uint64_t{1} << 63);
  CHECK_EQ(emap::reverse(0x00000000000000F1ull), 0x8F00000000000000ull);
  for (std::uint64_t x = 1; x < (std::uint64_t{1} << 62); x = x * 3 + 7) CHECK_EQ(emap::reverse(emap::reverse(x)), x);
  // Two keys with the same 63-bit hash differ only in the dropped low bit of the mixer.
  CHECK_EQ(unmix(full_mix(12345)), std::uint64_t{12345});
  std::uint64_t a = 77, b = unmix(full_mix(a) ^ 1);
  CHECK(a != b);
  CHECK_EQ(emap::hash(a), emap::hash(b));
  // Key 0 hashes to 0: its entry sits right after bucket 0's dummy (split-order key 1 vs 0).
  CHECK_EQ(emap::hash(0), std::uint64_t{0});
  iw::hp_domain<> d;
  iw::so_map<std::int64_t, iw::hp_domain<>> m(d, 1, 1);
  const std::uint64_t keys[] = {0, 1, ~std::uint64_t{0}, std::uint64_t{1} << 63, a, b};
  for (std::size_t i = 0; i < 6; ++i) CHECK(m.put(keys[i], static_cast<std::int64_t>(i)));
  for (std::size_t i = 0; i < 6; ++i) CHECK(!m.put(keys[i], 99));  // insert-if-absent
  for (std::size_t i = 0; i < 6; ++i) CHECK(m.get(keys[i]) == std::optional<std::int64_t>(static_cast<std::int64_t>(i)));
  CHECK(m.erase(0));  // the entry next to the first dummy
  CHECK(m.erase(a));  // one of the colliding pair
  CHECK(!m.get(0));
  CHECK(!m.get(a));
  CHECK(m.get(b) == std::optional<std::int64_t>(5));
  CHECK(m.get(1) == std::optional<std::int64_t>(1));
  CHECK(m.put(0, 7));
  CHECK(m.get(0) == std::optional<std::int64_t>(7));
}

namespace {
// Four threads put, get and erase the same 64 keys while the table doubles from one bucket.
// A value always encodes its key, so a get that read a reused or torn node would show.
template <class D>
int map_get_races_erase() {
  D d;
  iw::so_map<std::int64_t, D> m(d, 1, 1);
  std::atomic<int> bad{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < 4; ++t)
    ts.emplace_back([&, t] {
      std::uint64_t s = static_cast<std::uint64_t>(t) * 0x9E3779B97F4A7C15ull + 1;
      for (int i = 0; i < 20000; ++i) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        std::uint64_t k = s % 64;
        switch ((s >> 8) % 3) {
          case 0: m.put(k, static_cast<std::int64_t>(k * 1000 + static_cast<std::uint64_t>(t))); break;
          case 1: m.erase(k); break;
          default:
            if (auto v = m.get(k); v && static_cast<std::uint64_t>(*v) / 1000 != k) bad.fetch_add(1);
        }
      }
    });
  for (auto& th : ts) th.join();
  for (std::uint64_t k = 0; k < 64; ++k)
    if (auto v = m.get(k); v && static_cast<std::uint64_t>(*v) / 1000 != k) bad.fetch_add(1);
  return bad.load();
}
}  // namespace

TEST(so_map_get_races_erase_and_resize) {
  CHECK_EQ(map_get_races_erase<iw::ebr_domain<>>(), 0);
  CHECK_EQ(map_get_races_erase<iw::hp_domain<>>(), 0);
  // Disjoint inserts from four threads while buckets keep doubling: nothing lost.
  iw::hp_domain<> d;
  iw::so_map<std::int64_t, iw::hp_domain<>> m(d, 1, 1);
  std::vector<std::thread> ts;
  for (int t = 0; t < 4; ++t)
    ts.emplace_back([&, t] {
      for (std::uint64_t k = 0; k < 4000; ++k) m.put(static_cast<std::uint64_t>(t) * 4000 + k, t);
    });
  for (auto& th : ts) th.join();
  int missing = 0;
  for (std::uint64_t k = 0; k < 16000; ++k) missing += m.get(k) != std::optional<std::int64_t>(static_cast<std::int64_t>(k / 4000));
  CHECK_EQ(missing, 0);
  CHECK(m.bucket_count() >= 8192);
}

TEST(ring_capacity_rounding_and_limit) {
  CHECK_EQ(iw::ring_queue<int>(0).capacity(), std::uint64_t{2});
  CHECK_EQ(iw::ring_queue<int>(3).capacity(), std::uint64_t{4});
  CHECK_EQ(iw::ring_queue<int>(64).capacity(), std::uint64_t{64});
  // Above 2^63 the rounding loop used to wrap to 0 and spin forever.
  bool threw = false;
  try {
    iw::ring_queue<int> r(~std::uint64_t{0});
  } catch (const std::length_error&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(ring_ticket_wraparound) {
  // Tickets start 6 below 2^64 and cross zero; FIFO order, full and empty still hold.
  const std::uint64_t start = ~std::uint64_t{0} - 5;
  iw::ring_queue<std::int64_t> r(4, start);
  std::int64_t next_in = 0, next_out = 0;
  int bad = 0;
  for (int round = 0; round < 10; ++round) {
    for (int i = 0; i < 4; ++i) bad += !r.try_push(next_in++);
    bad += r.try_push(-1);  // full
    for (int i = 0; i < 3; ++i) {
      auto v = r.try_pop();
      bad += !v || *v != next_out++;
    }
    auto v = r.try_pop();
    bad += !v || *v != next_out++;
    bad += r.try_pop().has_value();  // empty
  }
  CHECK_EQ(bad, 0);
  CHECK(r.enq_peek() < start);  // it really wrapped
  // Two producers and two consumers across the wrap: every value exactly once.
  iw::ring_queue<std::int64_t> q(8, ~std::uint64_t{0} - 1000);
  constexpr int per = 20000;
  std::vector<std::atomic<int>> seen(2 * per);
  std::atomic<int> got{0};
  std::vector<std::thread> ts;
  for (int t = 0; t < 2; ++t)
    ts.emplace_back([&, t] {
      for (int i = 0; i < per; ++i)
        while (!q.try_push(t * per + i)) std::this_thread::yield();
    });
  for (int t = 0; t < 2; ++t)
    ts.emplace_back([&] {
      while (got.load() < 2 * per) {
        if (auto v = q.try_pop()) {
          seen[static_cast<std::size_t>(*v)].fetch_add(1);
          got.fetch_add(1);
        } else {
          std::this_thread::yield();
        }
      }
    });
  for (auto& th : ts) th.join();
  int wrong = 0;
  for (auto& s : seen) wrong += s.load() != 1;
  CHECK_EQ(wrong, 0);
}

TEST(explorer_counts_do_not_depend_on_earlier_threads) {
  // Domains scan only the slots that used them, so other threads that ran earlier in the
  // process (raising the highest slot number ever handed out) do not change the search.
  iw::sim::explore_options o;
  std::size_t before = iw::sim::explore("treiber-ebr", o).schedules;
  std::atomic<int> arrived{0};
  std::vector<std::thread> ts;
  iw::ebr_domain<> other;
  for (int t = 0; t < 24; ++t)
    ts.emplace_back([&] {
      iw::ebr_domain<>::guard g(other);  // takes a slot and uses a domain with it
      arrived.fetch_add(1);
      while (arrived.load() < 24) std::this_thread::yield();  // all hold a slot at once
    });
  for (auto& th : ts) th.join();
  CHECK_EQ(iw::sim::explore("treiber-ebr", o).schedules, before);
  CHECK_EQ(iw::sim::explore("set-ebr", o).schedules, std::size_t{1542});  // as in the README
}
