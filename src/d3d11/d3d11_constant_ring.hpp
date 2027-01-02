#pragma once

#include "d3d11_resource.hpp"
#include "mullion_buffer.hpp"
#include "mullion_command_queue.hpp"
#include "util_math.hpp"
#include <cstring>
#include <list>
#include <vector>

namespace mullion {

// What UpdateSubresource last wrote over the whole of a constant buffer on the immediate context, which engines do
// thousands of times a frame. It goes to the next free bytes of a block of shared memory and records nothing, where a
// rename of the buffer's own memory is a command for the encoding thread. The context's draws and dispatches read it
// there (MTLD3D11DeviceContextImplBase::BoundConstants).
//
// A buffer whose own memory is behind has a row here. Before anything else reads or writes the buffer, the context
// settles it: writes the contents to the buffer's own memory and drops the row (SettleConstants). Anything else is a
// map, a copy, an update of a part, and a command list, which names the buffer and not its contents. A buffer that
// none of the last kKept chunks updated is settled too, so that its block comes free.
//
// A block is written again once no row is in it and the GPU has finished the last chunk that reads it. Until one is,
// there is another: however much a chunk writes, it writes over nothing that is still to be read.
class ConstantRing {
  struct Block {
    Rc<BufferAllocation> memory;
    uint32_t used = 0;
    uint32_t rows = 0;
    // the last chunks that wrote to it and that read from it
    uint64_t written = 0, read = 0;

    bool
    Free(uint64_t coherent) const {
      return !rows && read <= coherent;
    }
  };

public:
  // what a slot shows a shader of a buffer. an update of a larger one renames it
  static constexpr uint32_t kLargest = D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;

  enum class Update { Written, Same, Refused };

  struct Row {
    Com<D3D11ResourceCommon, false> buffer;
    Block *block;
    uint32_t offset;
    uint64_t written; // the chunk

    void *
    Contents() const {
      return static_cast<std::byte *>(block->memory->mappedMemory(0)) + offset;
    }
    uint64_t
    Address() const {
      return block->memory->gpuAddress() + offset;
    }
  };

  ConstantRing(CommandQueue &queue, WMT::Device device, const std::shared_ptr<DeviceResidency> &residency) :
      queue_(queue),
      buffer_(new Buffer(kBlock, device, residency)) {}

  const std::vector<Row> &
  Rows() const {
    return rows_;
  }

  // the contents newer than the buffer's own memory, or null
  Row *
  Find(const D3D11ResourceCommon *buffer) {
    return buffer->constants_row_ ? &rows_[buffer->constants_row_ - 1] : nullptr;
  }

  // the buffer's new contents, which its bindings have to be encoded again for unless they are the Same. Refused
  // without memory for them: the buffer's own has to take them
  Update
  Write(D3D11ResourceCommon *buffer, const void *data) {
    const uint32_t length = buffer->constants_length_;
    const uint64_t seq = queue_.CurrentSeqId();
    auto row = Find(buffer);
    if (row && row->written == seq && length <= kCompared && !std::memcmp(row->Contents(), data, length))
      return Update::Same;
    if ((blocks_.empty() || blocks_.back().used + length > kBlock) && !NextBlock()) {
      if (row)
        Drop(row);
      return Update::Refused;
    }
    auto &block = blocks_.back();
    if (row) {
      row->block->rows--;
    } else {
      row = &rows_.emplace_back(Row{buffer});
      buffer->constants_row_ = uint32_t(rows_.size());
    }
    row->block = &block;
    row->offset = block.used;
    row->written = block.written = seq;
    block.rows++;
    block.used += align(length, kAlignment);
    Copy(row->Contents(), data, length);
    return Update::Written;
  }

  // the memory a draw or dispatch reads the row in, for its chunk to keep, or null where the chunk has it already
  Rc<BufferAllocation>
  Read(const Row &row) {
    const auto seq = queue_.CurrentSeqId();
    return std::exchange(row.block->read, seq) == seq ? nullptr : row.block->memory;
  }

  // the last row takes its place. it may have had the buffer's last reference
  void
  Drop(Row *row) {
    row->block->rows--;
    row->buffer->constants_row_ = 0;
    if (row != &rows_.back()) {
      *row = std::move(rows_.back());
      row->buffer->constants_row_ = uint32_t(row - rows_.data() + 1);
    }
    rows_.pop_back();
  }

  // the first chunk that keeps what it updated a row
  uint64_t
  KeptSince() const {
    const auto seq = queue_.CurrentSeqId();
    return seq > kKept ? seq - kKept : 0;
  }

  void
  FreeIdle() {
    const auto seq = queue_.CurrentSeqId(), coherent = queue_.CoherentSeqId();
    while (blocks_.size() > 1 && blocks_.front().Free(coherent) && blocks_.front().written + kIdle < seq)
      blocks_.pop_front();
  }

private:
  static constexpr uint32_t kBlock = 4 << 20;
  static constexpr uint32_t kAlignment = 256;
  // comparing more costs about what it saves
  static constexpr uint32_t kCompared = 1024;
  // a game commits a frame in a few chunks, so a buffer it updates every frame, or every other, stays
  static constexpr uint64_t kKept = 4;
  // the chunks a block goes unwritten before it is freed, more than it takes to come round
  static constexpr uint64_t kIdle = 16;

  // whole constants, in line: memcpy is a call into Wine's C runtime, which copies eight bytes at a time. from 4 KB
  // they go past the caches, where only the GPU reads them
  static void
  Copy(void *to, const void *from, uint32_t length) {
    using Pair = uint8_t __attribute__((vector_size(32), aligned(16), may_alias));
    using Source = uint8_t __attribute__((vector_size(32), aligned(1), may_alias));
    auto out = static_cast<Pair *>(to);
    auto in = static_cast<const Source *>(from);
    const uint32_t pairs = length / sizeof(Pair);
#if defined(__clang__) && (defined(__aarch64__) || defined(__arm64ec__))
    if (length >= 4096)
      for (uint32_t i = 0; i < pairs; i++)
        __builtin_nontemporal_store(Pair(in[i]), &out[i]); // stnp
    else
#endif
      for (uint32_t i = 0; i < pairs; i++)
        out[i] = in[i]; // stp
    if (length % sizeof(Pair))
      std::memcpy(&out[pairs], &in[pairs], 16);
  }

  // the block written longest ago, if it is free, or a new one
  bool
  NextBlock() {
    if (!blocks_.empty() && blocks_.front().Free(queue_.CoherentSeqId())) {
      blocks_.splice(blocks_.end(), blocks_, blocks_.begin());
      blocks_.back().used = 0;
      return true;
    }
    Flags<BufferAllocationFlag> flags;
#ifdef __i386__
    flags.set(BufferAllocationFlag::CpuPlaced);
#endif
    auto memory = buffer_->allocate(flags);
    if (!memory->mappedMemory(0))
      return false;
    blocks_.emplace_back(Block{std::move(memory)});
    return true;
  }

  CommandQueue &queue_;
  Rc<Buffer> buffer_; // whose allocations the blocks are
  std::list<Block> blocks_;
  std::vector<Row> rows_;
};

} // namespace mullion
