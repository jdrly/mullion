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
#include "mullion_deptrack.hpp"
#include "mullion_residency.hpp"
#include "mullion_allocation.hpp"
#include "rc/util_rc_ptr.hpp"
#include "mullion_buffer.hpp"
#include "thread.hpp"
#include "util_flags.hpp"
#include "util_svector.hpp"
#include <array>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <unordered_map>

namespace mullion {

enum class TextureAllocationFlag : uint32_t {
  GpuReadonly = 0,
  NoTracking = 0,
  GpuPrivate = 1,
  CpuInvisible = 1,
  CpuWriteCombined = 2,
  OwnedByCommandList = 3,
  GpuManaged = 4,
  Shared = 5,
  ShaderReadonly = 6,
  AllocatedOnHeap = 7,
};

struct TextureViewDescriptor {
  WMTPixelFormat format    : 24;
  WMTTextureType type      : 8;
  uint32_t firstMiplevel   : 4 = 0;
  uint32_t miplevelCount   : 4 = 1;
  uint32_t firstArraySlice : 12 = 0;
  uint32_t arraySize       : 12 = 1;
};

struct TextureViewKey {
  union {
    struct {
      uint64_t index       : 27;
      uint64_t array_type  : 1; // as Metal has it: 1DArray, 2DArray, CubeArray and 2DMultisampleArray
      uint64_t mip_count   : 4;
      uint64_t mip_start   : 4;
      uint64_t array_start : 12;
      uint64_t mip_end     : 4;
      uint64_t array_end   : 12;
    };
    uint64_t impl_;
  };

  TextureViewKey() {
    impl_ = 0;
  }
  TextureViewKey(const TextureViewDescriptor &descriptor, unsigned index, unsigned total_mip_count) {
    mip_start = descriptor.firstMiplevel;
    array_start = descriptor.firstArraySlice;
    mip_end = descriptor.firstMiplevel + descriptor.miplevelCount;
    array_end = descriptor.firstArraySlice + descriptor.arraySize;
    mip_count = total_mip_count;
    array_type = 0b0101001010 >> uint32_t(descriptor.type) & 1;
    this->index = index;
  }
  TextureViewKey(uint64_t impl) {
    impl_ = impl;
  }
  operator uint64_t() const {
    return impl_;
  }
};

class Texture;
class TextureAllocation;
class D3D11TexturePool;

class TextureView {
public:
  virtual ~TextureView() {};

  void incRef();
  void decRef();

  WMT::Reference<WMT::Texture> texture;
  uint64_t gpuResourceID;
  TextureAllocation *allocation; // `TextureAllocation` holds strong reference to `TextureView`
  TextureViewKey key;
  // no Metal view: one in another layout of an allocation without Metal's format view, of a texture that moves to an
  // allocation with it before the view's first use (Texture::deferFormatView)
  bool awaitsMove = false;

  TextureView(const TextureView &) = delete;
  TextureView(TextureView &&) = delete;
  TextureView &operator=(const TextureView &) = delete;
  TextureView &operator=(TextureView &&) = delete;
  TextureView(TextureAllocation *allocation);
  TextureView(TextureAllocation *allocation, unsigned index, TextureViewDescriptor descriptor);
  TextureView(TextureAllocation *allocation, unsigned index, TextureViewDescriptor descriptor, std::nullptr_t);

private:
  std::atomic<uint32_t> refcount_ = {0u};
};

class TextureViewRef : public Rc<TextureView> {
public:
  using Rc<TextureView>::Rc;

  WMT::Texture
  texture() const {
    if (!*this)
      return {};
    return ptr()->texture;
  }

  TextureViewRef &
  operator=(TextureView &ref) {
    return (*this = &ref);
  }
};

class TextureAllocation final : public Allocation {
  friend class Texture;

  /**
   * notes on thread-safety:
   * all states in `TextureAllocation` is either immutable or only accessed by `mullion-encode-thread`
   */

public:

  WMT::Texture texture() const {
    return obj_;
  }

  Flags<TextureAllocationFlag>
  flags() const {
    return flags_;
  }

  Texture *descriptor;
  void *mappedMemory;
  uint64_t gpuResourceID;
  mach_port_t machPort;
  // made with Metal's format view (WMTTextureUsagePixelFormatView)
  bool formatView;
  small_vector<GenericAccessTracker, 1> fenceTrackers;

private:
  // memory: the host memory `buffer` wraps, if it does
  TextureAllocation(
      Texture *descriptor, WMT::Reference<WMT::Buffer> &&buffer, void *mapped_buffer, std::shared_ptr<void> memory,
      const WMTTextureInfo &info, unsigned bytes_per_row, Flags<TextureAllocationFlag> flags
  );
  TextureAllocation(
      Texture *descriptor, WMT::Reference<WMT::Texture> &&texture, const WMTTextureInfo &textureDescriptor,
      Flags<TextureAllocationFlag> flags
  );

