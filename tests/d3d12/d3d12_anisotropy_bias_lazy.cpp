// contract: a pixel shader's Sample, SampleBias and SampleCmp through an anisotropic sampler add the LOD bias to the
// LOD of the clamped footprint (D3D11.3 7.18.11: "output.LOD = log2(lengthMinor)", then
// "biasedLOD = output.LOD + MipLODBias; biasedLOD = biasedLOD + srcLODBias;"), including when a pipeline state is
// created with a version 1.1 static sampler table before any anisotropic sampler exists, then draws first with a
// zero-bias anisotropic sampler (requiring gradient emulation for SampleBias while plain Sample has zero total bias)
// and then with a non-zero-bias anisotropic sampler (requiring a second lazy recompile so plain Sample and SampleCmp
// also emulate the clamped-footprint bias).
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#7.18.11
// https://learn.microsoft.com/en-us/windows/win32/direct3d12/root-signature-version-1-1
#include "d3d12_test.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>

// footprints whose ratio (16 and 3) distinguishes D3D's clamped-footprint bias from Metal's pre-clamp bias at
// MaxAnisotropy 4 with bias -1 and +1; every expected LOD is a whole mip in [0, 3]
static const float footprints[][2] = {{16, 1}, {1, 16}, {12, 4}, {4, 12}};
constexpr unsigned quads = std::size(footprints);

static const char hlsl[] = R"hlsl(
Texture2D<float> t : register(t0);
Texture2D<float> d : register(t1);
SamplerState s : register(s0);
SamplerComparisonState c : register(s1);
cbuffer C : register(b0) { float4 quad[QUADS]; float bias; };
struct O { float t : SV_Target0; float b : SV_Target1; float lo : SV_Target2; float hi : SV_Target3; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
O ps(float4 p : SV_Position) {
  float4 q = quad[uint(p.x) / 2];
  uint width, height, mips;
  t.GetDimensions(0, width, height, mips);
  float2 uv = p.xy * q.xy / float2(width, height);
  O o;
  o.t = t.Sample(s, uv);
  o.b = t.SampleBias(s, uv, bias);
  o.lo = d.SampleCmp(c, uv, q.z);
  o.hi = d.SampleCmp(c, uv, q.w);
  return o;
}
)hlsl";

