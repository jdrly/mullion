// contract: descriptors written to a shader-visible heap after command list or bundle recording and Close(), before
// ExecuteCommandLists(), are valid for Version 1.0 root signatures and Version 1.1 DESCRIPTORS_VOLATILE ranges
// (D3D12 Root Signatures 1.1), and pipelines created before any custom-border sampler (D3D11.3 7.18.9.1), biased
// anisotropic sampler (D3D11.3 7.18.11), or over-clamped SRV (D3D11.3 5.8.5) exists must still produce exact results
// when those descriptors are created after recording and before ExecuteCommandLists(), including across ExecuteBundle,
// ExecuteIndirect (graphics and compute), and re-execution of the same closed command list.
// https://learn.microsoft.com/en-us/windows/win32/direct3d12/root-signature-version-1-1
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#5.8.5
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#7.18.11
#include "d3d12_test.hpp"
#include <algorithm>
#include <cmath>

static const char hlsl[] = R"hlsl(
Texture2D<float> tex_border : register(t0);
Texture2D<float> tex_aniso : register(t1);
Texture2D<float> tex_clamped : register(t2);
SamplerState s_border : register(s0);
SamplerState s_aniso : register(s1);
SamplerState s_clamp : register(s2);
RWStructuredBuffer<float4> out_buf : register(u0);

float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 ps(float4 p : SV_Position) : SV_Target {
  uint width, height, mips;
  tex_aniso.GetDimensions(0, width, height, mips);
  float2 uv = p.xy * float2(16.0, 1.0) / float2(width, height);
  return float4(
      tex_border.SampleLevel(s_border, float2(-1.0, 0.5), 0),
      tex_aniso.Sample(s_aniso, uv),
      tex_clamped.SampleLevel(s_clamp, float2(0.5, 0.5), 0),
      1.0
  );
}

[numthreads(1, 1, 1)] void cs() {
  out_buf[0] = float4(
      tex_border.SampleLevel(s_border, float2(-1.0, 0.5), 0),
      tex_clamped.SampleLevel(s_clamp, float2(0.5, 0.5), 0),
      0.0,
      1.0
  );
}
)hlsl";