  void free();
  // resident with `allocation`, the texture, its buffer or the heap it is on, until the texture is freed
  Rc<TextureAllocation> enter(const std::shared_ptr<DeviceResidency> &residency, WMT::Allocation allocation);

  TextureAllocation(const TextureAllocation &) = delete;
  TextureAllocation(TextureAllocation &&) = delete;

  std::shared_ptr<void> memory_;
  WMT::Reference<WMT::Texture> obj_;
  WMT::Reference<WMT::Buffer> buffer_;
  std::shared_ptr<DeviceResidency> residency_;
  WMT::Reference<WMT::Allocation> resident_;
  uint32_t version_ = 0;
  Flags<TextureAllocationFlag> flags_;
  small_vector<TextureViewRef, 4> cached_view_;
  // cached_view_'s views as an array Texture::view reads without the texture's lock: every view an encoder looks up
  // took a shared lock (two calls into ntdll), 15% of the encoding thread's time for a draw a texture. a view is added
  // under the lock, written past the count readers use and then counted; a longer array is made by doubling, and the
  // ones before it are kept until the allocation goes, so a reader never reads freed memory
  std::atomic<TextureView *const *> published_views_{nullptr};
  std::atomic<uint32_t> published_count_{0};
  uint32_t published_capacity_ = 0;
  std::vector<std::unique_ptr<TextureView *[]>> published_arrays_;

  void publishViews();

public:
  // the pool that keeps the allocation when its last reference goes, with the description Metal made it from and the
  // memory it counts for
  std::shared_ptr<D3D11TexturePool> recycler;
  WMTTextureInfo recycle_info{};
  uint64_t recycle_size = 0;
  // the last ResourceInitializer upload that writes it, which drops its reference before the GPU has run it
  uint64_t recycle_upload = 0;
};

class Texture {

public:
  uint32_t refCount() const { return refcount_.load(); }
  void incRef();
  void decRef();

  TextureViewKey createView(TextureViewDescriptor const &descriptor);

  constexpr TextureAllocation *
  current() {
    return current_.ptr();
  }

  const WMTTextureInfo &info() const { return info_; }

  WMTTextureType
  textureType() const {
    return info_.type;
  }

  WMTPixelFormat
  pixelFormat() const {
    return info_.pixel_format;
  }

  WMTTextureType
  textureType(TextureViewKey view) {
    std::shared_lock<mullion::shared_mutex> lock(mutex_);
    return viewDescriptors_[view.index].type;
  }

  WMTPixelFormat
  pixelFormat(TextureViewKey view) {
    std::shared_lock<mullion::shared_mutex> lock(mutex_);
    return viewDescriptors_[view.index].format;
  }

  WMTTextureUsage
  usage() const {
    return info_.usage;
  }

  bool
  isSparse() const {
    return info_.placement_sparse_page_size != 0;
  }

  unsigned
  sampleCount() const {
    return info_.sample_count;
  }

  unsigned
  width() const {
    return info_.width;
  }

  unsigned
  height() const {
    return info_.height;
  }

  unsigned
  depth() const {
    return info_.depth;
  }

  unsigned
  width(TextureViewKey view) {
    return std::max(info_.width >> view.mip_start, 1u);
  }

  unsigned
  height(TextureViewKey view) {
    return std::max(info_.height >> view.mip_start, 1u);
  }

  unsigned
  depth(TextureViewKey view) const {
    return std::max(info_.depth >> view.mip_start, 1u);
  }

  /**
  \warning for cube texture, this would be multiple of 6.
  */
  unsigned
  arrayLength() const {
    switch (info_.type) {
    case WMTTextureTypeCubeArray:
    case WMTTextureTypeCube:
      return info_.array_length * 6;
    default:
      break;
    }
    return info_.array_length;
  }

  unsigned
  arrayLength(TextureViewKey view) {
    return view.array_end - view.array_start;
  }

  unsigned
  miplevelCount() const {
    return info_.mipmap_level_count;
  }

