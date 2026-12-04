// A lock-free hash map with split-ordered lists (Shalev and Shavit 2006, "Split-ordered
// lists: lock-free extensible hash tables").
//
// All entries live in one Harris-Michael list sorted by the bit-reversed hash. Bucket b is a
// pointer to a dummy node with key reverse(b), so a bucket's entries are the contiguous run
// after its dummy. Doubling the bucket count never moves a node: the new bucket b + 2^i is
// split off its parent b lazily, by inserting a new dummy into the parent's run the first time
// someone uses it. Bucket pointers sit in segments of 1024 that are allocated on demand and
// never freed, so the table grows to at most 2^20 buckets.
//
// Keys are 64-bit integers and values are trivially copyable. put() inserts only if absent
// (values are immutable once published), get() returns a copy, erase() removes.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

#include "ironwood/order.hpp"
#include "ironwood/ordered_list.hpp"
#include "ironwood/policy.hpp"

namespace iw {

template <class V, class D>
class so_map {
  static_assert(std::is_trivially_copyable_v<V>, "values are copied out of protected nodes");
  template <class U>
  using atomic = typename D::template atomic<U>;

 public:
  struct node {
    atomic<std::uintptr_t> next{0};
    std::uint64_t okey = 0;
    std::uint64_t key = 0;
    V value{};
    bool dummy = false;
    node() = default;
    node(std::uint64_t o, std::uint64_t k, V v, bool d) : okey(o), key(k), value(v), dummy(d) {}
  };
  using core = detail::list_core<node, D>;
  static constexpr std::size_t seg_size = 1024;
  static constexpr std::size_t max_segments = 1024;

  // initial_buckets is rounded up to a power of two and clamped to [1, 2^20] (0 used to index
  // past the segment table); max_load is entries per bucket before doubling.
  explicit so_map(D& d, std::uint64_t initial_buckets = 16, std::uint64_t max_load = 2)
      : d_(d), max_load_(max_load) {
    std::uint64_t n = 1;
    while (n < initial_buckets && n < seg_size * max_segments) n <<= 1;
    node* zero = d_.template create<node>(0, 0, V{}, true);
    // Relaxed: the map is not shared until construction finishes (see ms_queue).
    head_.store(core::bits(zero), mo::relaxed);
    bucket_slot(0).store(zero, mo::relaxed);
    buckets_.store(n, mo::relaxed);
  }
  so_map(const so_map&) = delete;
  so_map& operator=(const so_map&) = delete;
  ~so_map() {
    if (!d_.quarantine()) {
      node* n = core::ptr(detail::peek(head_));
      while (n) {
        node* next = core::ptr(detail::peek(n->next));
        d_.discard(n);
        n = next;
      }
    }
    for (auto& s : segs_) delete detail::peek(s);
  }

  bool put(std::uint64_t k, V v) {
    typename D::guard g(d_);
    std::uint64_t h = hash(k);
    node* b = bucket(g, h & (buckets_.load(mo::acquire) - 1));
    bool added = false;
    std::uint64_t o = regular_key(h);
    core::insert(d_, g, b->next, o, k, [&] { return d_.template create<node>(o, k, v, false); }, added);
    if (added) {
      // Relaxed: the count only steers resizing; a stale value delays or hastens a doubling.
      std::uint64_t n = count_.fetch_add(1, mo::relaxed) + 1;
      std::uint64_t size = buckets_.load(mo::relaxed);
      if (n > size * max_load_ && size * 2 <= seg_size * max_segments)
        // Release: pairs with the acquire loads of the bucket count, so a thread that uses a
        // new bucket also sees the insert that triggered the doubling (not needed for safety:
        // any bucket's dummy leads into the same list). Failure is fine: someone else doubled.
        buckets_.compare_exchange_strong(size, size * 2, mo::release, mo::relaxed);
    }
    return added;
  }

