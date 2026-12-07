// contract: sampling an SRV whose ResourceMinLODClamp is within the view's mips reads the clamped mip, and sampling an
// SRV whose ResourceMinLODClamp exceeds the view's last mip (counted in 256ths, rounded) returns 0 (D3D11.3 5.8.5),
// including when graphics and compute pipelines are created with static version 1.1 SRV tables before any over-clamped
// SRV exists and lazily recompiled once one is created, and when pipelines with version 1.0, version 1.1 volatile, or
// directly indexed SRV heaps record draws before the over-clamped SRV is written to the descriptor heap.
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#5.8.5
// https://learn.microsoft.com/en-us/windows/win32/direct3d12/root-signature-version-1-1
#include "d3d12_test.hpp"
#include <cmath>

static const char hlsl[] = R"hlsl(
#ifndef HEAP
Texture2D<float4> t : register(t0);
#endif
SamplerState s : register(s0);
RWStructuredBuffer<float4> o : register(u0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 p : SV_Position) : SV_Target {
#ifdef HEAP
  Texture2D<float4> t = ResourceDescriptorHeap[5];
#endif
  float2 uv = p.xy / 8.0;
  return float4(
      t.Sample(s, uv).r,
      t.SampleLevel(s, float2(0.5, 0.5), 0).r,
      t.SampleBias(s, uv, 0.0).r,
      t.SampleGrad(s, float2(0.5, 0.5), float2(0, 0), float2(0, 0)).r
  );
}
[numthreads(1, 1, 1)] void cs() {
#ifdef HEAP
  Texture2D<float4> t = ResourceDescriptorHeap[5];
#endif
  o[0] = t.SampleLevel(s, float2(0.5, 0.5), 0);
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  step("compile shaders");
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
       cs = compiler.compile(hlsl, "cs", "cs");
  auto heap_ps = compiler.dxc ? compiler.compile(hlsl, "ps", "ps_6_6", {"HEAP=1"}) : std::string();
  if (!expect(!vs.empty() && !ps.empty() && !cs.empty() && (!compiler.dxc || !heap_ps.empty()), "HLSL did not compile"))
    return verdict();

  constexpr UINT kSide = 8, kMips = 4, kSlots = 6;
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  D3D12_STATIC_SAMPLER_DESC sampler{D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                    D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP};
  sampler.MaxLOD = D3D12_FLOAT32_MAX;
  sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

  // version 1.1 static SRV table (!LateSRVs)
  D3D12_DESCRIPTOR_RANGE1 static_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE};
  D3D12_ROOT_PARAMETER1 static_params[2] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                            {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  static_params[0].DescriptorTable = {1, &static_range};
  auto rs_static = root_signature1(device.Get(), {2, static_params, 1, &sampler});

  // version 1.0 SRV table (LateSRVs)
  D3D12_DESCRIPTOR_RANGE v10_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0};
  D3D12_ROOT_PARAMETER v10_params[2] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                        {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  v10_params[0].DescriptorTable = {1, &v10_range};
  auto rs_v10 = root_signature(device.Get(), {2, v10_params, 1, &sampler});

  // version 1.1 volatile SRV table (LateSRVs)
  D3D12_DESCRIPTOR_RANGE1 volatile_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0,
                                         D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE};
  D3D12_ROOT_PARAMETER1 volatile_params[2] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                              {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  volatile_params[0].DescriptorTable = {1, &volatile_range};
  auto rs_volatile = root_signature1(device.Get(), {2, volatile_params, 1, &sampler});

  // directly indexed resource heap (LateSRVs, DXIL SM 6.6 only)
  D3D12_ROOT_PARAMETER1 heap_param{D3D12_ROOT_PARAMETER_TYPE_UAV};
  ComPtr<ID3D12RootSignature> rs_heap;
  if (compiler.dxc)
    rs_heap = root_signature1(device.Get(), {1, &heap_param, 1, &sampler,
                                             D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED});
  if (!expect(rs_static && rs_v10 && rs_volatile && (!compiler.dxc || rs_heap), "root signatures were not created"))
    return verdict();

  // create all PSOs before any over-clamped SRV exists on the device
  D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso_desc{};
  gpso_desc.VS = bytecode(vs);
  gpso_desc.PS = bytecode(ps);
  gpso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gpso_desc.SampleMask = ~0u;
  gpso_desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  gpso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gpso_desc.NumRenderTargets = 1;
  gpso_desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
  gpso_desc.SampleDesc = {1, 0};

  ComPtr<ID3D12PipelineState> pso_static_gfx, pso_static_cs, pso_v10_gfx, pso_v10_cs, pso_volatile_gfx, pso_heap_gfx;
  gpso_desc.pRootSignature = rs_static.Get();
  CHECK(device->CreateGraphicsPipelineState(&gpso_desc, IID_PPV_ARGS(&pso_static_gfx)));
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpso_desc{rs_static.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&cpso_desc, IID_PPV_ARGS(&pso_static_cs)));

  gpso_desc.pRootSignature = rs_v10.Get();
  CHECK(device->CreateGraphicsPipelineState(&gpso_desc, IID_PPV_ARGS(&pso_v10_gfx)));
  cpso_desc.pRootSignature = rs_v10.Get();
  CHECK(device->CreateComputePipelineState(&cpso_desc, IID_PPV_ARGS(&pso_v10_cs)));

  gpso_desc.pRootSignature = rs_volatile.Get();
  CHECK(device->CreateGraphicsPipelineState(&gpso_desc, IID_PPV_ARGS(&pso_volatile_gfx)));

  if (compiler.dxc) {
    gpso_desc.pRootSignature = rs_heap.Get();
    gpso_desc.PS = bytecode(heap_ps);
    CHECK(device->CreateGraphicsPipelineState(&gpso_desc, IID_PPV_ARGS(&pso_heap_gfx)));
  }

  D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC tex_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, kSide, kSide, 1, kMips,
                               DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}};
  D3D12_RESOURCE_DESC rt_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2, 2, 1, 1,
                              DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> texture, target;
  CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&texture)));
  CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT tex_fp[kMips], rt_fp;
  UINT tex_rows[kMips];
  UINT64 tex_bytes, rt_bytes;
  device->GetCopyableFootprints(&tex_desc, 0, kMips, 0, tex_fp, tex_rows, nullptr, &tex_bytes);
  device->GetCopyableFootprints(&rt_desc, 0, 1, 0, &rt_fp, nullptr, nullptr, &rt_bytes);

  const UINT64 uav_seed_offset = (tex_bytes + 15) / 16 * 16;
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, uav_seed_offset + 16, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto uav = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 4 * sizeof(float), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  // room for 3 late-SRV render target copies + 1 compute UAV copy
  const UINT64 late_stride = (rt_bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) /
                             D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, late_stride * 3 + 16, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && uav && readback, "buffers were not created"))
    return verdict();

  const float seed[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
  uint8_t *mapped;
  CHECK(upload->Map(0, nullptr, (void **)&mapped));
  for (UINT m = 0; m < kMips; m++)
    for (UINT y = 0; y < tex_rows[m]; y++)
      memset(mapped + tex_fp[m].Offset + y * tex_fp[m].Footprint.RowPitch, (m + 1) * 0x11,
             tex_fp[m].Footprint.Width * 4);
  memcpy(mapped + uav_seed_offset, seed, sizeof(seed));
  upload->Unmap(0, nullptr);

  ComPtr<ID3D12DescriptorHeap> srvs, rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC srv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&srv_heap_desc, IID_PPV_ARGS(&srvs)));
  CHECK(device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtvs)));
  const UINT srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto srv_cpu = [&](UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{srvs->GetCPUDescriptorHandleForHeapStart().ptr + i * srv_step};
  };
  auto srv_gpu = [&](UINT i) {
    return D3D12_GPU_DESCRIPTOR_HANDLE{srvs->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * srv_step};
  };
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);

  auto make_srv = [&](UINT slot, UINT first_mip, UINT mip_count, float clamp) {
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_SRV_DIMENSION_TEXTURE2D,
                                         D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    desc.Texture2D = {first_mip, mip_count, 0, clamp};
    device->CreateShaderResourceView(texture.Get(), &desc, srv_cpu(slot));
  };

  // phase 1 SRVs: all within valid mips (no over-clamped SRV exists yet)
  make_srv(0, 0, kMips, 0.0f);  // unclamped -> mip 0
  make_srv(1, 0, kMips, 2.0f);  // valid non-zero clamp -> mip 2
  make_srv(2, 1, 2, 2.0f);      // view covers resource mips 1..2, clamp at last mip -> mip 2
  make_srv(5, 0, kMips, 0.0f);  // initial valid SRV in the late-written slot

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator, late_allocator;
  ComPtr<ID3D12GraphicsCommandList> list, late_list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&late_allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, late_allocator.Get(), nullptr,
                                  IID_PPV_ARGS(&late_list)));

  step("upload texture mips");
  for (UINT m = 0; m < kMips; m++) {
    D3D12_TEXTURE_COPY_LOCATION dst{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = m}},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = tex_fp[m]}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  const float tolerance = 0.5f / 255.0f;
  auto draw_and_dispatch = [&](ID3D12GraphicsCommandList *cmd, ID3D12RootSignature *rs_gfx,
                               ID3D12PipelineState *gfx_pso, ID3D12RootSignature *rs_cs, ID3D12PipelineState *cs_pso,
                               UINT slot, bool direct_heap, UINT64 rt_offset, UINT64 uav_offset) {
    ID3D12DescriptorHeap *heaps[] = {srvs.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetPipelineState(gfx_pso);
    cmd->SetGraphicsRootSignature(rs_gfx);
    if (!direct_heap)
      cmd->SetGraphicsRootDescriptorTable(0, srv_gpu(slot));
    D3D12_VIEWPORT viewport{0, 0, 2, 2, 0, 1};
    D3D12_RECT scissor{0, 0, 2, 2};
    cmd->RSSetViewports(1, &viewport);
    cmd->RSSetScissorRects(1, &scissor);
    cmd->ClearRenderTargetView(rtv, seed, 0, nullptr);
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->DrawInstanced(3, 1, 0, 0);
    transition(cmd, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto fp = rt_fp;
    fp.Offset = rt_offset;
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = fp}};
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(cmd, target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);

    if (cs_pso) {
      transition(cmd, uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
      cmd->CopyBufferRegion(uav.Get(), 0, upload.Get(), uav_seed_offset, 16);
      transition(cmd, uav.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      cmd->SetPipelineState(cs_pso);
      cmd->SetComputeRootSignature(rs_cs);
      cmd->SetComputeRootDescriptorTable(0, srv_gpu(slot));
      cmd->SetComputeRootUnorderedAccessView(1, uav->GetGPUVirtualAddress());
      cmd->Dispatch(1, 1, 1);
      transition(cmd, uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      cmd->CopyBufferRegion(readback.Get(), uav_offset, uav.Get(), 0, 16);
      transition(cmd, uav.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
  };

  auto check_static = [&](const char *label, UINT slot, int expected_mip) {
    step("%s", label);
    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    draw_and_dispatch(list.Get(), rs_static.Get(), pso_static_gfx.Get(), rs_static.Get(), pso_static_cs.Get(), slot,
                      false, 0, late_stride);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    const char *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    float want = expected_mip < 0 ? 0.0f : (expected_mip + 1) * 0x11 / 255.0f;
    const char *ops[4] = {"Sample", "SampleLevel", "SampleBias", "SampleGrad"};
    for (UINT y = 0; y < 2; y++)
      for (UINT x = 0; x < 2; x++) {
        const float *px = (const float *)(got + y * rt_fp.Footprint.RowPitch + x * 4 * sizeof(float));
        for (UINT c = 0; c < 4; c++)
          expect(std::fabs(px[c] - want) <= tolerance, "PS %s at %u,%u gave %g, want %g", ops[c], x, y, px[c], want);
      }
    const float *cs_val = (const float *)(got + late_stride);
    for (UINT c = 0; c < 4; c++)
      expect(std::fabs(cs_val[c] - want) <= tolerance, "CS SampleLevel[%u] gave %g, want %g", c, cs_val[c], want);
    readback->Unmap(0, nullptr);
    return 0;
  };

  // phase 1: sample normal and validly clamped SRVs while NO_EMPTY_SRV_CLAMP is still left out
  if (check_static("phase 1: normal SRV (clamp 0)", 0, 0))
    return 1;
  if (check_static("phase 1: valid non-zero clamp (clamp 2 on 4 mips)", 1, 2))
    return 1;
  if (check_static("phase 1: clamp at view's last mip (mips 1..2, clamp 2)", 2, 2))
    return 1;

  // record late-SRV command list BEFORE any over-clamped SRV exists on the device
  step("record late-SRV draws before creating over-clamped SRV");
  draw_and_dispatch(late_list.Get(), rs_v10.Get(), pso_v10_gfx.Get(), rs_v10.Get(), pso_v10_cs.Get(), 5, false, 0,
                    late_stride * 3);
  draw_and_dispatch(late_list.Get(), rs_volatile.Get(), pso_volatile_gfx.Get(), nullptr, nullptr, 5, false, late_stride,
                    0);
  if (compiler.dxc)
    draw_and_dispatch(late_list.Get(), rs_heap.Get(), pso_heap_gfx.Get(), nullptr, nullptr, 5, true, late_stride * 2,
                      0);
  CHECK(late_list->Close());

  // phase 2: create over-clamped SRVs (past last mip in 256ths) -> triggers NO_EMPTY_SRV_CLAMP
  make_srv(3, 0, kMips, 3.0f + 1.0f / 256.0f);  // past last mip 3
  make_srv(4, 1, 2, 3.0f);                      // view covers mips 1..2, clamp past last mip 2
  make_srv(5, 0, kMips, 3.0f + 1.0f / 256.0f);  // overwrite slot read by pre-recorded late_list

  step("phase 2: execute pre-recorded late-SRV list after writing over-clamped SRV");
  CHECK(forget(readback.Get()));
  CHECK(execute(device.Get(), queue.Get(), late_list.Get()));
  {
    const char *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    const char *late_names[3] = {"v1.0 table", "v1.1 volatile table", "directly indexed heap"};
    const UINT late_count = compiler.dxc ? 3 : 2;
    const char *ops[4] = {"Sample", "SampleLevel", "SampleBias", "SampleGrad"};
    for (UINT i = 0; i < late_count; i++)
      for (UINT y = 0; y < 2; y++)
        for (UINT x = 0; x < 2; x++) {
          const float *px =
              (const float *)(got + i * late_stride + y * rt_fp.Footprint.RowPitch + x * 4 * sizeof(float));
          for (UINT c = 0; c < 4; c++)
            expect(std::fabs(px[c]) <= tolerance, "%s PS %s at %u,%u gave %g, want 0", late_names[i], ops[c], x, y,
                   px[c]);
        }
    const float *cs_val = (const float *)(got + late_stride * 3);
    for (UINT c = 0; c < 4; c++)
      expect(std::fabs(cs_val[c]) <= tolerance, "v1.0 table CS SampleLevel[%u] gave %g, want 0", c, cs_val[c]);
    readback->Unmap(0, nullptr);
  }

  // phase 2: reuse the pre-existing static-SRV PSOs -> lazy recompile must return 0 for over-clamped SRVs
  if (check_static("phase 2: over-clamped SRV (clamp 3 + 1/256 on 4 mips)", 3, -1))
    return 1;
  if (check_static("phase 2: over-clamped sub-view SRV (mips 1..2, clamp 3)", 4, -1))
    return 1;
  if (check_static("phase 2: valid clamped SRV after recompile (clamp 2 on 4 mips)", 1, 2))
    return 1;

  return verdict();
}
