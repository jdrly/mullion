/*
 * Copyright 2026 Feifan He for CodeWeavers
 * Copyright 2026 Marc-Aurel Zent for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once

#include "Metal.hpp"
#include "mullion_allocation.hpp"
#include "mullion_capture.hpp"
#include "mullion_command.hpp"
#include "mullion_command_list.hpp"
#include "mullion_context.hpp"
#include "mullion_diag.hpp"
#include "mullion_counter.hpp"
#include "mullion_gw2_mtl4_timestamps.hpp"
#include "mullion_query.hpp"
#include "mullion_resource_initializer.hpp"
#include "mullion_ring_bump_allocator.hpp"
#include "mullion_statistics.hpp"
#include "log/log.hpp"
#include "thread.hpp"
#include "util_cpu_fence.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

namespace mullion {

template <typename T> class moveonly_list {
public:
  moveonly_list(T *storage, size_t size) : storage(storage), size_(size) {
    for (unsigned i = 0; i < size_; i++) {
      new (storage + i) T();
    }
  }

  moveonly_list(const moveonly_list &copy) = delete;
  moveonly_list(moveonly_list &&move) {
    storage = move.storage;
    move.storage = nullptr;
    size_ = move.size_;
    move.size_ = 0;
  };

  ~moveonly_list() {
    for (unsigned i = 0; i < size_; i++) {
      storage[i].~T();
    }
  };

  T &
  operator[](int index) {
    return storage[index];
  }

  std::span<T>
  span() const {
    return std::span<T>(storage, size_);
  }

  T *
  data() const {
    return storage;
  }

  size_t
  size() const {
    return size_;
  }

private:
  T *storage;
  size_t size_;
};

constexpr uint32_t kCommandChunkCount = 32;

class CommandQueue;

class CommandChunk {
public:
  CommandChunk(const CommandChunk &) = delete; // delete copy constructor

  void *
  allocate_cpu_heap(size_t size, size_t alignment);

  template <CommandWithContext<ArgumentEncodingContext> F>
  void
  emitcc(F &&func) {
    list_enc.emit(std::forward<F>(func), allocate_cpu_heap(list_enc.calculateCommandSize<F>(), 16));
  }

  // `cmdbuf`: a Metal 3 command buffer, or the chunk's Mtl4Encoding
  template <typename CommandBuffer>
  void
  encode(CommandBuffer cmdbuf, ArgumentEncodingContext &enc, const bool &cancelled) {
    enc.$$setEncodingContext(
      chunk_id,
      frame_
    );
    auto& statistics = enc.currentFrameStatistics();
    auto t0 = clock::now();
    list_enc.execute(enc);
    if (cancelled)
      return;
    if constexpr (std::is_same_v<CommandBuffer, WMT::CommandBuffer>)
      attached_cmdbuf = cmdbuf;
    auto t1 = clock::now();
    readback = diag::profile ? enc.flushCommands<true>(cmdbuf, chunk_id, chunk_event_id)
                            : enc.flushCommands<false>(cmdbuf, chunk_id, chunk_event_id);
    auto t2 = clock::now();
    statistics.encode_prepare_interval += (t1 - t0);
    statistics.encode_flush_interval += (t2 - t1);
  };

  uint64_t chunk_id;
  uint64_t chunk_event_id;
  uint64_t frame_;
  uint64_t signal_frame_latency_fence_;
  std::function<void()> completed;
  gw2::ChunkReadbacks readback;
  uint64_t resource_initializer_event_id;

private:
  CommandQueue *queue;
  WMT::Reference<WMT::CommandBuffer> attached_cmdbuf;
  // the chunk's work before its present, committed before attached_cmdbuf (SplitForPresent); null for most chunks.
  // the timestamp readback names it, so it goes after the readback does
  WMT::Reference<WMT::CommandBuffer> split_cmdbuf;
  // on Metal 4, in place of both
  gw2::Mtl4Chunk mtl4;

  // `each` gets every command buffer the chunk has committed, of either Metal, and whether it is the last
  template <typename Each>
  void
  forEachCommandBuffer(Each &&each) {
    auto left = mtl4.buffers.size() + mtl4.handoffs.size() + bool(split_cmdbuf) + bool(attached_cmdbuf);
    if (split_cmdbuf)
      each(split_cmdbuf, !--left);
    if (attached_cmdbuf)
      each(attached_cmdbuf, !--left);
    for (auto &buffer : mtl4.buffers)
      each(buffer, !--left);
    for (auto &handoff : mtl4.handoffs)
      each(handoff.cmdbuf, !--left);
  }

  CommandList<ArgumentEncodingContext> list_enc;
  AllocationRefTracking ref_tracker;

  friend class CommandQueue;

public:
  CommandChunk() {}

  void
  reset() noexcept {
    signal_frame_latency_fence_ = ~0ull;
    completed = {};
    readback = {};
    list_enc.reset();
    ref_tracker.clear();
    attached_cmdbuf = nullptr;
    split_cmdbuf = nullptr;
    mtl4.Reset();
  }
};

class CommandQueue {

private:
  void CommitChunkInternal(CommandChunk &chunk, uint64_t seq);

  uint32_t EncodingThread();

  uint32_t WaitForFinishThread();

  std::atomic_uint64_t ready_for_encode = 1; // we start from 1, so 0 is always coherent
  std::atomic_uint64_t ready_for_commit = 1;
  std::atomic_uint64_t chunk_ongoing = 0;
  CpuFence cpu_coherent;
  CpuFence frame_latency_fence_;
  std::atomic_bool stopped;
  std::atomic_bool draining_ = false;
  uint64_t drain_last_seq_ = 0;
  bool encoding_cancelled_ = false;

  std::array<CommandChunk, kCommandChunkCount> chunks;
  uint64_t encoder_seq = 1;
  uint64_t frame_count = 0;
  // DXGI's default (IDXGIDevice1::SetMaximumFrameLatency)
  static constexpr uint32_t kDefaultLatency = 3;
  uint32_t max_latency_ = kDefaultLatency;

  struct ProfileQueue {
    static inline std::atomic_uint64_t queues{0};
    std::string id = str::format("d3d11:", ++queues);
    std::array<diag::ProfileBuffer, kCommandChunkCount> buffers;
  };
  std::unique_ptr<ProfileQueue> profile_ = diag::profile ? std::make_unique<ProfileQueue>() : nullptr;

  mullion::thread encodeThread;
  mullion::thread finishThread;
  WMT::Device device;
  // MULLION_PRESENT_SPLIT=1: the present pass gets a command buffer of its own (SplitForPresent)
  const bool present_split_;
  WMT::Reference<WMT::CommandQueue> commandQueue;
  // MULLION_RESIDENCY_SET=1: the device's residency set, which commandQueue has; null without it. before the encoding
  // context, the initializer and the counters, which hold allocations until they go
  gw2::QueueResidency residency_;
  // MULLION_METAL4=1: the Metal 4 queue that chunks go to in place of commandQueue, which keeps the work that Metal 4
  // hands to Metal 3; null without it, or where something is missing. it has the residency set, so it is after it
  std::unique_ptr<gw2::Mtl4Queue> mtl4_;

  // of the encode thread: commits a command buffer of commandQueue, after what its commands added to the residency set
  void Commit(WMT::CommandBuffer cmdbuf);

  // MULLION_STATS=1: the RESIDENCY and DEPS lines, each window, as a frame's last chunk ends one
  void LogEncodeTotals();
  uint64_t logged_frames_ = 0;
  std::chrono::steady_clock::time_point logged_ = std::chrono::steady_clock::now();

  obj_handle_t shared_event_listener;
  mullion::thread event_listener_thread;

  friend class CommandChunk;
  uint64_t
  GetNextEncoderId() {
    return encoder_seq++;
  }

  RingBumpState<StagingBufferBlockAllocator> staging_allocator;
  RingBumpState<GpuPrivateBufferBlockAllocator> copy_temp_allocator;
  RingBumpState<StagingBufferBlockAllocator, kCommandChunkGPUHeapSize> argbuf_allocator;
  RingBumpState<HostBufferBlockAllocator, kCommandChunkCPUHeapSize, mullion::null_mutex> cpu_command_allocator;
  RingBumpState<HostBufferBlockAllocator, 0x1000 /* 4kB */> reftracker_storage_allocator;
  CaptureState capture_state;

