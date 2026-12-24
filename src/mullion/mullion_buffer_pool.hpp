#pragma once
#include "Metal.hpp"
#include "thread.hpp"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace mullion {

// a Metal buffer of its own memory, without the state of the allocation it was in
struct BufferBacking {
  std::shared_ptr<void> memory; // the host memory it wraps, if any. before the buffer, so it is freed after
  WMT::Reference<WMT::Buffer> buffer;
  WMTBufferInfo info; // as Metal filled it in; its length is the backing's capacity
};

// buffers no allocation has, kept for the next one of their options and capacity. a backing keeps the bytes of its
// last use. callers keep them resident (DeviceResidency)
class BufferPool {
public:
  static constexpr uint64_t kMinCapacity = 256, kMaxCapacity = 4ull << 20, kMaxBytes = 64ull << 20;
  // a smaller backing counts as this much of kMaxBytes, which bounds how many there are
  static constexpr uint64_t kMinCharge = 16ull << 10;

  // of the backing for `length` bytes: the next power of two, or 0 where the pool takes none so long
  static constexpr uint64_t
  Capacity(uint64_t length) {
    return length > kMaxCapacity ? 0 : std::bit_ceil(std::max(length, kMinCapacity));
  }

  // the one parked last. placed: over host memory of its own, which a 32-bit process can address
  std::optional<BufferBacking>
  Take(WMTResourceOptions options, uint64_t capacity, bool placed) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    auto bucket = buckets_.find({options, capacity, placed});
    if (bucket == buckets_.end() || bucket->second.empty())
      return std::nullopt;
    auto backing = std::move(bucket->second.back().backing);
    bucket->second.pop_back();
    bytes_ -= Charge(capacity);
    return backing;
  }

  // the backings that made room for it, the longest parked first, are the caller's to release
  [[nodiscard]] std::vector<BufferBacking>
  Park(BufferBacking &&backing) {
    std::vector<BufferBacking> evicted;
    const auto capacity = backing.info.length;
    std::lock_guard<mullion::mutex> lock(mutex_);
    bytes_ += Charge(capacity);
    while (bytes_ > kMaxBytes) {
      // each bucket's front is its oldest
      auto oldest = buckets_.end();
      for (auto bucket = buckets_.begin(); bucket != buckets_.end(); ++bucket)
        if (!bucket->second.empty() &&
            (oldest == buckets_.end() || bucket->second.front().order < oldest->second.front().order))
          oldest = bucket;
      auto &parked = oldest->second.front().backing;
      bytes_ -= Charge(parked.info.length);
      evicted.push_back(std::move(parked));
      oldest->second.pop_front();
    }
    auto &bucket = buckets_[{backing.info.options, capacity, backing.memory != nullptr}];
    bucket.push_back({std::move(backing), order_++});
    return evicted;
  }

  [[nodiscard]] std::vector<BufferBacking>
  Drain() {
    std::vector<BufferBacking> drained;
    std::lock_guard<mullion::mutex> lock(mutex_);
    for (auto &[key, bucket] : buckets_)
      for (auto &parked : bucket)
        drained.push_back(std::move(parked.backing));
    buckets_.clear();
    bytes_ = 0;
    return drained;
  }

private:
  struct Parked {
    BufferBacking backing;
    uint64_t order;
  };

  static constexpr uint64_t
  Charge(uint64_t capacity) {
    return std::max(capacity, kMinCharge);
  }

  mullion::mutex mutex_;
  std::map<std::tuple<WMTResourceOptions, uint64_t, bool>, std::deque<Parked>> buckets_;
  uint64_t bytes_ = 0;
  uint64_t order_ = 0;
};

} // namespace mullion
