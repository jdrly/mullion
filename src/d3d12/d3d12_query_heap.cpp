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

#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include <new>

namespace mullion {

class MTLD3D12QueryHeapImpl : public MTLD3D12Pageable<MTLD3D12QueryHeap> {
public:
  MTLD3D12QueryHeapImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12QueryHeap>(pDevice) {}

  ~MTLD3D12QueryHeapImpl() {
    // stream output adds to the results by their address: they stay for the work in flight (~MTLD3D12Buffer)
    if (results && desc.Type == D3D12_QUERY_HEAP_TYPE_SO_STATISTICS)
      EndAfterWorkInFlight(this->device_, [device = this->device_, buffer = std::move(results)] {
        device->UnregisterResidency(buffer);
      });
  }

  HRESULT
  Initialize(const D3D12_QUERY_HEAP_DESC *pDesc) {
    desc = *pDesc;
    WMTResourceOptions options = WMTResourceStorageModePrivate;
    switch (pDesc->Type) {
    case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
      break;
    // stream output's last pass adds to these by address (dxbc_converter_gs.cpp)
    case D3D12_QUERY_HEAP_TYPE_SO_STATISTICS:
      result_size = sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
      break;
    case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
    case D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP:
      if (device_->LimitAllocations() && !allocation::TimestampsFit(desc.Count, timestamps.max_size()))
        return device_->RefuseAllocation();
      try {
        timestamps.resize(desc.Count);
      } catch (const std::bad_alloc &) {
        return FAIL(E_OUTOFMEMORY);
      }
      return S_OK;
    // command lists sum ended pipeline statistics into the heap (sum_pipeline_statistics). a query never ended reads
    // zeros: Metal makes a new buffer "with zero values" (newBufferWithLength), and writing them again here would make
    // every page of it resident before the GPU uses any
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1: {
      result_size = pDesc->Type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
                                                                             : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
      options = WMTResourceStorageModeShared;
      break;
    }
    default:
      ERR("CreateQueryHeap: query heap type ", pDesc->Type, " is not implemented");
      return E_NOTIMPL;
    }

    WMTBufferInfo info{allocation::Product(desc.Count, result_size), options};
    allocation::Reservation reservation;
    auto bytes = allocation::Aligned(info.length, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
    if (!device_->Reserve(reservation, bytes))
      return device_->RefuseAllocation();
    results = device_->GetMTLDevice().newBuffer(info);
    if (!results)
      return FAIL(E_OUTOFMEMORY);
    if (desc.Type != D3D12_QUERY_HEAP_TYPE_SO_STATISTICS)
      return S_OK;
    results_address = info.gpu_address;
    return device_->RegisterResidency(results);
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12QueryHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12QueryHeap), riid)) {
      WARN("D3D12QueryHeap: Unknown interface query ", str::format(riid));
    }

    return MTLD3D12Pageable::QueryInterface(riid, ppvObject);
  }
};

HRESULT
CreateQueryHeap(MTLD3D12Device *pDevice, const D3D12_QUERY_HEAP_DESC *pDesc, REFIID riid, void **ppQueryHeap) {
  InitReturnPtr(ppQueryHeap);
  auto heap = Com(new MTLD3D12QueryHeapImpl(pDevice));
  HRESULT hr = heap->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  if (!ppQueryHeap)
    return S_FALSE;
  return heap->QueryInterface(riid, ppQueryHeap);
}

} // namespace mullion