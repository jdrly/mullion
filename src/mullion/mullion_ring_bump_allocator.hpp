#pragma once

#include "Metal.hpp"
#include "log/log.hpp"
#include "mullion_residency.hpp"
#include "thread.hpp"
#include "util_likely.hpp"
#include "util_math.hpp"
#include <cstring>
#include <memory>
#include <mutex>
#include <queue>

namespace mullion {

constexpr size_t kStagingBlockSize = 0x2000000; // 32MB
constexpr size_t kStagingBlockSizeForDeferredContext = 0x200000; // 2MB
constexpr size_t kStagingBlockLifetime = 300;

template <typename Allocator, size_t BlockSize = kStagingBlockSize, class mutex = mullion::mutex> class RingBumpState {

public:

  static constexpr size_t block_size = BlockSize;

  RingBumpState(Allocator &&allocator) : allocator_(std::move(allocator)) {}

  std::pair<typename Allocator::Block &, uint64_t>
  allocate(uint64_t seq_id, uint64_t coherent_id, size_t size, size_t alignment);

  void free_blocks(uint64_t coherent_id);

private:
  struct Allocation {
    size_t allocated_size;
    size_t total_size;
    uint64_t last_used_seq_id;
    uint64_t inc_time_to_live;
    Allocator::Block block;
  };

  Allocation &allocate_or_reuse_block(uint64_t seq_id, uint64_t coherent_id, size_t block_size);

  std::pair<typename Allocator::Block &, uint64_t>
  suballocate(Allocation &allocation, size_t size, size_t alignment) {
    auto offset = align(allocation.allocated_size, alignment);
    allocation.allocated_size = offset + size;
    return {allocation.block, offset};
  };

  std::queue<Allocation> fifo;
  mutex mutex_;
  Allocator allocator_;
};

// a block of a Metal buffer, in the device's residency set while it exists where its allocator has the set
struct ResidentBufferBlock {
  std::shared_ptr<void> memory; // the host memory the buffer wraps, if it does
  WMT::Reference<WMT::Buffer> buffer;
  uint64_t gpu_address = 0;
  std::shared_ptr<DeviceResidency> residency;

  ResidentBufferBlock() = default;
  ResidentBufferBlock(ResidentBufferBlock &&) = default;

  ~ResidentBufferBlock() {
    if (residency)
      residency->Remove(buffer, memory);
  }

  explicit
  operator bool() const {
    return bool(buffer);
  }
};

class GpuPrivateBufferBlockAllocator {
public:
  GpuPrivateBufferBlockAllocator(
      WMT::Device device, WMTResourceOptions block_options, std::shared_ptr<DeviceResidency> residency
  ) :
      residency_(std::move(residency)) {
    device_ = device;
    buffer_info_.memory.set(nullptr);
    buffer_info_.options = block_options;
  }

  using Block = ResidentBufferBlock;

  Block
  allocate(size_t block_size) {
    Block block{};
    buffer_info_.length = block_size;
    block.buffer = device_.newBuffer(buffer_info_);
    block.gpu_address = buffer_info_.gpu_address;
    if (block.buffer) {
      residency_->Add(block.buffer);
      block.residency = residency_;
    }
    return block;
  };

private:
  std::shared_ptr<DeviceResidency> residency_;
  WMT::Device device_;
  WMTBufferInfo buffer_info_;
};

// a place in a staging block for the CPU to write and the GPU to read
struct StagingSlice {
  WMT::Buffer buffer;
  uint64_t offset;
  void *mapped; // of the slice's first byte, or null where the process cannot reach it (i386)

  void
  updateContents(uint64_t at, const void *data, uint64_t length) {
    if (likely(mapped != nullptr))
      memcpy(static_cast<char *>(mapped) + at, data, length);
    else if (buffer)
      buffer.updateContents(offset + at, data, length);
  }
};

class StagingBufferBlockAllocator {
public:
  // residency: null where encoders only bind the blocks, which makes them resident
  StagingBufferBlockAllocator(
      WMT::Device device, WMTResourceOptions block_options, bool placed_buffer,
      std::shared_ptr<DeviceResidency> residency
  ) :
      residency_(std::move(residency)) {
    device_ = device;
    buffer_info_ = block_options;
    placed_buffer_ = placed_buffer;
  }

  struct Block : ResidentBufferBlock {
    void *mapped_address = nullptr;

