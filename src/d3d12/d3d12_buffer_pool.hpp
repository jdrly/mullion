#pragma once

#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mullion {

// aligns a committed buffer's requested width up to a size bucket suitable for recycling: powers of two up to 4 KiB
// (minimum 256 bytes, matching BufferAllocation's minimum), then four sub-buckets per power of two (at most 25%
// internal overhead and always a multiple of 256 bytes for CBV and typed texture-buffer alignment)
inline uint64_t
PooledBufferBucketSize(uint64_t width) noexcept {
  if (width <= 256)
    return 256;
  if (width <= 4096)
    return std::bit_ceil(width);
  const unsigned shift = std::bit_width(width - 1) - 3;
  const uint64_t step = 1ull << shift;
  return (width + step - 1) & ~(step - 1);
}

struct PooledBufferKey {
  uint64_t size = 0;
  uint64_t options = 0;

  bool
  operator==(const PooledBufferKey &) const = default;
};

struct PooledBufferKeyHash {
  size_t
  operator()(const PooledBufferKey &key) const noexcept {
    const size_t a = std::hash<uint64_t>()(key.size);
    const size_t b = std::hash<uint64_t>()(key.options);
    return a ^ (b * 0x9e3779b97f4a7c15ull + 0x9e3779b9u + (a << 6) + (a >> 2));
  }
};

// bounded, size-bucketed recycle pool for committed buffers whose GPU work has completed and whose backing Metal
// buffers stay resident until evicted. LIFO per bucket for hot reuse, FIFO across the pool for byte/entry/age eviction
// in O(1) per operation (each bucket's deque stays in the same oldest-to-newest order as `lru_`).
// external synchronization is required for all methods except Oldest().
template <typename Entry> class CommittedBufferPool {
public:
  static constexpr uint64_t kMaxTotalBytes = 128ull << 20;
  static constexpr uint64_t kMaxBufferSize = 16ull << 20;
  static constexpr size_t kMaxEntries = 2048;
  static constexpr uint64_t kMaxAgeMs = 2000;

  uint64_t
  Oldest() const noexcept {
    return oldest_.load(std::memory_order_relaxed);
  }

  uint64_t
  Bytes() const noexcept {
    return bytes_;
  }

  size_t
  Count() const noexcept {
    return count_;
  }

  bool
  Take(PooledBufferKey key, Entry &out, uint64_t &freed_bytes) {
    freed_bytes = 0;
    auto bucket = buckets_.find(key);
    if (bucket == buckets_.end() || bucket->second.empty())
      return false;
    auto it = bucket->second.back();
    bucket->second.pop_back();
    out = std::move(it->allocation);
    freed_bytes = it->key.size;
    bytes_ -= it->key.size;
    count_--;
    lru_.erase(it);
    if (bucket->second.empty())
      buckets_.erase(bucket);
    oldest_.store(lru_.empty() ? 0 : lru_.front().at, std::memory_order_relaxed);
    return true;
  }

  bool
  Insert(
      PooledBufferKey key, Entry &&allocation, uint64_t now, uint64_t byte_limit, std::vector<Entry> &evicted,
      int64_t &net_bytes_delta
  ) {
    net_bytes_delta = 0;
    if (!key.size || key.size > kMaxBufferSize || key.size > byte_limit)
      return false;
    const uint64_t stamped = now ? now : 1;
    lru_.push_back({key, std::move(allocation), stamped});
    auto it = std::prev(lru_.end());
    buckets_[key].push_back(it);
    bytes_ += key.size;
    count_++;
    net_bytes_delta += int64_t(key.size);
    while (bytes_ > byte_limit || count_ > kMaxEntries) {
      net_bytes_delta -= int64_t(EvictOldest(evicted));
    }
    oldest_.store(lru_.empty() ? 0 : lru_.front().at, std::memory_order_relaxed);
    return true;
  }

  void
  EvictAged(uint64_t now, uint64_t max_age, std::vector<Entry> &evicted, uint64_t &evicted_bytes) {
    evicted_bytes = 0;
    while (!lru_.empty() && (!max_age || (now >= lru_.front().at && now - lru_.front().at > max_age)))
      evicted_bytes += EvictOldest(evicted);
    oldest_.store(lru_.empty() ? 0 : lru_.front().at, std::memory_order_relaxed);
  }

private:
  struct Node {
    PooledBufferKey key;
    Entry allocation;
    uint64_t at;
  };

  uint64_t
  EvictOldest(std::vector<Entry> &evicted) {
    auto it = lru_.begin();
    const uint64_t size = it->key.size;
    auto bucket = buckets_.find(it->key);
    assert(bucket != buckets_.end() && !bucket->second.empty() && bucket->second.front() == it);
    bucket->second.pop_front();
    if (bucket->second.empty())
      buckets_.erase(bucket);
    bytes_ -= size;
    count_--;
    evicted.push_back(std::move(it->allocation));
    lru_.pop_front();
    return size;
  }

  std::list<Node> lru_;
  std::unordered_map<PooledBufferKey, std::deque<typename std::list<Node>::iterator>, PooledBufferKeyHash> buckets_;
  uint64_t bytes_ = 0;
  size_t count_ = 0;
  std::atomic<uint64_t> oldest_{0};
};

} // namespace mullion
