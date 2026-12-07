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

#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "com/com_pointer.hpp"
#include "mullion_format.hpp"

namespace mullion {

// a view's length in bytes as a descriptor keeps it, in 32 bits: a view of 4 GiB or more is its whole elements below
// that, which a shader's bounds then hold it to
static uint32_t
ViewBytes(uint32_t Elements, uint32_t Stride) {
  uint64_t bytes = uint64_t(Elements) * Stride;
  return bytes <= UINT32_MAX ? uint32_t(bytes) : UINT32_MAX / Stride * Stride;
}

class MTLD3D12Buffer : public MTLD3D12Pageable<MTLD3D12Resource> {
  D3D12_RESOURCE_DESC desc_;
  D3D12_HEAP_PROPERTIES heap_props_;
  D3D12_HEAP_FLAGS heap_flags_;
  bool reserved_ = false;
  // a Metal buffer of its own over the application's memory (MTLD3D12Device::ImportedBuffer)
  bool imported_ = false;
  // the heap a placed buffer is on, which it keeps: the heap's residency is the buffer's
  // ("A placed resource object holds a reference on the heap it is created on", ID3D12Device::CreateHeap)
  Com<MTLD3D12Heap, false> heap_;
  bool pool_eligible_ = false;
  PooledBufferKey pool_key_{};
  BufferAllocation *pool_allocation_ = nullptr;

public:
  MTLD3D12Buffer(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12Resource>(pDevice) {}

  HRESULT STDMETHODCALLTYPE
  SetName(const WCHAR *name) override {
    HRESULT hr = MTLD3D12Pageable<MTLD3D12Resource>::SetName(name);
    if (buffer && buffer->current())
      LabelForCapture(buffer->current()->buffer().handle, name);
    return hr;
  }

  HRESULT
  Initialize(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
      const D3D12_CLEAR_VALUE *OptimizedClearValue, MTLD3D12Heap *pHeap, UINT64 Offset, bool Reserved = false
  ) {
    if (OptimizedClearValue)
      return FAIL(E_INVALIDARG);

    // TODO: validate and normalize
    desc_ = *pDesc;
    reserved_ = Reserved;
    heap_props_ = *pHeapProps;
    heap_flags_ = HeapFlags;
    heap_ = pHeap;

    if (desc_.Alignment) {
      if (desc_.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
        return FAIL(E_INVALIDARG);
    } else {
      desc_.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    }

    if (pHeap && !pHeap->memory) {
      auto size_and_align = device_->GetMTLDevice().heapBufferSizeAndAlign(desc_.Width, {});
      // the Metal heap is the description's size rounded up to its alignment (MTLD3D12Heap)
      auto heap_desc = pHeap->GetDesc();
      if (size_and_align.size + Offset > align(heap_desc.SizeInBytes, heap_desc.Alignment))
        return FAIL(E_INVALIDARG);
    }

    std::shared_ptr<void> memory;
    uint64_t length = desc_.Width;
    if (pHeap && pHeap->memory) {
      auto size = pHeap->GetDesc().SizeInBytes;
      if (Offset % desc_.Alignment || Offset > size || length > size - Offset)
        return FAIL(E_INVALIDARG);
      // the memory the heap's owner made ends where the heap does: the rest of a 64KB granule past it is not ours to
      // wrap
      length = std::min<uint64_t>(align(length, desc_.Alignment), size - Offset);
      memory = std::shared_ptr<void>(pHeap->memory, (char *)pHeap->memory.get() + Offset);
    } else if (HeapFlags & D3D12_HEAP_FLAG_ALLOW_WRITE_WATCH) {
      SYSTEM_INFO system;
      GetSystemInfo(&system);
      length = align(length, system.dwAllocationGranularity);
      memory = std::shared_ptr<void>(
          VirtualAlloc(nullptr, length, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE),
          [](void *address) { if (address) VirtualFree(address, 0, MEM_RELEASE); }
      );
      if (!memory)
        return FAIL(E_OUTOFMEMORY);
    }
    static const bool pooling = env::getEnvVar("MULLION_D3D12_BUFFER_POOL") != "0";
    const bool standard_heap = pHeapProps->Type == D3D12_HEAP_TYPE_DEFAULT ||
                               pHeapProps->Type == D3D12_HEAP_TYPE_UPLOAD ||
                               pHeapProps->Type == D3D12_HEAP_TYPE_READBACK ||
                               pHeapProps->Type == sdk::D3D12_HEAP_TYPE_GPU_UPLOAD;
    const bool pooled =
        pooling && !pHeap && !Reserved && !memory && standard_heap &&
        !(HeapFlags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER |
                       D3D12_HEAP_FLAG_ALLOW_WRITE_WATCH | D3D12_HEAP_FLAG_ALLOW_DISPLAY)) &&
        !(desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER) &&
        length <= MTLD3D12Device::kMaxPooledBufferSize;
    const uint64_t alloc_length = pooled ? PooledBufferBucketSize(length) : length;
    buffer = new Buffer(alloc_length, device_->GetMTLDevice());

    Flags<BufferAllocationFlag> flags;
    const PooledBufferKey pool_key{alloc_length, uint64_t(WMTResourceHazardTrackingModeUntracked)};
    Rc<BufferAllocation> reused = pooled ? device_->TakePooledBuffer(pool_key) : nullptr;
    // a pooled allocation stays in the device's global residency set while pooled
    const bool resident = bool(reused);
    if (reused) {
      if (!(HeapFlags & D3D12_HEAP_FLAG_CREATE_NOT_ZEROED))
        memset(reused->mappedMemory(0), 0, reused->info().length);
      buffer->rename(std::move(reused));
      // a capture names it by its new owner, or by none
      LabelForCapture(buffer->current()->buffer().handle, L"");
    } else if (Reserved)
      buffer->rename(buffer->allocate(flags, device_->GetSparsePageSize()));
    else if (memory)
      buffer->rename(buffer->allocate(flags, 0, std::move(memory)));
    else if (pHeap)
      buffer->rename(buffer->allocate(flags, pHeap->heap, Offset));
    else
      buffer->rename(buffer->allocate(flags));
    if (!buffer->current()->buffer())
      return FAIL(E_OUTOFMEMORY);
    if (pooled && buffer->current()->mappedMemory(0) && buffer->current()->info().length == alloc_length &&
        uint64_t(buffer->current()->info().options) == pool_key.options) {
      pool_eligible_ = true;
      pool_key_ = pool_key;
      pool_allocation_ = buffer->current();
    }
    // reserved, imported, shared, cross-adapter and write-watch buffers leave buffer_view_usage empty so they stay
    // conservative; placed buffers on eligible DEFAULT heaps bind to the heap's 64 KiB granules so aliased buffers
    // share atomic state while disjoint ones track independently
    const bool may_alias =
        Reserved ||
        (HeapFlags &
         (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER | D3D12_HEAP_FLAG_ALLOW_WRITE_WATCH));
    if (!may_alias) {
      if (!pHeap) {
        buffer_view_usage = {std::make_shared<BufferViewUsageTable>(1), 0, 1, 0, false};
      } else if (!pHeap->memory && pHeap->buffer_view_usage && pHeap->buffer_view_usage_size) {
        const uint64_t alloc_len = buffer->current()->info().length;
        if (alloc_len && Offset <= pHeap->buffer_view_usage_size &&
            alloc_len <= pHeap->buffer_view_usage_size - Offset) {
          const uint64_t first_g = Offset / BufferViewUsageTable::kGranuleSize;
          const uint64_t last_g = (Offset + alloc_len - 1) / BufferViewUsageTable::kGranuleSize;
          if (last_g < pHeap->buffer_view_usage->count) {
            buffer_view_usage = {
                pHeap->buffer_view_usage, uint32_t(first_g), uint32_t(last_g - first_g + 1), Offset, true
            };
            device_->RegisterHeapViewUsage(pHeap, Offset, buffer->current()->gpuAddress());
          }
        }
      }
    }
    device_->RegisterResidencyAndVA(buffer->current(), this, resident);
    if ((imported_ = pHeap && pHeap->memory))
      device_->ImportedBuffer(true);

    return S_OK;
  };

  // the address is another buffer's to have at once, as one placed where this was has it; the buffer itself stays for
  // the work in flight
  ~MTLD3D12Buffer() {
    if (imported_)
      device_->ImportedBuffer(false);
    if (!buffer || !buffer->current()->buffer())
      return;
    device_->UnregisterVA(buffer->current());
    const bool pool =
        pool_eligible_ && !exported_metal.load(std::memory_order_acquire) && buffer->current() == pool_allocation_;
    EndAfterWorkInFlight(device_, [device = device_, buffer = std::move(buffer), pool, key = pool_key_] {
      if (pool && device->PoolBuffer(key, Rc<BufferAllocation>(buffer->current())))
        return;
      if (!buffer->current()->flags().test(BufferAllocationFlag::AllocatedOnHeap))
        device->UnregisterResidency(buffer->current()->buffer());
    });
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12Resource) || riid == __uuidof(ID3D12Resource1) ||
        riid == __uuidof(ID3D12Resource2)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12Resource), riid)) {
      WARN("D3D12Buffer: Unknown interface query ", str::format(riid));
    }

    return MTLD3D12Pageable::QueryInterface(riid, ppvObject);
  }

  virtual HRESULT STDMETHODCALLTYPE
  Map(UINT Subresource, const D3D12_RANGE *pReadRange, void **ppData) {
    if (Subresource)
      return FAIL(E_INVALIDARG);
    if (!IsCpuVisibleHeap(&heap_props_))
      return FAIL(E_INVALIDARG);
    if (ppData)
      *ppData = buffer->current()->mappedMemory(0);
    return S_OK;
  };

  virtual void STDMETHODCALLTYPE Unmap(UINT Subresource, const D3D12_RANGE *pWrittenRange) {
    // no-op
  };

  virtual D3D12_RESOURCE_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_RESOURCE_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  };

  virtual D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE
  GetGPUVirtualAddress() {
    return buffer->current()->gpuAddress();
  };

  virtual HRESULT STDMETHODCALLTYPE
  WriteToSubresource(
      UINT DstSubresource, const D3D12_BOX *pDstBox, const void *pSrcData, UINT SrcRowPitch, UINT SrcSlicePitch
  ) {
    return FAIL(E_INVALIDARG);
  };

  virtual HRESULT STDMETHODCALLTYPE
  ReadFromSubresource(
      void *pDstData, UINT DstRowPitch, UINT DstSlicePitch, UINT SrcSubresource, const D3D12_BOX *pSrcBox
  ) {
    return FAIL(E_INVALIDARG);
  };

  virtual HRESULT STDMETHODCALLTYPE
  GetHeapProperties(D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS *pFlags) {
    if (reserved_)
      return FAIL(E_INVALIDARG);
    if (pHeapProps)
      *pHeapProps = heap_props_;
    if (pFlags)
      *pFlags = heap_flags_;
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_SHADER_RESOURCE_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
    }

    if (ViewDesc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
      return FAIL(E_INVALIDARG);

    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    BufferSlice Slice;

    if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN || ViewDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) {
      UINT Stride = (ViewDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 4 : ViewDesc.Buffer.StructureByteStride;
      Slice.firstElement = ViewDesc.Buffer.FirstElement;
      Slice.elementCount = ViewDesc.Buffer.NumElements;
      Slice.byteOffset = ViewDesc.Buffer.FirstElement * Stride;
      Slice.byteLength = ViewBytes(ViewDesc.Buffer.NumElements, Stride);
      if (buffer_view_usage) {
        const uint64_t alloc_len = buffer->current()->info().length;
        const bool off_overflow = Stride && ViewDesc.Buffer.FirstElement > UINT64_MAX / Stride;
        const uint64_t full_len = Stride && ViewDesc.Buffer.NumElements > UINT64_MAX / Stride
                                      ? alloc_len
                                      : uint64_t(ViewDesc.Buffer.NumElements) * Stride;
        buffer_view_usage.MarkSubrange(
            off_overflow ? alloc_len : Slice.byteOffset, off_overflow ? 0 : full_len, alloc_len, kEverHadSRV,
            std::memory_order_seq_cst
        );
      }
      return Heap->AddShaderResourceView(Index, buffer.ptr(), Slice);
    }

    MTL_DXGI_FORMAT_DESC Format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, Format)) ||
        (Format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR)) {
      ERR("D3D12Buffer::CreateShaderResourceView: not an ordinary or packed format: ", ViewDesc.Format);
      return E_FAIL;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ViewDesc.Format};
    if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER))
      return FAIL(E_INVALIDARG);
    BufferViewDescriptor view_descriptor{Format.BufferPixelFormat};
    Slice.firstElement = ViewDesc.Buffer.FirstElement * (Format.BytesPerTexel / MTLGetTexelSize(Format.BufferPixelFormat));
    Slice.elementCount = ViewDesc.Buffer.NumElements |
                         (Format.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32 ? SM50_TEXEL_BUFFER_METADATA_RGB32 : 0);
    Slice.byteOffset = ViewDesc.Buffer.FirstElement * Format.BytesPerTexel;
    Slice.byteLength = ViewBytes(ViewDesc.Buffer.NumElements, Format.BytesPerTexel);

    auto view = buffer->createView(view_descriptor);
    if (buffer_view_usage) {
      const uint64_t alloc_len = buffer->current()->info().length;
      const uint64_t stride = Format.BytesPerTexel;
      const bool off_overflow = stride && ViewDesc.Buffer.FirstElement > UINT64_MAX / stride;
      const uint64_t full_len = stride && ViewDesc.Buffer.NumElements > UINT64_MAX / stride
                                    ? alloc_len
                                    : uint64_t(ViewDesc.Buffer.NumElements) * stride;
      buffer_view_usage.MarkSubrange(
          off_overflow ? alloc_len : Slice.byteOffset, off_overflow ? 0 : full_len, alloc_len, kEverHadSRV,
          std::memory_order_seq_cst
      );
    }
    return Heap->AddShaderResourceView(Index, buffer.ptr(), view, Slice);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    HRESULT hr;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
    }

    if (ViewDesc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER)
      return FAIL(E_INVALIDARG);

    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    BufferSlice Slice;

    if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN || ViewDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) {
      UINT Stride = (ViewDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) ? 4 : ViewDesc.Buffer.StructureByteStride;
      Slice.firstElement = ViewDesc.Buffer.FirstElement;
      Slice.elementCount = ViewDesc.Buffer.NumElements;
      Slice.byteOffset = ViewDesc.Buffer.FirstElement * Stride;
      Slice.byteLength = ViewBytes(ViewDesc.Buffer.NumElements, Stride);
      if (!pCounter)
        return Heap->AddUnorderedAccessView(Index, buffer.ptr(), Slice, nullptr, 0);

      auto Counter = static_cast<MTLD3D12Buffer *>(pCounter);
      return Heap->AddUnorderedAccessView(
          Index, buffer.ptr(), Slice, Counter->buffer.ptr(), ViewDesc.Buffer.CounterOffsetInBytes
      );
    }

    MTL_DXGI_FORMAT_DESC Format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, Format)) ||
        (Format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR)) {
      ERR("D3D12Buffer::CreateUnorderedAccessView: not an ordinary or packed format: ", ViewDesc.Format);
      return E_FAIL;
    }
    // R32G32B32 has no typed unordered access (Format support for Direct3D Feature Level 11.0 hardware)
    if (Format.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32)
      return FAIL(E_INVALIDARG);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ViewDesc.Format};
    if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW))
      return FAIL(E_INVALIDARG);
    BufferViewDescriptor view_descriptor{Format.BufferPixelFormat, true};
    Slice.firstElement = ViewDesc.Buffer.FirstElement;
    Slice.elementCount = ViewDesc.Buffer.NumElements;
    Slice.byteOffset = ViewDesc.Buffer.FirstElement * Format.BytesPerTexel;
    Slice.byteLength = ViewBytes(ViewDesc.Buffer.NumElements, Format.BytesPerTexel);

    auto view = buffer->createView(view_descriptor);
    return Heap->AddUnorderedAccessView(Index, buffer.ptr(), view, Slice);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    // Metal renders to textures
    ERR("CreateRenderTargetView: a buffer cannot be a render target");
    return E_INVALIDARG;
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    // Direct3D 12 has no depth stencil view of a buffer
    return FAIL(E_INVALIDARG);
  };

  // a buffer's tiles are 64 KB runs of its bytes, all in its one subresource
  virtual void STDMETHODCALLTYPE GetResourceTiling(
      UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo, D3D12_TILE_SHAPE *StandardTileShape,
      UINT *SubresourceTilingCount, UINT FirstSubresourceTiling, D3D12_SUBRESOURCE_TILING *SubresourceTilings
  ) {
    if (!reserved_)
      return NoTiling(TotalTileCount, PackedMipInfo, StandardTileShape, SubresourceTilingCount);
    UINT tile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    UINT tiles = UINT((desc_.Width + tile - 1) / tile);
    if (TotalTileCount)
      *TotalTileCount = tiles;
    if (PackedMipInfo)
      *PackedMipInfo = {};
    if (StandardTileShape)
      *StandardTileShape = {tile, 1, 1};
    if (!SubresourceTilingCount)
      return;
    *SubresourceTilingCount = *SubresourceTilingCount && !FirstSubresourceTiling;
    if (*SubresourceTilingCount)
      SubresourceTilings[0] = {tiles, 1, 1, 0};
  };
};

