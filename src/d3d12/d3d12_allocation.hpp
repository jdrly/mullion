#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <mutex>

namespace mullion::allocation {

inline uint64_t
Product(uint64_t count, uint64_t stride) {
  return stride && count <= UINT64_MAX / stride ? count * stride : 0;
}

inline uint64_t
Aligned(uint64_t bytes, uint64_t alignment) {
  if (!std::has_single_bit(alignment) || bytes > UINT64_MAX - (alignment - 1))
    return 0;
  return (bytes + (alignment - 1)) & ~(alignment - 1);
}

inline bool
TimestampsFit(uint64_t count, uint64_t max_count) {
  return count && count <= max_count && count <= (256ull << 20) / sizeof(uint64_t);
}

inline uint64_t
TextureBytes(
    uint32_t width, uint32_t height, uint32_t depth, uint32_t layers, uint32_t samples, uint32_t levels,
    uint32_t element, uint32_t block
) {
  if (!block)
    return 0;
  uint64_t total = 0;
  uint64_t stride = Product(Product(layers, samples), element);
  for (uint32_t mip = 0; mip < levels; ++mip) {
    auto columns = Aligned(width, block) / block;
    auto rows = Aligned(height, block) / block;
    auto bytes = Product(Product(columns, rows), Product(depth, stride));
    if (!bytes || bytes > UINT32_MAX - total)
      return 0;
    total += bytes;
    width = std::max(1u, width / 2);
    height = std::max(1u, height / 2);
    depth = std::max(1u, depth / 2);
  }
  return total;
}

class WorkingSet {
  friend class Reservation;
  std::mutex mutex_;
  uint64_t pending_ = 0;
};

class Reservation {
  WorkingSet *set_ = nullptr;
  uint64_t bytes_ = 0;

public:
  Reservation() = default;
  Reservation(const Reservation &) = delete;
  Reservation &operator=(const Reservation &) = delete;

  bool
  acquire(WorkingSet &set, const auto &device, uint64_t bytes) {
    const uint64_t limit = device.recommendedMaxWorkingSetSize() / 20 * 19;
    std::lock_guard lock(set.mutex_);
    const uint64_t used = device.currentAllocatedSize();
    if (set_ || !bytes || used > limit || set.pending_ > limit - used || bytes > limit - used - set.pending_)
      return false;
    set.pending_ += bytes;
    set_ = &set;
    bytes_ = bytes;
    return true;
  }

  ~Reservation() {
    if (set_) {
      std::lock_guard lock(set_->mutex_);
      set_->pending_ -= bytes_;
    }
  }
};

}
