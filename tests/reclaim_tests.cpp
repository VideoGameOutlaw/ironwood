// Reclamation: what is freed when, and what quarantine catches. Threads are sequenced with
// explicit handshakes, never with sleeps.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <future>
#include <thread>

#include "harness.hpp"
#include "ironwood/hooked_atomic.hpp"
#include "ironwood/reclaim/ebr.hpp"
#include "ironwood/reclaim/hazard.hpp"
#include "ironwood/thread_slot.hpp"

namespace {
struct cell {
  iw::jitter_policy::atomic<std::uint64_t> v{7};
};
using jebr = iw::ebr_domain<iw::jitter_policy>;
using jhp = iw::hp_domain<iw::jitter_policy>;
}  // namespace

TEST(ebr_waits_for_readers) {
  jebr d({{true, false}, 1});
  cell* c = d.create<cell>();
  std::promise<void> entered, release;
  std::shared_future<void> rel = release.get_future().share();
  std::thread reader([&] {
    jebr::guard g(d);
    entered.set_value();
    rel.wait();
  });
  entered.get_future().wait();
  d.retire(c);
  for (int i = 0; i < 5; ++i) d.collect();
  CHECK(!iw::node_heap::is_dead(c));  // the reader's critical section pins it
  CHECK_EQ(d.pending(), std::size_t{1});
  release.set_value();
  reader.join();
  for (int i = 0; i < 3; ++i) d.collect();
  CHECK(iw::node_heap::is_dead(c));
  CHECK_EQ(d.pending(), std::size_t{0});
  // Quarantine: the freed node's atomic reports itself dead.
  CHECK(!c->v.alive());
}

TEST(hp_protects_published_node) {
  jhp d({{true, false}, 1});
  cell* c = d.create<cell>();
  iw::jitter_policy::atomic<cell*> src{c};
  std::promise<void> protected_p, release;
  std::shared_future<void> rel = release.get_future().share();
  std::thread reader([&] {
    jhp::guard g(d);
    cell* p = g.protect(0, src);
    CHECK(p == c);
    protected_p.set_value();
    rel.wait();
    CHECK_EQ(p->v.load(std::memory_order_relaxed), std::uint64_t{7});
  });
  protected_p.get_future().wait();
  src.store(nullptr);
  d.retire(c);
  d.collect();
  CHECK(!iw::node_heap::is_dead(c));
  release.set_value();
  reader.join();
  d.collect();
  CHECK(iw::node_heap::is_dead(c));
  CHECK_EQ(iw::jitter_hook::use_after_free_count().load(), std::uint64_t{0});
}

TEST(quarantine_counts_use_after_free) {
  jebr d({{true, false}, 1});
  cell* c = d.create<cell>();
  d.retire(c);
  for (int i = 0; i < 3; ++i) d.collect();
  CHECK(iw::node_heap::is_dead(c));
  std::uint64_t before = iw::jitter_hook::use_after_free_count().load();
  (void)c->v.load(std::memory_order_relaxed);  // deliberately touches poisoned memory (kept by quarantine)
  CHECK_EQ(iw::jitter_hook::use_after_free_count().load(), before + 1);
  iw::jitter_hook::use_after_free_count().store(before);
}

TEST(double_free_is_reported) {
  iw::ebr_domain<> d({{true, false}, 1});
  cell* c = d.create<cell>();
  d.retire(c);
  d.retire(c);
  for (int i = 0; i < 3; ++i) d.collect();
  CHECK_EQ(d.double_frees(), std::size_t{1});
}

namespace {
// A node that counts its destructions, to see exactly when a domain frees it.
std::atomic<int> destroyed{0};
struct counted {
  iw::native_policy::atomic<std::uint64_t> v{1};
  ~counted() { destroyed.fetch_add(1); }
};
}  // namespace