  TextureViewKey fullView;
  Rc<Texture> chroma;
  // the 2D array shaders write the samples of a multisample texture through, a layer per slice and sample (SM 6.7's
  // writable MSAA textures, SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT); on that array, how many samples a slice has
  Rc<Texture> planes;
  uint32_t plane_count = 0;
  // a compressed texture's casts Metal has no view of (VulkanOn12, Format List Casting): `blocks`, a texture per mip of
  // a block a texel, which uncompressed views are of, and `twins`, a texture per other compressed format. the texture
  // holds their contents, except what the GPU wrote to its blocks since a barrier ordered it (MTLD3D12CommandList)
  std::vector<Rc<Texture>> blocks, twins;
  // an uncompressed texture's lazy cross-family cast twin (with WMTTextureUsagePixelFormatView): allocated on first
  // cross-family view so the main texture keeps Apple GPU lossless compression and is never renamed
  Rc<Texture> cast_twin;
  Texture *cast_owner = nullptr;
  // 0 = synced, 1 = main written, 2 = cast_twin written
  mutable std::atomic<uint8_t> cast_twin_dirty{0};
  mutable std::atomic<bool> main_writable{false};
  mutable std::atomic<bool> cast_twin_writable{false};
  Rc<Buffer> render_buffer;
  uint32_t render_buffer_offset = 0;

  Texture *
  plane(unsigned index) {
    return index && chroma ? chroma.ptr() : this;
  }
  // the most detailed level a shader samples (ID3D11DeviceContext::SetResourceMinLOD), as of the commands encoded
  float minLOD = 0;
  // its samples all lie at the pixel center (D3D11_CENTER_MULTISAMPLE_PATTERN, D3D11.3 19.2.4.1)
  bool centered = false;
  // each of its samples is two of the resource's (RasterSampleCount)
  bool paired = false;
  // pooled committed RT/DSV without CREATE_NOT_ZEROED: cleared for free on full Clear/Discard, or lazily zeroed on GPU
  mutable std::atomic<bool> needs_zero{false};
  // private, of one subresource, and only ever sampled: a snapshot can stand in for it (SnapshotUpdate)
  bool private_sampled = false;
  // placed on a heap or reserved: can participate in D3D12 aliasing barriers
  bool aliasable = false;

  // what allocate gives Metal
  WMTTextureInfo allocationInfo(Flags<TextureAllocationFlag> flags, WMTTextureUsage usage) const;
  // `usage`: more than the texture's own
  Rc<TextureAllocation> allocate(Flags<TextureAllocationFlag> flags, WMTTextureUsage usage = WMTTextureUsageUnknown);
  Rc<TextureAllocation> allocate(Flags<TextureAllocationFlag> flags, WMT::Heap heap, uint64_t heap_offset = 0);

  // a texture made without Metal's format view, which costs its lossless compression, though a view of it may cast
  // across layouts (its typeless family's): the first such view makes an allocation with the usage, which a context
  // moves the texture to before the view's first use (MTLD3D11Device::PrepareFormatView), and meanwhile an allocation
  // without the usage makes no such view
  void deferFormatView();
  // whether a view in `format` may need the allocation formatViewMove makes
  bool castsWithoutFormatView(WMTPixelFormat format) const;
  // the allocation with Metal's format view the texture moves to, made once: null where it was made before, and one
  // without a texture where Metal could not make it, which the next call tries again. its caller serializes calls
  Rc<TextureAllocation> formatViewMove();
  Rc<TextureAllocation> import(mach_port_t mach_port);
  // an allocation of a Metal texture another API made, of this texture's description (D3D11On12's wrapped resources).
  // heap: the one the texture is on, if any
  Rc<TextureAllocation> wrap(
      WMT::Reference<WMT::Texture> &&texture, const WMTTextureInfo &info, Flags<TextureAllocationFlag> flags,
      WMT::Heap heap
  );

  TextureView &view(TextureViewKey key);
  TextureView &view(TextureViewKey key, TextureAllocation *allocation);

  // the view a shader that declares an array, or none, reads through
  TextureViewKey
  checkViewUseArray(TextureViewKey key, bool isArray) {
    return likely(key.array_type == isArray) ? key : viewOfOtherArrayness(key);
  }
  TextureViewKey checkViewUseFormat(TextureViewKey key, WMTPixelFormat format);

  Rc<TextureAllocation> rename(Rc<TextureAllocation> &&newAllocation);
  Rc<TextureAllocation> rename(Rc<TextureAllocation> &&newAllocation, std::vector<TextureViewRef> &retiredViews);

  // residency: as Buffer's
  Texture(const WMTTextureInfo &info, WMT::Device device, std::shared_ptr<DeviceResidency> residency);

  Texture(
      unsigned bytes_per_image, unsigned bytes_per_row, const WMTTextureInfo &info, WMT::Device device,
      std::shared_ptr<DeviceResidency> residency
  );

private:
  TextureViewKey viewOfOtherArrayness(TextureViewKey key);
  void prepareAllocationViews(TextureAllocation* allocation);
  // a view in another layout than the texture's own, not its sRGB twin, needs Metal's format view
  bool castsLayout(WMTPixelFormat format) const;