    StagingSlice
    slice(uint64_t offset) const {
      return {buffer, offset, mapped_address ? static_cast<char *>(mapped_address) + offset : nullptr};
    }
  };

  Block
  allocate(size_t block_size) {
    Block block{};
    if (placed_buffer_)
      block.memory = std::shared_ptr<void>(malloc(block_size), free);
    WMTBufferInfo info;
    info.options = buffer_info_;
    info.memory.set(block.memory.get());
    info.length = block_size;
    block.buffer = device_.newBuffer(info);
    block.mapped_address = info.memory.get_accessible_or_null();
    block.gpu_address = info.gpu_address;
    if (residency_ && block.buffer) {
      residency_->Add(block.buffer);
      block.residency = residency_;
    }
    return block;
  };

private:
  std::shared_ptr<DeviceResidency> residency_;
  WMT::Device device_;
  WMTResourceOptions buffer_info_;
  bool placed_buffer_;
};

class HostBufferBlockAllocator {
public:
  class Block {
  public:
    void *ptr;

    Block() = default;

    Block(const Block &) = delete;
    Block(Block &&move) {
      ptr = move.ptr;
      move.ptr = nullptr;
    };

    ~Block() {
      if (ptr) {
        free(ptr);
        ptr = nullptr;
      }
    };

    explicit
    operator bool() const {
      return ptr;
    }
  };

  Block
  allocate(size_t block_size) {
    Block block{};
    block.ptr = malloc(block_size);
    return block;
  };
};

template <typename Allocator, size_t BlockSize, class mutex>
std::pair<typename Allocator::Block &, uint64_t>
RingBumpState<Allocator, BlockSize, mutex>::allocate(
    uint64_t seq_id, uint64_t coherent_id, size_t size, size_t alignment
) {
  std::lock_guard<mutex> lock(mutex_);
  while (!fifo.empty()) {
    auto &latest = fifo.back();
    if (!latest.total_size || (align(latest.allocated_size, alignment) + size) > latest.total_size) {
      break;
    }
    latest.last_used_seq_id = seq_id;
    latest.inc_time_to_live = 0;
    return suballocate(latest, size, alignment);
  }
  return suballocate(
      allocate_or_reuse_block(
          seq_id, coherent_id, std::max(size, BlockSize) // in case required size is larger than block size
      ),
      size, alignment
  );
};

template <typename Allocator, size_t BlockSize, class mutex>
void
RingBumpState<Allocator, BlockSize, mutex>::free_blocks(uint64_t coherent_id) {
  std::lock_guard<mutex> lock(mutex_);
  while (!fifo.empty()) {
    auto &front = fifo.front();
    if (front.last_used_seq_id > coherent_id)
      break;
    auto expired = (coherent_id - front.last_used_seq_id) > kStagingBlockLifetime ||
                   front.inc_time_to_live > kStagingBlockLifetime || coherent_id == -1ull;
    auto adhoc = front.total_size != BlockSize;
    if (expired || adhoc) {
      // can be deallocated
      fifo.pop();
      continue;
    }
    front.inc_time_to_live++;
    break;
  }
};

template <typename Allocator, size_t BlockSize, class mutex>
RingBumpState<Allocator, BlockSize, mutex>::Allocation &
RingBumpState<Allocator, BlockSize, mutex>::allocate_or_reuse_block(
    uint64_t seq_id, uint64_t coherent_id, size_t block_size
) {
  while (!fifo.empty()) {
    auto &front = fifo.front();
    if (front.last_used_seq_id < coherent_id) {
      if (front.total_size != BlockSize) {
        fifo.pop();
        continue;
      } else if (front.total_size >= block_size) {
        front.last_used_seq_id = seq_id;
        front.allocated_size = 0;
        front.inc_time_to_live = 0;
        fifo.push(std::move(front));
        fifo.pop();
        return fifo.back();
      }
      WARN("forced to allocate new block of size ", block_size);
    }
    break;
  }
  auto block = allocator_.allocate(block_size);
  // one Metal made no buffer for has no room for a later allocation, but stays until the GPU is done with seq_id: the
  // caller may write to its host memory
  auto total_size = block ? block_size : 0;
  fifo.push({
      .allocated_size = 0,
      .total_size = total_size,
      .last_used_seq_id = seq_id,
      .inc_time_to_live = 0,
      .block = std::move(block),
  });
  return fifo.back();
};

} // namespace mullion