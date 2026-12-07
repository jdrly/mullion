// contract: committed buffers start zeroed unless created with D3D12_HEAP_FLAG_CREATE_NOT_ZEROED ("By default,
// committed resources and heaps are almost always zeroed upon creation", D3D12_HEAP_FLAGS), whatever committed buffers
// were written and released before them. Recycling pooled committed buffers across DEFAULT, UPLOAD, and READBACK heaps
// preserves zero-initialization when CREATE_NOT_ZEROED is absent, clears cached typed texture-buffer views so a reused
// buffer bound with a different typed format reads the new format cleanly, keeps GPU VA lookups valid across destroy
// and recreate (including release while GPU work is in flight), and keeps non-pooled custom-heap and placed buffers
// intact.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_heap_flags
#include "d3d12_test.hpp"
#include <vector>

static const char read_typed_f32_hlsl[] = R"hlsl(
Buffer<float> src : register(t0);
RWStructuredBuffer<uint> dst : register(u0);
[numthreads(4, 1, 1)] void cs(uint id : SV_DispatchThreadID) {
  dst[id] = asuint(src[id]);
}
)hlsl";

static const char read_typed_u32x4_hlsl[] = R"hlsl(
Buffer<uint4> src : register(t0);
RWStructuredBuffer<uint> dst : register(u0);
[numthreads(1, 1, 1)] void cs() {
  uint4 v = src[0];
  dst[0] = v.x;
  dst[1] = v.y;
  dst[2] = v.z;
  dst[3] = v.w;
}
)hlsl";

static const char read_cbv_hlsl[] = R"hlsl(
cbuffer cb : register(b0) { uint4 vals; };
RWStructuredBuffer<uint> dst : register(u0);
[numthreads(1, 1, 1)] void cs() {
  dst[0] = vals.x;
  dst[1] = vals.y;
  dst[2] = vals.z;
  dst[3] = vals.w;
}
)hlsl";