HRESULT
CreateCommittedBuffer(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource
) {
  auto buffer = Com(new MTLD3D12Buffer(pDevice));
  HRESULT hr = buffer->Initialize(pHeapProps, HeapFlags, pDesc, OptimizedClearValue, nullptr, 0);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return buffer->QueryInterface(riid, ppResource);
}

HRESULT
CreateReservedBuffer(
    MTLD3D12Device *pDevice, const D3D12_RESOURCE_DESC *pDesc, REFIID riid, void **ppResource
) {
  auto buffer = Com(new MTLD3D12Buffer(pDevice));
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  HRESULT hr = buffer->Initialize(&heap, D3D12_HEAP_FLAG_NONE, pDesc, nullptr, nullptr, 0, true);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return buffer->QueryInterface(riid, ppResource);
}

HRESULT
CreatePlacedBuffer(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 Offset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
) {
  auto buffer = Com(new MTLD3D12Buffer(pDevice));
  D3D12_HEAP_DESC heap_desc = pHeap->GetDesc();

  if (heap_desc.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS)
    return FAIL(E_INVALIDARG);

  HRESULT hr = buffer->Initialize(&heap_desc.Properties, heap_desc.Flags, pDesc, OptimizedClearValue, pHeap, Offset);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return buffer->QueryInterface(riid, ppResource);
}

