// contract: a hull shader whose control-point function copies every output control-point register verbatim from the
// matching input control point (with or without the patch-constant function reading OutputPatch, and whether it keeps
// all VS output registers or a prefix of them) passes every control point and patch constant identically to the domain
// shader, while a hull shader whose control-point function modifies, zeros, sets constants on, or swizzles any output
// component preserves those changes (D3D11.3 11.6). In addition, a domain shader paired with pixel shaders reading
// different subsets of its user TEXCOORD outputs (or none, or with an unread SV_ClipDistance output) produces exact
// pixel results for each pipeline without shader-cache collisions and without stripping system values (D3D11.3 22.12).
#include "d3d12_test.hpp"
#include <array>
#include <cmath>
#include <functional>

static const char hlsl[] = R"hlsl(
struct CP {
  float4 pos : POS;
  float4 color : COLOR;
  uint tag : TAG;
};
struct CPSub {
  float4 pos : POS;
  float4 color : COLOR;
};
CP vs(uint id : SV_VertexID) {
  CP o;
  float x = float(id & 1);
  float y = float(id >> 1);
  o.pos = float4(x * 2.0 - 1.0, 1.0 - y * 2.0, 0.0, 1.0);
  o.color = float4(0.25 * (id + 1), 0.125 * (id + 1), 0.5, 0.75);
  o.tag = id + 10;
  return o;
}
struct PC {
  float edges[4] : SV_TessFactor;
  float inside[2] : SV_InsideTessFactor;
  float scale : SCALE;
};
PC pc_in(InputPatch<CP, 4> ip) {
  PC o;
  [unroll] for (int i = 0; i < 4; i++)
    o.edges[i] = 2.0;
  o.inside[0] = o.inside[1] = 2.0;
  o.scale = abs(ip[1].pos.x - ip[0].pos.x) * 0.5;
  return o;
}
PC pc_ocp(InputPatch<CP, 4> ip, OutputPatch<CP, 4> op) {
  PC o;
  [unroll] for (int i = 0; i < 4; i++)
    o.edges[i] = 2.0;
  o.inside[0] = o.inside[1] = 2.0;
  o.scale = abs(op[1].pos.x - op[0].pos.x) * 0.5 * (op[3].tag == 13 ? 1.0 : 0.0);
  return o;
}
PC pc_sub(InputPatch<CP, 4> ip, OutputPatch<CPSub, 4> op) {
  PC o;
  [unroll] for (int i = 0; i < 4; i++)
    o.edges[i] = 2.0;
  o.inside[0] = o.inside[1] = 2.0;
  o.scale = abs(op[1].pos.x - op[0].pos.x) * 0.5 * (ip[3].tag == 13 ? 1.0 : 0.0);
  return o;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)]
[patchconstantfunc("pc_in")]
CP hs_passthrough(InputPatch<CP, 4> ip, uint i : SV_OutputControlPointID) {
  return ip[i];
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)]
[patchconstantfunc("pc_ocp")]
CP hs_passthrough_ocp(InputPatch<CP, 4> ip, uint i : SV_OutputControlPointID) {
  return ip[i];
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)]
[patchconstantfunc("pc_sub")]
CPSub hs_passthrough_sub(InputPatch<CP, 4> ip, uint i : SV_OutputControlPointID) {
  CPSub o;
  o.pos = ip[i].pos;
  o.color = ip[i].color;
  return o;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)]
[patchconstantfunc("pc_in")]
CP hs_modify(InputPatch<CP, 4> ip, uint i : SV_OutputControlPointID) {
  CP o = ip[i];
  o.color.x = ip[i].color.x * 0.5 + 0.1;
  o.tag = ip[i].tag + 5;
  return o;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)]
[patchconstantfunc("pc_in")]
CP hs_zero(InputPatch<CP, 4> ip, uint i : SV_OutputControlPointID) {
  CP o = ip[i];
  o.color.y = 0.0;
  o.color.z = 0.25;
  return o;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)]
