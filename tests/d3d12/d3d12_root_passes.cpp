// contract: root arguments are state of the command list. they stay as set until the application sets them again or
// sets another root signature, whatever the list records between the dispatches that read them, and
// SetDescriptorHeaps changes the heaps alone (Using a Root Signature,
// https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-a-root-signature,
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-setdescriptorheaps,
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-clearunorderedaccessviewuint,
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-clearunorderedaccessviewfloat).
// each dispatch adds its root constant to a counter in a buffer a root UAV names, and a copy of the counter to a
// readback buffer after each dispatch ends the pass the dispatch ran in. the constant is 5 for two dispatches, the
// second after the heaps are set again, then 100 for a third, then 5 again after a dispatch through another root
// signature, whose constant is 3000 and which the first root signature's arguments must not reach: the counter reads
// 5, 10, 110, 3110 and 3115. a dispatch that read an earlier pass's arguments, or none, adds another number.
// two further runs execute Dispatch, ClearUnorderedAccessViewUint/Float on a small raw buffer UAV, an updated Dispatch,
// a UAV barrier, a second clear, and a third Dispatch with unchanged root arguments inside one open compute pass,
// verifying the cleared buffer and both outputs.
#include "d3d12_test.hpp"

static const char hlsl[] = R"hlsl(
cbuffer constants : register(b0) { uint amount; };
RWStructuredBuffer<uint> counter : register(u0);
[numthreads(1, 1, 1)] void cs() { counter[0] += amount; }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto cs = compiler.compile(hlsl, "cs", "cs");
  if (!expect(!cs.empty(), "the shader did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  // the second root signature has a parameter before the first's two, so its arguments lie elsewhere
  D3D12_ROOT_PARAMETER params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_UAV}
  };
  params[0].Constants = {1, 0, 4};
  params[1].Constants = {0, 0, 1};
  auto first = root_signature(device.Get(), {2, params + 1}), second = root_signature(device.Get(), {3, params});
  if (!expect(first && second, "the root signatures"))
    return verdict();
  ComPtr<ID3D12PipelineState> pso[2];
  D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{first.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso[0])));
  pso_desc.pRootSignature = second.Get();
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso[1])));

  const UINT expected[] = {5, 10, 110, 3110, 3115};
  const UINT steps = std::size(expected);
  auto counter = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, sizeof(UINT), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, steps * sizeof(UINT), D3D12_RESOURCE_STATE_COPY_DEST);
  auto zero = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(UINT), D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(counter && readback && zero, "the buffers"))
    return verdict();
  void *mapped;
  CHECK(zero->Map(0, nullptr, &mapped));
  memset(mapped, 0, sizeof(UINT));
  zero->Unmap(0, nullptr);
  ComPtr<ID3D12DescriptorHeap> views;
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(
      device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso[0].Get(), IID_PPV_ARGS(&list))
  );

  step("dispatch five times, with a copy between");
  ID3D12DescriptorHeap *heaps[] = {views.Get()};
  UINT at = 0;
  auto dispatch = [&] {
    list->Dispatch(1, 1, 1);
    transition(list.Get(), counter.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), at++ * sizeof(UINT), counter.Get(), 0, sizeof(UINT));
    transition(list.Get(), counter.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  };
  transition(list.Get(), counter.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
  list->CopyBufferRegion(counter.Get(), 0, zero.Get(), 0, sizeof(UINT));
  transition(list.Get(), counter.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(first.Get());
  list->SetComputeRoot32BitConstant(0, 5, 0);
  list->SetComputeRootUnorderedAccessView(1, counter->GetGPUVirtualAddress());
  dispatch();
  list->SetDescriptorHeaps(1, heaps);
  dispatch();
  list->SetComputeRoot32BitConstant(0, 100, 0);
  dispatch();
  list->SetPipelineState(pso[1].Get());
  list->SetComputeRootSignature(second.Get());
  list->SetComputeRoot32BitConstant(0, 7, 0);
  list->SetComputeRoot32BitConstant(1, 3000, 0);
  list->SetComputeRootUnorderedAccessView(2, counter->GetGPUVirtualAddress());
  dispatch();
  list->SetPipelineState(pso[0].Get());
  list->SetComputeRootSignature(first.Get());
  list->SetComputeRoot32BitConstant(0, 5, 0);
  list->SetComputeRootUnorderedAccessView(1, counter->GetGPUVirtualAddress());
  dispatch();
  CHECK(forget(readback.Get()));
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  const UINT *read;
  CHECK(readback->Map(0, nullptr, (void **)&read));
  for (UINT i = 0; i < steps; i++)
    expect(read[i] == expected[i], "after dispatch %u the counter is %u, want %u", i, read[i], expected[i]);
  readback->Unmap(0, nullptr);

  ComPtr<ID3D12DescriptorHeap> clear_cpu;
  D3D12_DESCRIPTOR_HEAP_DESC clear_cpu_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
  CHECK(device->CreateDescriptorHeap(&clear_cpu_desc, IID_PPV_ARGS(&clear_cpu)));

  auto out_a = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, sizeof(UINT), D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto cleared = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, sizeof(UINT), D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto out_c = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, sizeof(UINT), D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto init = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 3 * sizeof(UINT), D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(out_a && cleared && out_c && init, "the shared-pass buffers"))
    return verdict();
  const UINT initial[3] = {10u, 0xdeadbeefu, 20u};
  CHECK(init->Map(0, nullptr, &mapped));
  memcpy(mapped, initial, sizeof(initial));
  init->Unmap(0, nullptr);

  D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
  uav_desc.Buffer = {0, 1, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
  device->CreateUnorderedAccessView(cleared.Get(), nullptr, &uav_desc, clear_cpu->GetCPUDescriptorHandleForHeapStart());
  device->CopyDescriptorsSimple(
      1, views->GetCPUDescriptorHandleForHeapStart(), clear_cpu->GetCPUDescriptorHandleForHeapStart(),
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
  );
  const auto uav_gpu = views->GetGPUDescriptorHandleForHeapStart();
  const auto uav_cpu = clear_cpu->GetCPUDescriptorHandleForHeapStart();

  for (bool floating : {false, true}) {
    step("shared compute pass across ClearUnorderedAccessView%s", floating ? "Float" : "Uint");
    const UINT first_amount = floating ? 13u : 7u;
    const UINT second_amount = floating ? 55u : 42u;
    const UINT uint_clear1[4] = {0x12345678u, 0u, 0u, 0u};
    const UINT uint_clear2[4] = {0x23456789u, 0u, 0u, 0u};
    const float float_clear1[4] = {1.5f, 0.0f, 0.0f, 0.0f};
    const float float_clear2[4] = {-2.25f, 0.0f, 0.0f, 0.0f};
    UINT want_clear = uint_clear2[0];
    if (floating)
      memcpy(&want_clear, &float_clear2[0], sizeof(want_clear));

    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pso[0].Get()));
    list->CopyBufferRegion(out_a.Get(), 0, init.Get(), 0, sizeof(UINT));
    list->CopyBufferRegion(cleared.Get(), 0, init.Get(), sizeof(UINT), sizeof(UINT));
    list->CopyBufferRegion(out_c.Get(), 0, init.Get(), 2 * sizeof(UINT), sizeof(UINT));
    transition(list.Get(), out_a.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(list.Get(), cleared.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(list.Get(), out_c.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(first.Get());
    list->SetComputeRoot32BitConstant(0, first_amount, 0);
    list->SetComputeRootUnorderedAccessView(1, out_a->GetGPUVirtualAddress());
    list->Dispatch(1, 1, 1);
    if (floating)
      list->ClearUnorderedAccessViewFloat(uav_gpu, uav_cpu, cleared.Get(), float_clear1, 0, nullptr);
    else
      list->ClearUnorderedAccessViewUint(uav_gpu, uav_cpu, cleared.Get(), uint_clear1, 0, nullptr);
    list->SetComputeRoot32BitConstant(0, second_amount, 0);
    list->SetComputeRootUnorderedAccessView(1, out_c->GetGPUVirtualAddress());
    list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER uav_barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
    list->ResourceBarrier(1, &uav_barrier);
    if (floating)
      list->ClearUnorderedAccessViewFloat(uav_gpu, uav_cpu, cleared.Get(), float_clear2, 0, nullptr);
    else
      list->ClearUnorderedAccessViewUint(uav_gpu, uav_cpu, cleared.Get(), uint_clear2, 0, nullptr);
    list->Dispatch(1, 1, 1);
    transition(list.Get(), out_a.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list.Get(), cleared.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list.Get(), out_c.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, out_a.Get(), 0, sizeof(UINT));
    list->CopyBufferRegion(readback.Get(), sizeof(UINT), cleared.Get(), 0, sizeof(UINT));
    list->CopyBufferRegion(readback.Get(), 2 * sizeof(UINT), out_c.Get(), 0, sizeof(UINT));
    transition(list.Get(), out_a.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(list.Get(), cleared.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(list.Get(), out_c.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    CHECK(readback->Map(0, nullptr, (void **)&read));
    expect(
        read[0] == initial[0] + first_amount, "first dispatch wrote %u, want %u", read[0], initial[0] + first_amount
    );
    expect(read[1] == want_clear, "cleared buffer holds %08x, want %08x", read[1], want_clear);
    expect(
        read[2] == initial[2] + 2 * second_amount, "dispatches after clear wrote %u, want %u", read[2],
        initial[2] + 2 * second_amount
    );
    readback->Unmap(0, nullptr);
  }
  return verdict();
}