static float
lod(const float footprint[2], float anisotropy, float bias, unsigned mips) {
  float major = std::max(footprint[0], footprint[1]), determinant = footprint[0] * footprint[1];
  float ratio = major * major / determinant;
  float minor = ratio > anisotropy ? major / anisotropy : determinant / major;
  return std::clamp(std::log2(minor) + bias, 0.0f, float(mips - 1));
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  step("compile shaders");
  const std::string define = "QUADS=" + std::to_string(quads);
  auto vs = compiler.compile(hlsl, "vs", "vs", {define}), ps = compiler.compile(hlsl, "ps", "ps", {define});
  if (!expect(!vs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  constexpr UINT size = 256, mips = std::bit_width(size), targets = 4, anisotropy = 4;
  constexpr float depth_scale = 16.0f, sample_bias = -1.0f;
  // strict order: zero-bias anisotropic sampler first, then negative and positive biased anisotropic samplers
  constexpr float sampler_biases[] = {0.0f, -1.0f, 1.0f};
  constexpr UINT phases = std::size(sampler_biases);

  // create root signature (version 1.1 static descriptors) and pipeline before any sampler exists
  D3D12_DESCRIPTOR_RANGE1 ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 2}};
  D3D12_ROOT_PARAMETER1 params[3] = {{D3D12_ROOT_PARAMETER_TYPE_CBV},
                                     {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                     {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}};
  params[1].DescriptorTable = {1, &ranges[0]};
  params[2].DescriptorTable = {1, &ranges[1]};
  auto rs = root_signature1(device.Get(), {3, params});
  if (!expect(bool(rs), "root signature was not created"))
    return verdict();

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
  pso_desc.pRootSignature = rs.Get();
  pso_desc.VS = bytecode(vs);
  pso_desc.PS = bytecode(ps);
  for (UINT i = 0; i < targets; i++) {
    pso_desc.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso_desc.RTVFormats[i] = DXGI_FORMAT_R32_FLOAT;
  }
  pso_desc.SampleMask = ~0u;
  pso_desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pso_desc.NumRenderTargets = targets;
  pso_desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso)));

  D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
  auto texture = [&](DXGI_FORMAT format, UINT64 width, UINT height, UINT16 layers, UINT16 levels,
                     D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, layers, levels, format, {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> res;
    device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&res));
    return res;
  };
  auto color = texture(DXGI_FORMAT_R32_FLOAT, size, size / 2, 1, mips, D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_COPY_DEST);
  auto depth = texture(DXGI_FORMAT_R32_TYPELESS, size, size / 2, 1, mips, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                       D3D12_RESOURCE_STATE_DEPTH_WRITE);
  auto target = texture(DXGI_FORMAT_R32_FLOAT, 2 * quads, 2, targets, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_RENDER_TARGET);
  if (!expect(color && depth && target, "textures were not created"))
    return verdict();

  auto color_desc = color->GetDesc(), target_desc = target->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT color_fp[mips], target_fp[targets];
  UINT64 color_bytes, target_bytes;
  device->GetCopyableFootprints(&color_desc, 0, mips, 0, color_fp, nullptr, nullptr, &color_bytes);
  device->GetCopyableFootprints(&target_desc, 0, targets, 0, target_fp, nullptr, nullptr, &target_bytes);
  constexpr UINT cb_stride = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
  const UINT64 cb_offset = (color_bytes + cb_stride - 1) / cb_stride * cb_stride;
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, cb_offset + cb_stride * phases,
                       D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, target_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && readback, "buffers were not created"))
    return verdict();

  char *mapped;
  CHECK(upload->Map(0, nullptr, (void **)&mapped));
  for (UINT m = 0; m < mips; m++)
    for (UINT y = 0; y < color_fp[m].Footprint.Height; y++)
      std::fill_n((float *)(mapped + color_fp[m].Offset + y * color_fp[m].Footprint.RowPitch),
                  color_fp[m].Footprint.Width, float(m));

  ComPtr<ID3D12DescriptorHeap> views, samplers, rtvs, dsvs;
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&views)));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2 * phases, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&samplers)));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, targets};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtvs)));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, mips};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&dsvs)));

  auto at = [&](ID3D12DescriptorHeap *h, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{h->GetCPUDescriptorHandleForHeapStart().ptr +
                                       i * device->GetDescriptorHandleIncrementSize(type)};
  };
  const UINT sampler_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  auto sampler_at = [&](UINT p, UINT k) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{samplers->GetCPUDescriptorHandleForHeapStart().ptr + (2 * p + k) * sampler_step};
  };

  D3D12_SHADER_RESOURCE_VIEW_DESC srv{DXGI_FORMAT_R32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D,
                                      D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
  srv.Texture2D.MipLevels = mips;
  device->CreateShaderResourceView(color.Get(), &srv, at(views.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0));
  device->CreateShaderResourceView(depth.Get(), &srv, at(views.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1));
  for (UINT i = 0; i < targets; i++) {
    D3D12_RENDER_TARGET_VIEW_DESC rtv{DXGI_FORMAT_R32_FLOAT, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
    rtv.Texture2DArray = {0, i, 1};
    device->CreateRenderTargetView(target.Get(), &rtv, at(rtvs.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, i));
  }

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

  step("upload mips and clear depth mips");
  for (UINT m = 0; m < mips; m++) {
    D3D12_TEXTURE_COPY_LOCATION dst{color.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = m}},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = color_fp[m]}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
    dsv.Texture2D.MipSlice = m;
    device->CreateDepthStencilView(depth.Get(), &dsv, at(dsvs.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, m));
    list->ClearDepthStencilView(at(dsvs.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, m), D3D12_CLEAR_FLAG_DEPTH,
                                m / depth_scale, 0, 0, nullptr);
  }
  transition(list.Get(), color.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  const float tolerance = std::ldexp(1.0f, -D3D12_MIP_LOD_FRACTIONAL_BIT_COUNT);
  const char *names[targets] = {"Sample", "SampleBias", "SampleCmp below", "SampleCmp above"};

  for (UINT p = 0; p < phases; p++) {
    float bias = sampler_biases[p];
    step("phase %u: create anisotropic samplers with MipLODBias %g and draw with pre-existing PSO", p, bias);
    D3D12_SAMPLER_DESC desc{D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                            D3D12_TEXTURE_ADDRESS_MODE_WRAP, bias, anisotropy, D3D12_COMPARISON_FUNC_LESS};
    desc.MaxLOD = D3D12_FLOAT32_MAX;
    device->CreateSampler(&desc, sampler_at(p, 0));
    desc.Filter = D3D12_FILTER_COMPARISON_ANISOTROPIC;
    device->CreateSampler(&desc, sampler_at(p, 1));

    float constants[quads * 4 + 1];
    for (UINT q = 0; q < quads; q++) {
      float want = lod(footprints[q], float(anisotropy), bias, mips);
      float values[] = {footprints[q][0], footprints[q][1], (want - 0.5f) / depth_scale, (want + 0.5f) / depth_scale};
      std::copy_n(values, 4, constants + 4 * q);
    }
    constants[quads * 4] = sample_bias;
    memcpy(mapped + cb_offset + cb_stride * p, constants, sizeof(constants));

    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pso.Get()));
    ID3D12DescriptorHeap *heaps[] = {views.Get(), samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(rs.Get());
    list->SetGraphicsRootConstantBufferView(0, upload->GetGPUVirtualAddress() + cb_offset + cb_stride * p);
    list->SetGraphicsRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootDescriptorTable(
        2, {samplers->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(2 * p) * sampler_step});
    D3D12_VIEWPORT viewport{0, 0, float(target_desc.Width), float(target_desc.Height), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(target_desc.Width), LONG(target_desc.Height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    auto first = rtvs->GetCPUDescriptorHandleForHeapStart();
    const float seed[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
    for (UINT k = 0; k < targets; k++)
      list->ClearRenderTargetView(at(rtvs.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, k), seed, 0, nullptr);
    list->OMSetRenderTargets(targets, &first, TRUE, nullptr);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT k = 0; k < targets; k++) {
      D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = k}},
          dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = target_fp[k]}};
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));

    const char *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    for (UINT q = 0; q < quads; q++) {
      step("phase %u (MipLODBias %g), footprint %gx%g", p, bias, footprints[q][0], footprints[q][1]);
      float want = lod(footprints[q], float(anisotropy), bias, mips);
      float wants[targets] = {want, lod(footprints[q], float(anisotropy), bias + sample_bias, mips), 1.0f, 0.0f};
      for (UINT k = 0; k < targets; k++)
        for (UINT y = 0; y < 2; y++)
          for (UINT x = 2 * q; x < 2 * q + 2; x++) {
            float value = *(const float *)(got + target_fp[k].Offset + y * target_fp[k].Footprint.RowPitch +
                                           x * sizeof(float));
            expect(std::fabs(value - wants[k]) <= tolerance, "%s at pixel %u,%u read %g, expected %g", names[k], x, y,
                   value, wants[k]);
          }
    }
    readback->Unmap(0, nullptr);
  }

  upload->Unmap(0, nullptr);
  return verdict();
}
