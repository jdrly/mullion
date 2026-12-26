/*
 * Copyright 2026 Feifan He for CodeWeavers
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
#include "mullion_buffer.hpp"
#include "mullion_context.hpp"
#include "mullion_metal4.hpp"
#include "mullion_ring_bump_allocator.hpp"
#include "mullion_texture.hpp"
#include <deque>
#include <memory>
#include <vector>

namespace mullion {

constexpr size_t kResourceInitializerCpuCommandHeapSize = 0x100000; // 1MB
constexpr size_t kResourceInitializerGpuUploadHeapSize = 0x2000000; // 32MB
constexpr size_t kResourceInitializerGpuUploadHeapAlignment = 256;
constexpr size_t kResourceInitializerChunks = 2;

static_assert(kResourceInitializerChunks > 1);

// the first contents of D3D11's resources, on a queue of their own: a Metal 4 one, or a Metal 3 one where there is no
// Metal 4. the GPU runs them beside the frames, and the work that uses them waits for event()
class ResourceInitializer {
public:
  ResourceInitializer(WMT::Device device, std::shared_ptr<DeviceResidency> residency);
  ~ResourceInitializer();

  uint64_t initWithZero(BufferAllocation *buffer, uint64_t offset, uint64_t length);

  uint64_t initDepthStencilWithZero(
      const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level, uint32_t dsv_planar
  );
  uint64_t
  initRenderTargetWithZero(const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level);
  uint64_t initWithZero(const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level);
  uint64_t initWithData(
      const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level, const void *data,
      size_t row_pitch, size_t depth_pitch, uint32_t format_flags
  );

  /*
   * Flush pending works and return the event id to wait
   * 0 may be returned, meaning no work to wait
   */
  uint64_t flushToWait();

  void
  wait(uint64_t seq_id) {
    if (metal4_)
      complete(seq_id);
    else
      upload_queue_event_.waitUntilSignaledValue(seq_id, -1);
  }

  // on Metal 4, until the GPU is done with every upload up to this one, whose resources go then. event() has reached it
  // after, also where an upload failed: whoever waits for a chunk calls this first, as the chunk waits for the event
  void complete(uint64_t seq_id);

  WMT::Event
  event() {
    return upload_queue_event_;
  }

private:
  // a committed Metal 4 upload. the queue has the device's residency set, which an allocation leaves with its last
  // reference: these keep what the GPU still uses in it
  struct Upload {
    uint64_t seq_id = 0;
    Submissions submissions;
    std::vector<Rc<Allocation>> allocations;
    std::shared_ptr<ResidentBufferBlock> zeros;
  };

  uint64_t flushInternal();
  // the uploads the event says are done, under mutex_
  void retireUploads();

  uint64_t initDepthStencilWithData(
      const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level, const void *data,
      size_t row_pitch, bool is_d24s8
  );

  struct ClearRenderPassInfo {
    WMTRenderPassInfo info;
    ClearRenderPassInfo *next;
  };

  bool
  idle() {
    if (blit_cmd_head.next.ptr)
      return false;
    if (clear_render_pass_head.next)
      return false;
    return true;
  }

  void reset();

  template <typename CommandBuffer> void encode(CommandBuffer &cmdbuf);

  template <typename T>
  T *
  allocateCpuHeap() {
    constexpr size_t size = sizeof(T);
    constexpr size_t alignment = alignof(T);
    size_t adjustment = align_forward_adjustment((void *)cpu_command_heap_offset, alignment);
    auto aligned = cpu_command_heap_offset + adjustment;
    if (aligned + size > kResourceInitializerCpuCommandHeapSize)
      return nullptr;
    cpu_command_heap_offset = aligned + size;
    return reinterpret_cast<T *>(ptr_add(cpu_command_heap, aligned));
  }

  template <typename T>
  bool
  allocateBlit(T **p) {
    if (auto ptr = (wmtcmd_base *)allocateCpuHeap<T>()) {
      blit_cmd_tail->next.set(ptr);
      blit_cmd_tail = ptr;
      ptr->next.set(nullptr);
      // a flush before the caller has written it (ALLOC_BLIT of a second command) encodes nothing for it
      ptr->type = WMTBlitCommandNop;
      *p = (T *)ptr;
      return true;
    }
    return false;
  }

  bool
  allocateClear(WMTRenderPassInfo **p) {
    if (auto ptr = allocateCpuHeap<ClearRenderPassInfo>()) {
      clear_render_pass_tail->next = ptr;
      clear_render_pass_tail = ptr;
      ptr->next = nullptr;
      WMT::InitializeRenderPassInfo(ptr->info);
      *p = &ptr->info;
      return true;
    }
    return false;
  }

  StagingSlice allocateGpuHeap(size_t size);

  WMT::Buffer allocateZeroBuffer(size_t size);

  // until the pending work is committed, and on Metal 4 until the GPU is done with it
  void retain(Allocation *allocation);

  uint64_t current_seq_id_ = 1;
  uint64_t cached_coherent_seq_id = 0;
  WMT::Device device_;
  // null without Metal 4, where upload_queue_ takes the uploads
  std::unique_ptr<Metal4Queue> metal4_;
  // null without metal4_: Metal 3 encoders make what they name resident
  std::shared_ptr<DeviceResidency> residency_;
  WMT::Reference<WMT::CommandQueue> upload_queue_;
  WMT::Reference<WMT::SharedEvent> upload_queue_event_;
  std::shared_ptr<ResidentBufferBlock> zero_buffer_;
  size_t zero_buffer_size_ = 0;
  mullion::mutex mutex_;
  // held while an upload is waited for and removed, taken before mutex_: they are waited for one at a time, in order
  // (Metal4Queue::Wait)
  mullion::mutex completion_mutex_;
  std::deque<Upload> uploads_;

  void *cpu_command_heap;
  size_t cpu_command_heap_size;
  size_t cpu_command_heap_offset;

  RingBumpState<StagingBufferBlockAllocator, kResourceInitializerGpuUploadHeapSize> gpu_command_heap_allocator;

  wmtcmd_blit_nop blit_cmd_head;
  wmtcmd_base *blit_cmd_tail;

  ClearRenderPassInfo clear_render_pass_head;
  ClearRenderPassInfo *clear_render_pass_tail;

  std::vector<Rc<Allocation>> retained_;
};

} // namespace mullion