[patchconstantfunc("pc_in")]
CP hs_swizzle(InputPatch<CP, 4> ip, uint i : SV_OutputControlPointID) {
  CP o = ip[i];
  o.color = ip[i].color.yxwz;
  return o;
}
struct DSO {
  float4 pos : SV_Position;
  float4 color : COLOR;
};
[domain("quad")]
DSO ds(PC pc, float2 uv : SV_DomainLocation, const OutputPatch<CP, 4> p) {
  DSO o;
  o.pos = lerp(lerp(p[0].pos, p[1].pos, uv.x), lerp(p[2].pos, p[3].pos, uv.x), uv.y);
  float4 c = lerp(lerp(p[0].color, p[1].color, uv.x), lerp(p[2].color, p[3].color, uv.x), uv.y);
  uint tag_sum = p[0].tag + p[1].tag + p[2].tag + p[3].tag;
  o.color = float4(c.rgb * pc.scale, c.a + float(tag_sum) * 0.01);
  return o;
}
[domain("quad")]
DSO ds_sub(PC pc, float2 uv : SV_DomainLocation, const OutputPatch<CPSub, 4> p) {
  DSO o;
  o.pos = lerp(lerp(p[0].pos, p[1].pos, uv.x), lerp(p[2].pos, p[3].pos, uv.x), uv.y);
  float4 c = lerp(lerp(p[0].color, p[1].color, uv.x), lerp(p[2].color, p[3].color, uv.x), uv.y);
  o.color = float4(c.rgb * pc.scale, c.a);
  return o;
}
float4 ps(DSO i) : SV_Target { return i.color; }
struct DSWide {
  float4 pos : SV_Position;
  float4 t0 : TEXCOORD0;
  float4 t1 : TEXCOORD1;
  float4 t2 : TEXCOORD2;
  float4 t3 : TEXCOORD3;
  float4 t4 : TEXCOORD4;
  float4 t5 : TEXCOORD5;
};
[domain("quad")]
DSWide ds_wide(PC pc, float2 uv : SV_DomainLocation, const OutputPatch<CP, 4> p) {
  DSWide o;
  o.pos = lerp(lerp(p[0].pos, p[1].pos, uv.x), lerp(p[2].pos, p[3].pos, uv.x), uv.y);
  o.t0 = float4(uv.x, uv.y, 0.125, 1.0);
  o.t1 = float4(1.0 - uv.x, uv.y * 0.5, 0.25, 0.75);
  o.t2 = float4(0.375, 0.625, uv.x, uv.y);
  o.t3 = float4(0.25, 0.5 * uv.x, 0.75 * uv.y, 0.5);
  o.t4 = float4(0.875, 0.125, 0.25, 0.5);
  o.t5 = float4(0.125 + 0.5 * uv.y, 0.25 + 0.25 * uv.x, 0.5, 0.25);
  return o;
}
float4 ps_wide_a(DSWide i) : SV_Target {
  return float4(i.t0.x + i.t3.x, i.t0.y + i.t3.y, i.t0.z + i.t3.z, i.t3.w);
}
float4 ps_wide_b(DSWide i) : SV_Target {
  return float4(i.t1.x + i.t5.x, i.t1.y + i.t5.y, i.t1.z + i.t5.z, i.t1.w + i.t5.w);
}
float4 ps_wide_none(DSWide i) : SV_Target {
  return float4(0.25, 0.5, 0.75, 1.0);
}
struct DSClip {
  float4 pos : SV_Position;
  float4 t0 : TEXCOORD0;
  float4 t1 : TEXCOORD1;
  float clip : SV_ClipDistance0;
};
[domain("quad")]
DSClip ds_clip(PC pc, float2 uv : SV_DomainLocation, const OutputPatch<CP, 4> p) {
  DSClip o;
  o.pos = lerp(lerp(p[0].pos, p[1].pos, uv.x), lerp(p[2].pos, p[3].pos, uv.x), uv.y);
  o.t0 = float4(uv.x, uv.y, 0.5, 1.0);
  o.t1 = float4(0.9, 0.8, 0.7, 0.6);
  o.clip = uv.x - 0.5;
  return o;
}
float4 ps_clip(DSClip i) : SV_Target { return i.t0; }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs");
  auto ds = compiler.compile(hlsl, "ds", "ds"), ds_sub = compiler.compile(hlsl, "ds_sub", "ds");
  auto ds_wide = compiler.compile(hlsl, "ds_wide", "ds"), ds_clip = compiler.compile(hlsl, "ds_clip", "ds");
  auto ps = compiler.compile(hlsl, "ps", "ps"), ps_wide_a = compiler.compile(hlsl, "ps_wide_a", "ps");
  auto ps_wide_b = compiler.compile(hlsl, "ps_wide_b", "ps"), ps_wide_none = compiler.compile(hlsl, "ps_wide_none", "ps");
  auto ps_clip = compiler.compile(hlsl, "ps_clip", "ps");
  if (vs.empty() || ds.empty() || ds_sub.empty() || ds_wide.empty() || ds_clip.empty() || ps.empty() ||
      ps_wide_a.empty() || ps_wide_b.empty() || ps_wide_none.empty() || ps_clip.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }

  struct Case {
    const char *name;
    const char *hs_entry;
    const std::string *ds_code;
    const std::string *ps_code;
    std::function<std::array<float, 4>(float, float)> expected;
  };
  const Case cases[] = {
      {"passthrough", "hs_passthrough", &ds, &ps,
       [](float u, float v) {
         float lin = 1.0f + u + 2.0f * v;
         return std::array<float, 4>{0.25f * lin, 0.125f * lin, 0.5f, 1.21f};
       }},
      {"passthrough with OutputPatch read", "hs_passthrough_ocp", &ds, &ps,
       [](float u, float v) {
         float lin = 1.0f + u + 2.0f * v;
         return std::array<float, 4>{0.25f * lin, 0.125f * lin, 0.5f, 1.21f};
       }},
      {"passthrough prefix subset", "hs_passthrough_sub", &ds_sub, &ps,
       [](float u, float v) {
         float lin = 1.0f + u + 2.0f * v;
         return std::array<float, 4>{0.25f * lin, 0.125f * lin, 0.5f, 0.75f};
       }},
      {"modified output", "hs_modify", &ds, &ps,
       [](float u, float v) {
         float lin = 1.0f + u + 2.0f * v;
         return std::array<float, 4>{0.125f * lin + 0.1f, 0.125f * lin, 0.5f, 1.41f};
       }},
      {"zeroed and constant output", "hs_zero", &ds, &ps,
       [](float u, float v) {
         float lin = 1.0f + u + 2.0f * v;
         return std::array<float, 4>{0.25f * lin, 0.0f, 0.25f, 1.21f};
       }},
      {"swizzled output", "hs_swizzle", &ds, &ps,
       [](float u, float v) {
         float lin = 1.0f + u + 2.0f * v;
         return std::array<float, 4>{0.125f * lin, 0.25f * lin, 0.75f, 0.96f};
       }},
      {"strip dead varyings subset A (TEXCOORD0,3)", "hs_passthrough", &ds_wide, &ps_wide_a,
       [](float u, float v) { return std::array<float, 4>{u + 0.25f, v + 0.5f * u, 0.125f + 0.75f * v, 0.5f}; }},
      {"strip dead varyings subset B (TEXCOORD1,5)", "hs_passthrough", &ds_wide, &ps_wide_b,
       [](float u, float v) {
         return std::array<float, 4>{1.125f - u + 0.5f * v, 0.25f + 0.25f * u + 0.5f * v, 0.75f, 1.0f};
       }},
      {"strip all user varyings", "hs_passthrough", &ds_wide, &ps_wide_none,
       [](float, float) { return std::array<float, 4>{0.25f, 0.5f, 0.75f, 1.0f}; }},
      {"keep SV_ClipDistance when stripping dead varyings", "hs_passthrough", &ds_clip, &ps_clip,
       [](float u, float v) {
         return u < 0.5f ? std::array<float, 4>{-1.0f, -1.0f, -1.0f, -1.0f} : std::array<float, 4>{u, v, 0.5f, 1.0f};
       }},
  };

  const UINT size = 16;
  const float tolerance = 1e-3f;
  const DXGI_FORMAT format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto rs = root_signature(device.Get(), {});
  if (!rs) {
    printf("failed: root signature\n");
    return 1;
  }

  std::vector<ComPtr<ID3D12PipelineState>> psos;
  for (auto &c : cases) {
    auto hs = compiler.compile(hlsl, c.hs_entry, "hs");
    if (hs.empty()) {
      printf("failed: %s did not compile\n", c.hs_entry);
      return 1;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs.Get();
    desc.VS = bytecode(vs);
    desc.HS = bytecode(hs);
    desc.DS = bytecode(*c.ds_code);
    desc.PS = bytecode(*c.ps_code);
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = format;
    desc.SampleDesc = {1, 0};
    ComPtr<ID3D12PipelineState> pso;
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
    psos.push_back(pso);
  }

  ComPtr<ID3D12Resource> target;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, format, {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  ComPtr<ID3D12DescriptorHeap> rtv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heap)));
  auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 bytes;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(
      0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), psos[0].Get(), IID_PPV_ARGS(&list)
  ));
  CHECK(list->Close());

  unsigned failures = 0;
  for (size_t i = 0; i < psos.size(); i++) {
    auto &c = cases[i];
    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), psos[i].Get()));
    const float clear[4] = {-1, -1, -1, -1};
    list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    D3D12_VIEWPORT viewport{0, 0, size, size, 0, 1};
    D3D12_RECT scissor{0, 0, size, size};
    list->SetGraphicsRootSignature(rs.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
    list->DrawInstanced(4, 1, 0, 0);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = footprint}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));

    char *pixels;
    CHECK(readback->Map(0, nullptr, (void **)&pixels));
    unsigned mismatches = 0;
    for (UINT y = 0; y < size; y++)
      for (UINT x = 0; x < size; x++) {
        auto got = (const float *)(pixels + y * footprint.Footprint.RowPitch) + 4 * x;
        float u = (x + 0.5f) / size, v = (y + 0.5f) / size;
        auto want = c.expected(u, v);
        bool match = true;
        for (int k = 0; k < 4; k++)
          match = match && std::abs(got[k] - want[k]) <= tolerance;
        if (!match && mismatches++ < 4)
          printf("%s: pixel %u,%u is %f,%f,%f,%f, want %f,%f,%f,%f\n", c.name, x, y, got[0], got[1], got[2], got[3],
                 want[0], want[1], want[2], want[3]);
      }
    readback->Unmap(0, nullptr);
    printf("%s: %u of %u pixels differ\n", c.name, mismatches, size * size);
    failures += mismatches;
  }
  printf("%s\n", failures ? "failed" : "passed");
  return failures != 0;
}