  enum class FormatView : uint8_t { Fixed, Deferred, Moved };
  std::atomic<FormatView> format_view_ = FormatView::Fixed;

  WMTTextureInfo info_;
  unsigned bytes_per_image_ = 0;
  unsigned bytes_per_row_ = 0;

  Rc<TextureAllocation> current_;
  uint32_t version_ = 0;
  std::atomic<uint32_t> refcount_ = {0u};

  small_vector<TextureViewDescriptor, 4> viewDescriptors_;
  // each of viewDescriptors_ by its fields as one word (ViewWord), which createView finds a view it has by
  std::unordered_map<uint64_t, uint32_t> viewIndices_;
  mullion::shared_mutex mutex_;
  WMT::Device device_;
  std::shared_ptr<DeviceResidency> residency_;
};

// Direct3D 11's private textures released lately, still in the device's residency set: a texture of the same Metal
// description and flags made next takes one, without a new Metal texture or a change of the set, instead of new memory,
// which the kernel wires and zeroes at the first submission naming it (5.1 ms a frame for four 4096x4096 RGBA8 targets
// on an M6, d3d11_perf_probe big_targets). such a texture has its last contents: its maker writes all of it, as it does
// a new one's (ResourceInitializer). the pool holds at most a sixteenth of the working set, and no more than 512 MiB,
// for 2 seconds, left out of QueryVideoMemoryInfo's usage
class D3D11TexturePool final : public std::enable_shared_from_this<D3D11TexturePool> {
public:
  // uploads: the event ResourceInitializer signals, which outlives the device's last allocate. pooled: told of each
  // change of the bytes held
  D3D11TexturePool(WMT::Device device, WMT::Event uploads, std::function<void(int64_t)> &&pooled);

  // the latest released allocation of the description of `texture`, which has had none, or null. it takes no new memory
  Rc<TextureAllocation> reuse(Texture &texture, Flags<TextureAllocationFlag> flags);
  // a new one, which comes here when it is released
  Rc<TextureAllocation> allocate(Texture &texture, Flags<TextureAllocationFlag> flags);
  // of an allocation whose last reference went, which no command in flight but an upload names any more (commands
  // retain what they use: ArgumentEncodingContext::retainAllocation). true where the pool holds a reference again
  bool recycle(TextureAllocation *allocation);
  // gives back what was pooled before `age` milliseconds ago, everything with 0, and says how many bytes that is. Metal
  // has them back at the residency set's next commit
  uint64_t age(uint64_t age);
  void age();
  // the device goes: nothing more is pooled
  void close();
  static constexpr uint64_t kAge = 2000;

private:
  struct Parked {
    Rc<TextureAllocation> allocation;
    uint64_t at;
  };
  // every field of the description Metal reads, and the flags
  using Key = std::array<uint32_t, 11>;
  static Key KeyOf(const WMTTextureInfo &info, Flags<TextureAllocationFlag> flags);

  Rc<TextureAllocation> take(const Key &key);
  // under mutex_: out of the pool, into `out`
  void remove(std::multimap<Key, std::list<Parked>::iterator>::iterator entry, std::list<Parked> &out);
  // under mutex_: the longest parked goes, to be freed after the lock
  void evict(std::list<Parked> &freed);

  WMT::Device device_;
  WMT::SharedEvent uploads_;
  std::function<void(int64_t)> pooled_;
  const uint64_t limit_;
  mullion::mutex mutex_;
  std::list<Parked> parked_;                                  // the longest parked first
  std::multimap<Key, std::list<Parked>::iterator> matching_; // of each key, in parked_'s order
  uint64_t bytes_ = 0;
  uint64_t uploaded_ = 0; // the last of uploads_ seen done
  bool closed_ = false;
  std::atomic<uint64_t> oldest_ = 0;
};

class RenamableTexturePool {
public:
  void incRef();
  void decRef();
  Rc<TextureAllocation> getNext(uint64_t frame_);

  RenamableTexturePool(Texture *texture, size_t capacity,Flags<TextureAllocationFlag> allocation_flags);

private:
  Rc<Texture> texture_;
  std::vector<Rc<TextureAllocation>> allocations_;
  uint64_t last_frame_ = 0;
  Flags<TextureAllocationFlag> allocation_flags_;
  unsigned capacity_;
  unsigned current_index_ = 0;
  std::atomic<uint32_t> refcount_ = {0u};
};

} // namespace mullion