  std::optional<V> get(std::uint64_t k) {
    typename D::guard g(d_);
    std::uint64_t h = hash(k);
    // Acquire: pairs with the release doubling, see put().
    node* b = bucket(g, h & (buckets_.load(mo::acquire) - 1));
    typename core::position p;
    if (!core::find(d_, g, b->next, regular_key(h), k, p)) return std::nullopt;
    return p.cur->value;  // protected by slot 1
  }

  bool erase(std::uint64_t k) {
    typename D::guard g(d_);
    std::uint64_t h = hash(k);
    node* b = bucket(g, h & (buckets_.load(mo::acquire) - 1));
    if (!core::remove(d_, g, b->next, regular_key(h), k)) return false;
    // Relaxed: see put().
    count_.fetch_sub(1, mo::relaxed);
    return true;
  }

  std::uint64_t bucket_count() const noexcept { return detail::peek(buckets_); }
  const atomic<std::uintptr_t>& head_link() const noexcept { return head_; }

  // A 64-bit bijective mixer (the splitmix64 finalizer), cut to 63 bits. Two keys can share a
  // hash; the list orders them by key, so that is only a slower path.
  static std::uint64_t hash(std::uint64_t k) noexcept {
    k ^= k >> 30;
    k *= 0xBF58476D1CE4E5B9ull;
    k ^= k >> 27;
    k *= 0x94D049BB133111EBull;
    k ^= k >> 31;
    return k >> 1;
  }
  static std::uint64_t reverse(std::uint64_t x) noexcept {
    std::uint64_t r = 0;
    for (int i = 0; i < 64; ++i) {
      r = (r << 1) | (x & 1);
      x >>= 1;
    }
    return r;
  }
  static std::uint64_t regular_key(std::uint64_t h) noexcept { return reverse(h) | 1; }
  static std::uint64_t dummy_key(std::uint64_t b) noexcept { return reverse(b); }

 private:
  struct segment {
    std::array<atomic<node*>, seg_size> b{};
  };

  atomic<node*>& bucket_slot(std::uint64_t b) {
    auto& s = segs_[b / seg_size];
    // Acquire: pairs with the release CAS that installed the segment.
    segment* seg = s.load(mo::acquire);
    if (seg == nullptr) {
      segment* fresh = new segment();
      // acq_rel: release publishes the zeroed slots; acquire (on failure, via the failure
      // order) lets us use the winner's segment.
      if (s.compare_exchange_strong(seg, fresh, mo::acq_rel, mo::acquire))
        seg = fresh;
      else
        delete fresh;
    }
    return seg->b[b % seg_size];
  }

  // The dummy node of bucket b, creating it (and its ancestors) if needed. Dummies are never
  // removed, so they need no protection.
  node* bucket(typename D::guard& g, std::uint64_t b) {
    atomic<node*>& slot = bucket_slot(b);
    // Acquire: pairs with the release store below so the dummy's fields are visible.
    node* d = slot.load(mo::acquire);
    if (d) return d;
    std::uint64_t parent = b;
    for (int i = 63; i >= 0; --i)
      if (parent >> i) {
        parent &= ~(std::uint64_t{1} << i);
        break;
      }
    node* pd = bucket(g, parent);
    bool added = false;
    std::uint64_t o = dummy_key(b);
    node* dn = core::insert(d_, g, pd->next, o, 0, [&] { return d_.template create<node>(o, 0, V{}, true); }, added);
    // Release: publishes the dummy to bucket readers. Several threads may store the same
    // pointer (the list holds exactly one dummy per okey), which is harmless.
    slot.store(dn, mo::release);
    return dn;
  }

  D& d_;
  std::uint64_t max_load_;
  atomic<std::uintptr_t> head_{0};
  atomic<std::uint64_t> buckets_{0};
  atomic<std::uint64_t> count_{0};
  std::array<atomic<segment*>, max_segments> segs_{};
};

}  // namespace iw