TEST(ebr_thread_exit_hands_retired_nodes_on) {
  // A thread that exits with nodes in limbo leaves them in its slot's record: they are not
  // freed early, the next thread that gets the slot frees them, and if nobody does, the
  // domain's destructor does.
  destroyed = 0;
  {
    iw::ebr_domain<> d({{}, 1000});  // no automatic collection
    std::size_t slot_a = iw::max_threads;
    std::thread a([&] {
      slot_a = iw::this_thread_slot();
      for (int i = 0; i < 10; ++i) d.retire(d.create<counted>());
    });
    a.join();
    CHECK_EQ(d.pending(), std::size_t{10});
    CHECK_EQ(destroyed.load(), 0);
    std::size_t slot_b = iw::max_threads;
    std::thread b([&] {
      slot_b = iw::this_thread_slot();
      for (int i = 0; i < 3; ++i) d.collect();  // two advances: the limbo is two epochs old
    });
    b.join();
    CHECK_EQ(slot_a, slot_b);  // lowest free slot: b reuses a's
    CHECK_EQ(destroyed.load(), 10);
    CHECK_EQ(d.pending(), std::size_t{0});
    std::thread c([&] { d.retire(d.create<counted>()); });
    c.join();
    CHECK_EQ(destroyed.load(), 10);
  }
  CHECK_EQ(destroyed.load(), 11);  // the domain freed what thread c left behind
}

TEST(hp_thread_exit_and_domain_teardown) {
  destroyed = 0;
  {
    iw::hp_domain<> d({{}, 1000});
    std::thread a([&] {
      for (int i = 0; i < 5; ++i) d.retire(d.create<counted>());
    });
    a.join();
    CHECK_EQ(d.pending(), std::size_t{5});
    CHECK_EQ(destroyed.load(), 0);
  }
  CHECK_EQ(destroyed.load(), 5);
}

TEST(stalled_reader_ebr_grows_hp_bounded) {
  // The documented trade-off: a reader stalled inside an operation stops all EBR reclamation,
  // while under hazard pointers it pins only what its slots hold.
  constexpr int n = 1000;
  for (int scheme = 0; scheme < 2; ++scheme) {
    std::promise<void> entered, release;
    std::shared_future<void> rel = release.get_future().share();
    std::size_t pending = 0;
    if (scheme == 0) {
      jebr d({{true, false}, 1});
      std::thread reader([&] {
        jebr::guard g(d);
        entered.set_value();
        rel.wait();
      });
      entered.get_future().wait();
      for (int i = 0; i < n; ++i) d.retire(d.create<cell>());
      pending = d.pending();
      release.set_value();
      reader.join();
      CHECK_EQ(pending, std::size_t{n});  // nothing could be freed
    } else {
      jhp d({{true, false}, 8});
      cell* pinned = d.create<cell>();
      iw::jitter_policy::atomic<cell*> src{pinned};
      std::thread reader([&] {
        jhp::guard g(d);
        g.protect(0, src);
        entered.set_value();
        rel.wait();
      });
      entered.get_future().wait();
      src.store(nullptr);
      d.retire(pinned);
      for (int i = 0; i < n; ++i) d.retire(d.create<cell>());
      pending = d.pending();
      CHECK(!iw::node_heap::is_dead(pinned));
      release.set_value();
      reader.join();
      CHECK(pending <= 1 + 8);  // the pinned node plus fewer than one scan's worth
    }
  }
}

TEST(hp_scan_counts_from_last_scan) {
  // With scan_every = 2 and three nodes held by a reader's hazards, every scan keeps three
  // nodes. The next scan must wait for two more retires; scanning on every retire (the old
  // threshold, retired.size() >= scan_every) made each retire cost a full hazard scan.
  jhp d({{true, false}, 2});
  cell* held[3] = {d.create<cell>(), d.create<cell>(), d.create<cell>()};
  iw::jitter_policy::atomic<cell*> src[3] = {{held[0]}, {held[1]}, {held[2]}};
  std::promise<void> entered, release;
  std::shared_future<void> rel = release.get_future().share();
  std::thread reader([&] {
    jhp::guard g(d);
    for (int i = 0; i < 3; ++i) g.protect(i, src[i]);
    entered.set_value();
    rel.wait();
  });
  entered.get_future().wait();
  for (int i = 0; i < 3; ++i) {
    src[i].store(nullptr);
    d.retire(held[i]);
  }
  d.collect();
  CHECK_EQ(d.pending(), std::size_t{3});  // all three are still protected
  cell* x = d.create<cell>();
  d.retire(x);  // 4 retired, 3 kept: below 3 + 2, no scan
  CHECK(!iw::node_heap::is_dead(x));
  cell* y = d.create<cell>();
  d.retire(y);  // 5: scan, frees x and y
  CHECK(iw::node_heap::is_dead(x));
  CHECK(iw::node_heap::is_dead(y));
  CHECK_EQ(d.pending(), std::size_t{3});
  release.set_value();
  reader.join();
}