static UINT64
align_up(UINT64 value, UINT64 alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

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
  if (!expect(!vs.empty() && !ps.empty() && !cs.empty(), "HLSL did not compile"))
    return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  // Version 1.0 root signature (all descriptor table ranges are implicitly DESCRIPTORS_VOLATILE)
  D3D12_DESCRIPTOR_RANGE v10_ranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 3, 0},
  };
  D3D12_ROOT_PARAMETER v10_params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
  };
  v10_params[0].DescriptorTable = {1, &v10_ranges[0]};
  v10_params[1].DescriptorTable = {1, &v10_ranges[1]};
  auto rs_v10 = root_signature(device.Get(), {3, v10_params});

  // Version 1.1 root signature with explicit DESCRIPTORS_VOLATILE on both SRV and sampler ranges
  D3D12_DESCRIPTOR_RANGE1 vol_ranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE},
      {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 3, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE},
  };
  D3D12_ROOT_PARAMETER1 vol_params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
  };
  vol_params[0].DescriptorTable = {1, &vol_ranges[0]};
  vol_params[1].DescriptorTable = {1, &vol_ranges[1]};
  auto rs_volatile = root_signature1(device.Get(), {3, vol_params});
  if (!expect(rs_v10 && rs_volatile, "root signatures were not created"))
    return verdict();

  // create all PSOs while the device has zero sampler/SRV emulations active (all lean)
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

  ComPtr<ID3D12PipelineState> pso_v10_gfx, pso_v10_cs, pso_vol_gfx, pso_vol_cs;
  gpso_desc.pRootSignature = rs_v10.Get();
  CHECK(device->CreateGraphicsPipelineState(&gpso_desc, IID_PPV_ARGS(&pso_v10_gfx)));
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpso_desc{rs_v10.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&cpso_desc, IID_PPV_ARGS(&pso_v10_cs)));

  gpso_desc.pRootSignature = rs_volatile.Get();
  CHECK(device->CreateGraphicsPipelineState(&gpso_desc, IID_PPV_ARGS(&pso_vol_gfx)));
  cpso_desc.pRootSignature = rs_volatile.Get();
  CHECK(device->CreateComputePipelineState(&cpso_desc, IID_PPV_ARGS(&pso_vol_cs)));

  // command signatures for graphics and compute ExecuteIndirect
  D3D12_INDIRECT_ARGUMENT_DESC draw_arg{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  D3D12_COMMAND_SIGNATURE_DESC draw_sig_desc{sizeof(D3D12_DRAW_ARGUMENTS), 1, &draw_arg};
  ComPtr<ID3D12CommandSignature> draw_sig;
  CHECK(device->CreateCommandSignature(&draw_sig_desc, nullptr, IID_PPV_ARGS(&draw_sig)));

  D3D12_INDIRECT_ARGUMENT_DESC dispatch_arg{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
  D3D12_COMMAND_SIGNATURE_DESC dispatch_sig_desc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &dispatch_arg};
  ComPtr<ID3D12CommandSignature> dispatch_sig;
  CHECK(device->CreateCommandSignature(&dispatch_sig_desc, nullptr, IID_PPV_ARGS(&dispatch_sig)));

  constexpr UINT kTexSide = 8, kTexMips = 4;
  constexpr UINT kAnisoW = 256, kAnisoH = 128, kAnisoMips = 9;
  D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC tex_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, kTexSide, kTexSide, 1, kTexMips,
                               DXGI_FORMAT_R32_FLOAT, {1, 0}};
  D3D12_RESOURCE_DESC aniso_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, kAnisoW, kAnisoH, 1, kAnisoMips,
                                 DXGI_FORMAT_R32_FLOAT, {1, 0}};
  D3D12_RESOURCE_DESC rt_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2, 2, 1, 1,
                              DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> tex, aniso_tex, target;
  CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&tex)));
  CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &aniso_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&aniso_tex)));
  CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT tex_fp[kTexMips], aniso_fp[kAnisoMips], rt_fp;
  UINT tex_rows[kTexMips], aniso_rows[kAnisoMips];
  UINT64 tex_bytes, aniso_bytes, rt_bytes;
  device->GetCopyableFootprints(&tex_desc, 0, kTexMips, 0, tex_fp, tex_rows, nullptr, &tex_bytes);
  const UINT64 aniso_offset = align_up(tex_bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
  device->GetCopyableFootprints(&aniso_desc, 0, kAnisoMips, aniso_offset, aniso_fp, aniso_rows, nullptr, &aniso_bytes);
  device->GetCopyableFootprints(&rt_desc, 0, 1, 0, &rt_fp, nullptr, nullptr, &rt_bytes);

  const UINT64 seed_offset = align_up(aniso_offset + aniso_bytes, 16);
  const UINT64 draw_args_offset = seed_offset + 16;
  const UINT64 dispatch_args_offset = draw_args_offset + sizeof(D3D12_DRAW_ARGUMENTS);
  const UINT64 count_offset = align_up(dispatch_args_offset + sizeof(D3D12_DISPATCH_ARGUMENTS), 16);
  const UINT64 upload_size = count_offset + 16;

  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, upload_size, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto uav = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 4 * sizeof(float), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  const UINT64 uav_readback_offset = align_up(rt_bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
  auto readback =
      buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, uav_readback_offset + 16, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && uav && readback, "buffers were not created"))
    return verdict();

  const float seed[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
  const D3D12_DRAW_ARGUMENTS draw_args{3, 1, 0, 0};
  const D3D12_DISPATCH_ARGUMENTS dispatch_args{1, 1, 1};
  const UINT indirect_count = 1;
  uint8_t *mapped;
  CHECK(upload->Map(0, nullptr, (void **)&mapped));
  for (UINT m = 0; m < kTexMips; m++)
    for (UINT y = 0; y < tex_rows[m]; y++)
      std::fill_n((float *)(mapped + tex_fp[m].Offset + y * tex_fp[m].Footprint.RowPitch), tex_fp[m].Footprint.Width,
                  float(m + 1) * 0.25f);
  for (UINT m = 0; m < kAnisoMips; m++)
    for (UINT y = 0; y < aniso_rows[m]; y++)
      std::fill_n((float *)(mapped + aniso_fp[m].Offset + y * aniso_fp[m].Footprint.RowPitch),
                  aniso_fp[m].Footprint.Width, float(m));
  memcpy(mapped + seed_offset, seed, sizeof(seed));
  memcpy(mapped + draw_args_offset, &draw_args, sizeof(draw_args));
  memcpy(mapped + dispatch_args_offset, &dispatch_args, sizeof(dispatch_args));
  memcpy(mapped + count_offset, &indirect_count, sizeof(indirect_count));
  upload->Unmap(0, nullptr);

  ComPtr<ID3D12DescriptorHeap> srvs, samplers, rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC srv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  D3D12_DESCRIPTOR_HEAP_DESC sampler_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 3,
                                               D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&srv_heap_desc, IID_PPV_ARGS(&srvs)));
  CHECK(device->CreateDescriptorHeap(&sampler_heap_desc, IID_PPV_ARGS(&samplers)));
  CHECK(device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtvs)));

  const UINT srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const UINT sampler_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  auto srv_cpu = [&](UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{srvs->GetCPUDescriptorHandleForHeapStart().ptr + i * srv_step};
  };
  auto sampler_cpu = [&](UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{samplers->GetCPUDescriptorHandleForHeapStart().ptr + i * sampler_step};
  };
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);

  auto write_srv = [&](UINT slot, ID3D12Resource *res, UINT mips, float min_lod_clamp) {
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{DXGI_FORMAT_R32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D,
                                         D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    desc.Texture2D = {0, mips, 0, min_lod_clamp};
    device->CreateShaderResourceView(res, &desc, srv_cpu(slot));
  };

  // phase 1 descriptors: plain point-clamp samplers and unclamped SRVs (no emulation bits set on device)
  write_srv(0, tex.Get(), kTexMips, 0.0f);
  write_srv(1, aniso_tex.Get(), kAnisoMips, 0.0f);
  write_srv(2, tex.Get(), kTexMips, 0.0f);
  D3D12_SAMPLER_DESC plain_sampler{D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                   D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP};
  plain_sampler.MaxLOD = D3D12_FLOAT32_MAX;
  for (UINT i = 0; i < 3; i++)
    device->CreateSampler(&plain_sampler, sampler_cpu(i));

  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));

  auto make_list = [&](ComPtr<ID3D12CommandAllocator> &alloc, ComPtr<ID3D12GraphicsCommandList> &cmd,
                       D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT,
                       ID3D12PipelineState *initial = nullptr) -> HRESULT {
    HRESULT hr = device->CreateCommandAllocator(type, IID_PPV_ARGS(&alloc));
    if (FAILED(hr))
      return hr;
    return device->CreateCommandList(0, type, alloc.Get(), initial, IID_PPV_ARGS(&cmd));
  };

  ComPtr<ID3D12CommandAllocator> upload_alloc, reexec_alloc, v10_alloc, vol_alloc, bundle_alloc, bundle_list_alloc,
      bundle_list2_alloc, indirect_alloc;
  ComPtr<ID3D12GraphicsCommandList> upload_list, reexec_list, v10_list, vol_list, bundle, bundle_list, bundle_list2,
      indirect_list;
  CHECK(make_list(upload_alloc, upload_list));
  CHECK(make_list(reexec_alloc, reexec_list));
  CHECK(make_list(v10_alloc, v10_list));
  CHECK(make_list(vol_alloc, vol_list));
  CHECK(make_list(bundle_alloc, bundle, D3D12_COMMAND_LIST_TYPE_BUNDLE, pso_v10_gfx.Get()));
  CHECK(make_list(bundle_list_alloc, bundle_list));
  CHECK(make_list(bundle_list2_alloc, bundle_list2));
  CHECK(make_list(indirect_alloc, indirect_list));

  step("upload textures");
  for (UINT m = 0; m < kTexMips; m++) {
    D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = m}},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = tex_fp[m]}};
    upload_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  for (UINT m = 0; m < kAnisoMips; m++) {
    D3D12_TEXTURE_COPY_LOCATION dst{aniso_tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = m}},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = aniso_fp[m]}};
    upload_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  transition(upload_list.Get(), tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  transition(upload_list.Get(), aniso_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  CHECK(submit(device.Get(), queue.Get(), upload_list.Get()));

  auto record_copy_rt = [&](ID3D12GraphicsCommandList *cmd) {
    transition(cmd, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = rt_fp}};
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(cmd, target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  };

  auto record_draw_and_dispatch = [&](ID3D12GraphicsCommandList *cmd, ID3D12RootSignature *rs,
                                      ID3D12PipelineState *gfx_pso, ID3D12PipelineState *cs_pso, bool indirect) {
    ID3D12DescriptorHeap *heaps[] = {srvs.Get(), samplers.Get()};
    cmd->SetDescriptorHeaps(2, heaps);
    cmd->SetPipelineState(gfx_pso);
    cmd->SetGraphicsRootSignature(rs);
    cmd->SetGraphicsRootDescriptorTable(0, srvs->GetGPUDescriptorHandleForHeapStart());
    cmd->SetGraphicsRootDescriptorTable(1, samplers->GetGPUDescriptorHandleForHeapStart());
    D3D12_VIEWPORT viewport{0, 0, 2, 2, 0, 1};
    D3D12_RECT scissor{0, 0, 2, 2};
    cmd->RSSetViewports(1, &viewport);
    cmd->RSSetScissorRects(1, &scissor);
    cmd->ClearRenderTargetView(rtv, seed, 0, nullptr);
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (indirect)
      cmd->ExecuteIndirect(draw_sig.Get(), 1, upload.Get(), draw_args_offset, upload.Get(), count_offset);
    else
      cmd->DrawInstanced(3, 1, 0, 0);
    record_copy_rt(cmd);

    if (cs_pso) {
      transition(cmd, uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
      cmd->CopyBufferRegion(uav.Get(), 0, upload.Get(), seed_offset, 16);
      transition(cmd, uav.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      cmd->SetPipelineState(cs_pso);
      cmd->SetComputeRootSignature(rs);
      cmd->SetComputeRootDescriptorTable(0, srvs->GetGPUDescriptorHandleForHeapStart());
      cmd->SetComputeRootDescriptorTable(1, samplers->GetGPUDescriptorHandleForHeapStart());
      cmd->SetComputeRootUnorderedAccessView(2, uav->GetGPUVirtualAddress());
      if (indirect)
        cmd->ExecuteIndirect(dispatch_sig.Get(), 1, upload.Get(), dispatch_args_offset, upload.Get(), count_offset);
      else
        cmd->Dispatch(1, 1, 1);
      transition(cmd, uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      cmd->CopyBufferRegion(readback.Get(), uav_readback_offset, uav.Get(), 0, 16);
      transition(cmd, uav.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
  };

  const float tolerance = std::ldexp(1.0f, -D3D12_MIP_LOD_FRACTIONAL_BIT_COUNT);
  auto check_output = [&](const char *label, ID3D12GraphicsCommandList *cmd, const float want_ps[4],
                          const float *want_cs) {
    step("%s", label);
    CHECK(forget(readback.Get()));
    CHECK(execute(device.Get(), queue.Get(), cmd));
    const char *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    const char *ps_names[4] = {"border", "aniso", "clamped_srv", "alpha"};
    for (UINT y = 0; y < 2; y++)
      for (UINT x = 0; x < 2; x++) {
        const float *px = (const float *)(got + y * rt_fp.Footprint.RowPitch + x * 4 * sizeof(float));
        for (UINT c = 0; c < 4; c++)
          expect(std::fabs(px[c] - want_ps[c]) <= tolerance, "%s PS %s at %u,%u gave %g, want %g", label, ps_names[c],
                 x, y, px[c], want_ps[c]);
      }
    if (want_cs) {
      const float *cs_val = (const float *)(got + uav_readback_offset);
      const char *cs_names[4] = {"border", "clamped_srv", "zero", "one"};
      for (UINT c = 0; c < 4; c++)
        expect(std::fabs(cs_val[c] - want_cs[c]) <= tolerance, "%s CS %s gave %g, want %g", label, cs_names[c],
               cs_val[c], want_cs[c]);
    }
    readback->Unmap(0, nullptr);
    return 0;
  };

  // record ALL command lists and the bundle BEFORE creating any descriptor requiring emulation
  step("record command lists and bundle while device is lean");
  record_draw_and_dispatch(reexec_list.Get(), rs_v10.Get(), pso_v10_gfx.Get(), pso_v10_cs.Get(), false);
  CHECK(reexec_list->Close());

  record_draw_and_dispatch(v10_list.Get(), rs_v10.Get(), pso_v10_gfx.Get(), pso_v10_cs.Get(), false);
  CHECK(v10_list->Close());

  record_draw_and_dispatch(vol_list.Get(), rs_volatile.Get(), pso_vol_gfx.Get(), pso_vol_cs.Get(), false);
  CHECK(vol_list->Close());

  bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  bundle->DrawInstanced(3, 1, 0, 0);
  CHECK(bundle->Close());
  auto record_bundle_parent = [&](ID3D12GraphicsCommandList *parent) {
    ID3D12DescriptorHeap *heaps[] = {srvs.Get(), samplers.Get()};
    parent->SetDescriptorHeaps(2, heaps);
    parent->SetGraphicsRootSignature(rs_v10.Get());
    parent->SetGraphicsRootDescriptorTable(0, srvs->GetGPUDescriptorHandleForHeapStart());
    parent->SetGraphicsRootDescriptorTable(1, samplers->GetGPUDescriptorHandleForHeapStart());
    D3D12_VIEWPORT viewport{0, 0, 2, 2, 0, 1};
    D3D12_RECT scissor{0, 0, 2, 2};
    parent->RSSetViewports(1, &viewport);
    parent->RSSetScissorRects(1, &scissor);
    parent->ClearRenderTargetView(rtv, seed, 0, nullptr);
    parent->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    parent->ExecuteBundle(bundle.Get());
    record_copy_rt(parent);
    return parent->Close();
  };
  CHECK(record_bundle_parent(bundle_list.Get()));
  CHECK(record_bundle_parent(bundle_list2.Get()));

  record_draw_and_dispatch(indirect_list.Get(), rs_v10.Get(), pso_v10_gfx.Get(), pso_v10_cs.Get(), true);
  CHECK(indirect_list->Close());

  // phase 1: execute reexec_list a first time while the device is still lean (plain descriptors)
  // footprint 16x1 with point clamp -> log2(16) = mip 4
  const float want_lean_ps[4] = {0.25f, 4.0f, 0.25f, 1.0f};
  const float want_lean_cs[4] = {0.25f, 0.25f, 0.0f, 1.0f};
  if (check_output("phase 1: first execution while lean", reexec_list.Get(), want_lean_ps, want_lean_cs))
    return 1;

  // phase 2: overwrite heap descriptors AFTER Close() and before ExecuteCommandLists() with:
  // - custom border color {0.375, 0, 0, 1} (triggers NO_CUSTOM_BORDER)
  // - biased anisotropic sampler MaxAnisotropy=4, MipLODBias=-1 (triggers NO_ANISO_BIAS | NO_ANISO_SAMPLER_BIAS)
  // - over-clamped SRV ResourceMinLODClamp=3+1/256 on 4-mip texture (triggers NO_EMPTY_SRV_CLAMP)
  step("create late descriptors requiring sampler and SRV emulations");
  D3D12_SAMPLER_DESC border_sampler{D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER,
                                    D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER};
  border_sampler.BorderColor[0] = 0.375f;
  border_sampler.BorderColor[3] = 1.0f;
  border_sampler.MaxLOD = D3D12_FLOAT32_MAX;
  device->CreateSampler(&border_sampler, sampler_cpu(0));

  D3D12_SAMPLER_DESC aniso_sampler{D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                                   D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP, -1.0f, 4,
                                   D3D12_COMPARISON_FUNC_NEVER};
  aniso_sampler.MaxLOD = D3D12_FLOAT32_MAX;
  device->CreateSampler(&aniso_sampler, sampler_cpu(1));

  write_srv(2, tex.Get(), kTexMips, 3.0f + 1.0f / 256.0f);

  // footprint 16x1 with MaxAnisotropy=4 -> minor = 16/4 = 4, log2(4) + (-1) = mip 1
  const float want_full_ps[4] = {0.375f, 1.0f, 0.0f, 1.0f};
  const float want_full_cs[4] = {0.375f, 0.0f, 0.0f, 1.0f};

  if (check_output("phase 2: v1.0 pre-recorded list", v10_list.Get(), want_full_ps, want_full_cs))
    return 1;
  if (check_output("phase 2: v1.1 DESCRIPTORS_VOLATILE pre-recorded list", vol_list.Get(), want_full_ps, want_full_cs))
    return 1;
  if (check_output("phase 2: v1.0 ExecuteBundle pre-recorded list 1", bundle_list.Get(), want_full_ps, nullptr))
    return 1;
  if (check_output("phase 2: v1.0 ExecuteBundle pre-recorded list 2", bundle_list2.Get(), want_full_ps, nullptr))
    return 1;
  if (check_output("phase 2: v1.0 ExecuteIndirect pre-recorded list", indirect_list.Get(), want_full_ps, want_full_cs))
    return 1;
  if (check_output("phase 2: re-execute closed list after late descriptors", reexec_list.Get(), want_full_ps,
                   want_full_cs))
    return 1;
  if (check_output("phase 2: third execution of patched closed list", reexec_list.Get(), want_full_ps, want_full_cs))
    return 1;

  return verdict();
}