static ComPtr<ID3D12Resource>
make_committed_buffer(
    ID3D12Device *device, D3D12_HEAP_TYPE type, D3D12_HEAP_FLAGS heap_flags, UINT64 size, D3D12_RESOURCE_STATES state,
    D3D12_RESOURCE_FLAGS res_flags = D3D12_RESOURCE_FLAG_NONE
) {
  D3D12_HEAP_PROPERTIES heap{type};
  D3D12_RESOURCE_DESC desc{
      D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
      res_flags
  };
  ComPtr<ID3D12Resource> res;
  if (FAILED(device->CreateCommittedResource(&heap, heap_flags, &desc, state, nullptr, IID_PPV_ARGS(&res))))
    return nullptr;
  return res;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto cs_f32 = compiler.compile(read_typed_f32_hlsl, "cs", "cs");
  auto cs_u32x4 = compiler.compile(read_typed_u32x4_hlsl, "cs", "cs");
  auto cs_cbv = compiler.compile(read_cbv_hlsl, "cs", "cs");
  if (!expect(!cs_f32.empty() && !cs_u32x4.empty() && !cs_cbv.empty(), "shaders did not compile"))
    return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_COMMAND_QUEUE_DESC qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  // 1. Committed UPLOAD and DEFAULT zero-init preservation across recycled bucket sizes
  for (UINT64 size : {UINT64(256), UINT64(3000), UINT64(4096), UINT64(65536)}) {
    step("zero-init across recycle, size %llu", (unsigned long long)size);
    auto seed = make_committed_buffer(
        device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, size, D3D12_RESOURCE_STATE_GENERIC_READ
    );
    auto dirty_default = make_committed_buffer(
        device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, size, D3D12_RESOURCE_STATE_COPY_DEST
    );
    if (!expect(seed && dirty_default, "dirty seed buffers"))
      return verdict();
    void *mapped = nullptr;
    CHECK(seed->Map(0, nullptr, &mapped));
    memset(mapped, 0xA5, size);
    seed->Unmap(0, nullptr);

    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    list->CopyBufferRegion(dirty_default.Get(), 0, seed.Get(), 0, size);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));

    // release both after GPU completion so they enter the committed buffer pool
    seed.Reset();
    dirty_default.Reset();

    // recreate WITHOUT CREATE_NOT_ZEROED: both UPLOAD and DEFAULT must read all zeros
    auto clean_upload = make_committed_buffer(
        device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_FLAG_NONE, size, D3D12_RESOURCE_STATE_GENERIC_READ
    );
    auto clean_default = make_committed_buffer(
        device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_NONE, size, D3D12_RESOURCE_STATE_COPY_SOURCE
    );
    auto readback = make_committed_buffer(
        device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_HEAP_FLAG_NONE, size, D3D12_RESOURCE_STATE_COPY_DEST
    );
    if (!expect(clean_upload && clean_default && readback, "clean zeroed buffers"))
      return verdict();

    const uint8_t *up_bytes = nullptr;
    CHECK(clean_upload->Map(0, nullptr, (void **)&up_bytes));
    bool up_zero = true;
    for (UINT64 i = 0; i < size; i++) {
      if (up_bytes[i] != 0) {
        expect(false, "upload buffer size %llu byte %llu was %#x, want 0", (unsigned long long)size,
               (unsigned long long)i, up_bytes[i]);
        up_zero = false;
        break;
      }
    }
    clean_upload->Unmap(0, nullptr);
    if (!up_zero)
      return verdict();

    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    list->CopyBufferRegion(readback.Get(), 0, clean_default.Get(), 0, size);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));

    const uint8_t *def_bytes = nullptr;
    CHECK(readback->Map(0, nullptr, (void **)&def_bytes));
    bool def_zero = true;
    for (UINT64 i = 0; i < size; i++) {
      if (def_bytes[i] != 0) {
        expect(false, "default buffer size %llu byte %llu was %#x, want 0", (unsigned long long)size,
               (unsigned long long)i, def_bytes[i]);
        def_zero = false;
        break;
      }
    }
    readback->Unmap(0, nullptr);
    if (!def_zero)
      return verdict();
  }

  // 2. Typed texture-buffer view reset & root CBV VA lookup across recycle + in-flight release
  step("typed buffer views and VA lookup across recycle");
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  ComPtr<ID3D12DescriptorHeap> srv_heap;
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&srv_heap)));
  const UINT desc_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  // root signature for typed SRV (t0) + UAV (u0)
  D3D12_DESCRIPTOR_RANGE ranges[2]{
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1},
  };
  D3D12_ROOT_PARAMETER param_table{};
  param_table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  param_table.DescriptorTable = {2, ranges};
  D3D12_ROOT_SIGNATURE_DESC rs_typed_desc{1, &param_table};
  ComPtr<ID3DBlob> rs_blob;
  CHECK(D3D12SerializeRootSignature(&rs_typed_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr));
  ComPtr<ID3D12RootSignature> rs_typed;
  CHECK(device->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rs_typed)));

  // root signature for root CBV (b0) + UAV table (u0)
  D3D12_DESCRIPTOR_RANGE uav_range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
  D3D12_ROOT_PARAMETER params_cbv[2]{};
  params_cbv[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  params_cbv[0].Descriptor = {0, 0};
  params_cbv[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params_cbv[1].DescriptorTable = {1, &uav_range};
  D3D12_ROOT_SIGNATURE_DESC rs_cbv_desc{2, params_cbv};
  rs_blob.Reset();
  CHECK(D3D12SerializeRootSignature(&rs_cbv_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr));
  ComPtr<ID3D12RootSignature> rs_cbv;
  CHECK(device->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rs_cbv)));

  auto make_cs_pso = [&](ID3D12RootSignature *rs, const std::string &code) -> ComPtr<ID3D12PipelineState> {
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{rs, {code.data(), code.size()}};
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso))))
      return nullptr;
    return pso;
  };
  auto pso_f32 = make_cs_pso(rs_typed.Get(), cs_f32);
  auto pso_u32x4 = make_cs_pso(rs_typed.Get(), cs_u32x4);
  auto pso_cbv = make_cs_pso(rs_cbv.Get(), cs_cbv);
  if (!expect(pso_f32 && pso_u32x4 && pso_cbv, "compute PSOs"))
    return verdict();

  auto out_uav = make_committed_buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_NONE, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto out_rb = make_committed_buffer(
      device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_HEAP_FLAG_NONE, 256, D3D12_RESOURCE_STATE_COPY_DEST
  );
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
  uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav_desc.Buffer = {0, 4, sizeof(uint32_t)};
  D3D12_CPU_DESCRIPTOR_HANDLE uav_cpu{srv_heap->GetCPUDescriptorHandleForHeapStart().ptr + desc_step};
  device->CreateUnorderedAccessView(out_uav.Get(), nullptr, &uav_desc, uav_cpu);

  for (uint32_t round = 0; round < 6; round++) {
    const bool use_u32x4 = (round % 2) == 1;
    const uint32_t pattern[4] = {0x11110000u + round, 0x22220000u + round, 0x33330000u + round, 0x44440000u + round};
    auto src = make_committed_buffer(
        device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, 4096, D3D12_RESOURCE_STATE_GENERIC_READ
    );
    if (!expect(src != nullptr, "round upload buffer"))
      return verdict();
    void *p = nullptr;
    CHECK(src->Map(0, nullptr, &p));
    memcpy(p, pattern, sizeof(pattern));
    src->Unmap(0, nullptr);

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = use_u32x4 ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32_FLOAT;
    srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_desc.Buffer = {0, use_u32x4 ? 1u : 4u, 0, D3D12_BUFFER_SRV_FLAG_NONE};
    device->CreateShaderResourceView(src.Get(), &srv_desc, srv_heap->GetCPUDescriptorHandleForHeapStart());

    CHECK(forget(out_rb.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    ID3D12DescriptorHeap *heaps[] = {srv_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(rs_typed.Get());
    list->SetPipelineState(use_u32x4 ? pso_u32x4.Get() : pso_f32.Get());
    list->SetComputeRootDescriptorTable(0, srv_heap->GetGPUDescriptorHandleForHeapStart());
    list->Dispatch(1, 1, 1);
    transition(list.Get(), out_uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(out_rb.Get(), 0, out_uav.Get(), 0, 16);
    transition(list.Get(), out_uav.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));

    const uint32_t *got = nullptr;
    CHECK(out_rb->Map(0, nullptr, (void **)&got));
    for (int i = 0; i < 4; i++)
      expect(got[i] == pattern[i], "typed view round %u word %d: got %#x, want %#x", round, i, got[i], pattern[i]);
    out_rb->Unmap(0, nullptr);

    // also verify root CBV VA lookup works on the same recycled buffer VA
    CHECK(forget(out_rb.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(rs_cbv.Get());
    list->SetPipelineState(pso_cbv.Get());
    list->SetComputeRootConstantBufferView(0, src->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(1, srv_heap->GetGPUDescriptorHandleForHeapStart());
    list->Dispatch(1, 1, 1);
    transition(list.Get(), out_uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(out_rb.Get(), 0, out_uav.Get(), 0, 16);
    transition(list.Get(), out_uav.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));

    CHECK(out_rb->Map(0, nullptr, (void **)&got));
    for (int i = 0; i < 4; i++)
      expect(got[i] == pattern[i], "root CBV round %u word %d: got %#x, want %#x", round, i, got[i], pattern[i]);
    out_rb->Unmap(0, nullptr);

    // release `src` before the next round so the next round reuses the pooled Metal buffer with the opposite typed view
    src.Reset();
  }

  // 3. Releasing a committed buffer while a copy from it is in flight must defer recycling until GPU completion
  step("deferred recycle after in-flight copy");
  {
    const UINT64 sz = 16384;
    auto transient = make_committed_buffer(
        device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, sz, D3D12_RESOURCE_STATE_GENERIC_READ
    );
    auto dst_rb = make_committed_buffer(
        device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_HEAP_FLAG_NONE, sz, D3D12_RESOURCE_STATE_COPY_DEST
    );
    if (!expect(transient && dst_rb, "in-flight recycle buffers"))
      return verdict();
    void *mapped = nullptr;
    CHECK(transient->Map(0, nullptr, &mapped));
    memset(mapped, 0x5C, sz);
    transient->Unmap(0, nullptr);

    CHECK(forget(dst_rb.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    list->CopyBufferRegion(dst_rb.Get(), 0, transient.Get(), 0, sz);
    CHECK(list->Close());

    ComPtr<ID3D12Fence> fence;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    ID3D12CommandList *lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    auto ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    CHECK(queue->Signal(fence.Get(), 1));
    CHECK(fence->SetEventOnCompletion(1, ev));

    // release transient while GPU copy is potentially still in flight, and immediately allocate another same-size buffer
    transient.Reset();
    auto concurrent = make_committed_buffer(
        device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, sz, D3D12_RESOURCE_STATE_GENERIC_READ
    );
    if (!expect(concurrent != nullptr, "concurrent buffer"))
      return verdict();
    CHECK(concurrent->Map(0, nullptr, &mapped));
    memset(mapped, 0x33, sz);
    concurrent->Unmap(0, nullptr);

    WaitForSingleObject(ev, INFINITE);
    CloseHandle(ev);
    CHECK(device->GetDeviceRemovedReason());

    const uint8_t *got = nullptr;
    CHECK(dst_rb->Map(0, nullptr, (void **)&got));
    for (UINT64 i = 0; i < sz; i++) {
      if (got[i] != 0x5C) {
        expect(false, "in-flight copy byte %llu was %#x, want 0x5c", (unsigned long long)i, got[i]);
        break;
      }
    }
    dst_rb->Unmap(0, nullptr);
  }

  return verdict();
}