public:
  InternalCommandLibrary cmd_library;
  ArgumentEncodingContext argument_encoding_ctx;
  WMT::Reference<WMT::SharedEvent> event;
  std::uint64_t current_event_seq_id = 0;
  FrameStatisticsContainer statistics;
  ResourceInitializer initializer;
  CounterPool counter_pool;
  diag::TimestampSamples timestamp_samples;

  CommandQueue(WMT::Device device);

  ~CommandQueue();

  void Shutdown();
  void Drain();

  void WaitSharedEvent(WMT::SharedEvent event, uint64_t value) {
    while (event.signaledValue() < value) {
      if (stopped.load(std::memory_order_acquire) || draining_.load(std::memory_order_acquire)) {
        encoding_cancelled_ = true;
        return;
      }
      event.waitUntilSignaledValue(value, 100);
    }
  }

  void OnCompletion(uint64_t seq, std::function<void()> &&action) {
    auto &completed = chunks[seq % kCommandChunkCount].completed;
    completed = [previous = std::move(completed), action = std::move(action)] {
      if (previous)
        previous();
      action();
    };
  }


  CommandChunk *
  CurrentChunk() {
    auto id = ready_for_encode.load(std::memory_order_relaxed);
    return &chunks[id % kCommandChunkCount];
  };

  uint64_t
  CoherentSeqId() {
    return cpu_coherent.signaledValue();
  };

  uint64_t
  CurrentSeqId() {
    return ready_for_encode.load(std::memory_order_relaxed);
  };

  uint64_t
  GetNextEventSeqId() {
    return ++current_event_seq_id;
  };

  uint64_t
  GetCurrentEventSeqId() {
    return current_event_seq_id;
  };


  uint64_t
  SignaledEventSeqId() {
    return event.signaledValue();
  };

  obj_handle_t GetSharedEventListener() {
    return shared_event_listener;
  }

  /**
  This is not thread-safe!
  CurrentChunk & CommitCurrentChunk should be called on the same thread

  */
  void CommitCurrentChunk();

  bool
  SplitsPresents() const {
    return present_split_;
  }

  // of the encode thread, before chunk `seq`'s present pass: commits what the chunk has encoded into `cmdbuf`, so the
  // GPU works on it while nextDrawable blocks, and returns the command buffer the rest goes in. The queue's order and
  // the passes' fences keep the present behind the work. Returns `cmdbuf` where it can't split
  WMT::CommandBuffer SplitForPresent(uint64_t seq, WMT::CommandBuffer cmdbuf);

  // of the encode thread, on Metal 4: a command buffer of commandQueue that runs after what `encoding` has so far and
  // what `before` adds, which is asked only where Metal gives one
  template <typename Before>
  WMT::CommandBuffer
  BeginMetal3(gw2::Mtl4Encoding &encoding, Before &&before) {
    return encoding.BeginMetal3(commandQueue, before);
  }

  // the pipelines EmulatedCommandContext draws its marshals with: DrawAuto's, the geometry and the tessellation ones
  std::array<WMT::RenderPipelineState, 3>
  MarshalPipelines() {
    auto &commands = argument_encoding_ctx.emulated_cmd;
    return {commands.draw_auto_arguments_marshal, commands.gs_draw_arguments_marshal,
            commands.ts_draw_arguments_marshal};
  }

  WMTSampleBufferAttachmentInfo ProfilePass(EncoderData *pass, diag::ProfileBuffer *&buffer);

  uint64_t CurrentFrameSeq() {
    return frame_count + 1;
  }

  FrameStatistics& CurrentFrameStatistics() {
    return statistics.at(frame_count);
  }

  void
  PresentBoundary() {
    statistics.compute(frame_count);
    frame_count++;
    statistics.at(frame_count).reset();
    // After present N-th frame (N starts from 1), wait for (N - max_latency)-th frame to finish rendering 
    if (likely(frame_count > max_latency_)) {
      auto t0 = clock::now();
      auto began = diag::profile && frame_latency_fence_.signaledValue() < frame_count - max_latency_ ? diag::Now() : 0;
      frame_latency_fence_.wait(frame_count - max_latency_);
      if (began)
        diag::Waited("latency", began);
      auto t1 = clock::now();
      statistics.at(frame_count).present_latency_interval += (t1 - t0);
    }
    statistics.at(frame_count).latency = max_latency_;
  }

  uint32_t GetMaxLatency() { return max_latency_; }

  // 0 is the default again
  void SetMaxLatency(uint32_t value) { max_latency_ = value ? value : kDefaultLatency; };

  void
  WaitCPUFence(uint64_t seq) {
    auto began = diag::profile && cpu_coherent.signaledValue() < seq ? diag::Now() : 0;
    cpu_coherent.wait(seq);
    if (began)
      diag::Waited("cpu", began);
  };

  std::tuple<WMT::Buffer, uint64_t>
  AllocateStagingBuffer(size_t size, size_t alignment) {
    auto [block, offset] = staging_allocator.allocate(ready_for_encode, cpu_coherent.signaledValue(), size, alignment);
    return {block.buffer, offset};
  }

  std::pair<WMT::Buffer, uint64_t>
  AllocateTempBuffer(uint64_t seq, size_t size, size_t alignment) {
    auto [block, offset] = copy_temp_allocator.allocate(seq, cpu_coherent.signaledValue(), size, alignment);
    return {block.buffer, offset};
  }

  AllocatedTempBufferSlice
  AllocateTempBuffer1(uint64_t seq, size_t size, size_t alignment) {
    auto [block, offset] = copy_temp_allocator.allocate(seq, cpu_coherent.signaledValue(), size, alignment);
    return {block.buffer, offset, block.gpu_address};
  }

  std::tuple<void *, WMT::Buffer, uint64_t>
  AllocateArgumentBuffer(uint64_t seq, size_t size) {
    auto [block, offset] = argbuf_allocator.allocate(seq, cpu_coherent.signaledValue(), size, 64);
    return {ptr_add(block.mapped_address, offset), block.buffer, offset};
  }

  // an argument buffer the GPU reaches by address too: its mapping, buffer, offset and GPU address
  std::tuple<void *, WMT::Buffer, uint64_t, uint64_t>
  AllocateAddressedArgumentBuffer(uint64_t seq, size_t size) {
    auto [block, offset] = argbuf_allocator.allocate(seq, cpu_coherent.signaledValue(), size, 64);
    return {ptr_add(block.mapped_address, offset), block.buffer, offset, block.gpu_address + offset};
  }

  void *
  AllocateCommandData(size_t size, size_t alignment) {
    auto [block, offset] =
        cpu_command_allocator.allocate(ready_for_encode, cpu_coherent.signaledValue(), size, alignment);
    return ptr_add(block.ptr, offset);
  }

  void Retain(uint64_t seq, Allocation *allocation);
};

} // namespace mullion