Rc<BufferAllocation>
MTLD3D12Device::TakePooledBuffer(PooledBufferKey key) {
  if (!buffer_pool_.Oldest())
    return nullptr;
  Rc<BufferAllocation> allocation;
  uint64_t freed_bytes = 0;
  {
    std::lock_guard<mullion::mutex> lock(buffer_pool_lock_);
    if (!buffer_pool_.Take(key, allocation, freed_bytes))
      return nullptr;
    PooledMemory(-int64_t(freed_bytes));
  }
  return allocation;
}

bool
MTLD3D12Device::PoolBuffer(PooledBufferKey key, Rc<BufferAllocation> &&allocation) {
  static const uint64_t limit = std::min<uint64_t>(
      CommittedBufferPool<Rc<BufferAllocation>>::kMaxTotalBytes, memory::Limit(GetMTLDevice()) / 16
  );
  if (!allocation || !allocation->buffer() || !allocation->mappedMemory(0) ||
      allocation->flags().test(BufferAllocationFlag::AllocatedOnHeap) || key.size > limit ||
      key.size > kMaxPooledBufferSize || memory::Short(GetMTLDevice()))
    return false;
  allocation->resetForPool();
  std::vector<Rc<BufferAllocation>> evicted;
  {
    std::lock_guard<mullion::mutex> lock(buffer_pool_lock_);
    const uint64_t now = std::max<uint64_t>(GetTickCount64(), 1);
    int64_t delta = 0;
    if (!buffer_pool_.Insert(key, std::move(allocation), now, limit, evicted, delta))
      return false;
    if (delta)
      PooledMemory(delta);
  }
  for (auto &old : evicted)
    UnregisterResidency(old->buffer());
  return true;
}

void
MTLD3D12Device::AgeBufferPool(uint64_t age) {
  std::vector<Rc<BufferAllocation>> evicted;
  {
    std::lock_guard<mullion::mutex> lock(buffer_pool_lock_);
    uint64_t evicted_bytes = 0;
    buffer_pool_.EvictAged(GetTickCount64(), age, evicted, evicted_bytes);
    if (evicted_bytes)
      PooledMemory(-int64_t(evicted_bytes));
  }
  for (auto &old : evicted)
    UnregisterResidency(old->buffer());
}

} // namespace mullion