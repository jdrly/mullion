// contract: a committed texture starts zeroed unless made with D3D12_HEAP_FLAG_CREATE_NOT_ZEROED ("By default,
// committed resources and heaps are almost always zeroed upon creation", D3D12_HEAP_FLAGS; "Committed resources do not
// require any special initialization", D3D12 Resource Heaps spec), render targets and depth buffers too, whatever was
// released before it. one made with that flag starts undefined, and may be memory a released texture had; it is then
// a texture of its own: its views name its own subresources, and what a clear writes there is what a copy reads back,
// whatever views the released one had. rounds alternate: an even one makes the texture without the flag and reads it
// before anything writes it (zero), an odd one with it, after the even one before it made and released a texture of
// the same description. each round makes its views in another order than the round before (a view of the last
// round's subresource order would clear the wrong one), clears every subresource and checks them all; RGBA8 targets,
// typeless ones with sRGB views and D32 depth buffers, with mips and array layers, and plain textures, which are
// given data before they are released. the textures are of more than a MiB each.
// after those rounds, recycled pooled committed targets without CREATE_NOT_ZEROED are written directly before any read
// barrier and then transitioned to SHADER_RESOURCE: multi-mip/array RTs drawn into or cleared on one subresource keep
// their rendered/cleared pixels while untouched subresources read 0, D32_FLOAT_S8X24_UINT DSVs cleared depth-only keep
// their depth while stencil reads 0 (plus a no-clear draw covering the full-plane in-pass fast path), predicated full
// RT clears and predicated CopyResource both preserve executed writes and leave skipped targets zeroed, and full
// ResolveSubresource / partial ResolveSubresourceRegion preserve resolved pixels while leaving untouched pixels zeroed.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_heap_flags
// https://microsoft.github.io/DirectX-Specs/d3d/ResourceHeaps.html
#include "d3d12_test.hpp"
#include <algorithm>
#include <d3d12.h>
#include <vector>

static constexpr UINT width = 512, height = 256, mips = 3, layers = 2, subs = mips * layers, rounds = 6;

static const char draw_hlsl[] = R"hlsl(
cbuffer draw_params : register(b0) { float4 color; float z_value; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  float2 p = float2((id == 1) ? 3.0f : -1.0f, (id == 2) ? 3.0f : -1.0f);
  return float4(p, z_value, 1.0f);
}
float4 ps() : SV_Target { return color; }
)hlsl";

static const char read_color_hlsl[] = R"hlsl(
Texture2DArray<float4> color_tex : register(t0);
RWStructuredBuffer<uint> out_words : register(u0);
cbuffer read_params : register(b0) { uint mip, layer, w, h; };
[numthreads(1, 1, 1)] void cs() {
  for (uint i = 0; i < 3; i++) {
    int x = (i == 0) ? 0 : (i == 1 ? int(w / 2) : int(w - 1));
    int y = (i == 0) ? 0 : (i == 1 ? int(h / 2) : int(h - 1));
    float4 c = color_tex.Load(int4(x, y, int(layer), int(mip)));
    uint r = (uint)(saturate(c.r) * 255.0f + 0.5f);
    uint g = (uint)(saturate(c.g) * 255.0f + 0.5f);
    uint b = (uint)(saturate(c.b) * 255.0f + 0.5f);
    uint a = (uint)(saturate(c.a) * 255.0f + 0.5f);
    out_words[i] = r | (g << 8) | (b << 16) | (a << 24);
  }
}
)hlsl";

static const char read_ds_hlsl[] = R"hlsl(
Texture2D<float> depth_tex : register(t0);
Texture2D<uint4> stencil_tex : register(t1);
RWStructuredBuffer<uint> out_words : register(u0);
cbuffer read_params : register(b0) { uint w, h, pad0, pad1; };
[numthreads(1, 1, 1)] void cs() {
  for (uint i = 0; i < 3; i++) {
    int x = (i == 0) ? 0 : (i == 1 ? int(w / 2) : int(w - 1));
    int y = (i == 0) ? 0 : (i == 1 ? int(h / 2) : int(h - 1));
    out_words[i * 2] = asuint(depth_tex.Load(int3(x, y, 0)));
    out_words[i * 2 + 1] = stencil_tex.Load(int3(x, y, 0)).y;
  }
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(draw_hlsl, "vs", "vs");
  auto ps = compiler.compile(draw_hlsl, "ps", "ps");
  auto cs_color = compiler.compile(read_color_hlsl, "cs", "cs");
  auto cs_ds = compiler.compile(read_ds_hlsl, "cs", "cs");
  if (!expect(!vs.empty() && !ps.empty() && !cs_color.empty() && !cs_ds.empty(), "shaders did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, subs};
  D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, subs};
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  const UINT rtv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const UINT dsv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

  // each subresource's value in a round, as four bytes or a depth
  auto value = [](UINT round, UINT sub) { return 0xff000000u | (round * 37 + 11) << 8 | (sub * 29 + 5); };
  auto depth = [](UINT round, UINT sub) { return float(round * subs + sub + 1) / float(rounds * subs + 1); };

  for (UINT kind = 0; kind < 4; kind++)
    for (UINT round = 0; round < rounds; round++) {
      step("kind %u round %u", kind, round);
      const bool is_depth = kind == 2, plain = kind == 3;
      const DXGI_FORMAT format = kind == 1 ? DXGI_FORMAT_R8G8B8A8_TYPELESS
                                 : is_depth ? DXGI_FORMAT_D32_FLOAT
                                            : DXGI_FORMAT_R8G8B8A8_UNORM;
      D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, layers, mips, format, {1, 0},
                               D3D12_TEXTURE_LAYOUT_UNKNOWN,
                               plain      ? D3D12_RESOURCE_FLAG_NONE
                               : is_depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                                          : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_STATES state = plain      ? D3D12_RESOURCE_STATE_COPY_SOURCE
                                          : is_depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE
                                                     : D3D12_RESOURCE_STATE_RENDER_TARGET;
      ComPtr<ID3D12Resource> texture;
      // odd rounds start undefined: a plain texture's are not read, a target's only after its clears
      const bool not_zeroed = round % 2, undefined = plain && not_zeroed, zeroed = !not_zeroed;
      CHECK(device->CreateCommittedResource(&heap, not_zeroed ? D3D12_HEAP_FLAG_CREATE_NOT_ZEROED : D3D12_HEAP_FLAG_NONE,
                                            &desc, state, nullptr, IID_PPV_ARGS(&texture)));
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[subs];
      UINT64 total = 0;
      device->GetCopyableFootprints(&desc, 0, subs, 0, footprints, nullptr, nullptr, &total);
      auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
      auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
      auto first = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
      CHECK(forget(readback.Get()));
      CHECK(forget(first.Get()));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      // a target that starts zeroed, read before its clears
      if (!plain && zeroed) {
        transition(list.Get(), texture.Get(), state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (UINT sub = 0; sub < subs; sub++) {
          D3D12_TEXTURE_COPY_LOCATION dst{first.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
          dst.PlacedFootprint = footprints[sub];
          D3D12_TEXTURE_COPY_LOCATION src{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          src.SubresourceIndex = sub;
          list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, state);
      }
      // the views, in an order that turns with the round
      for (UINT k = 0; k < subs; k++) {
        const UINT sub = (k + round) % subs, mip = sub % mips, layer = sub / mips;
        if (plain)
          break;
        if (is_depth) {
          D3D12_DEPTH_STENCIL_VIEW_DESC view{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2DARRAY};
          view.Texture2DArray = {mip, layer, 1};
          D3D12_CPU_DESCRIPTOR_HANDLE at{dsvs->GetCPUDescriptorHandleForHeapStart().ptr + k * dsv_step};
          device->CreateDepthStencilView(texture.Get(), &view, at);
          list->ClearDepthStencilView(at, D3D12_CLEAR_FLAG_DEPTH, depth(round, sub), 0, 0, nullptr);
        } else {
          D3D12_RENDER_TARGET_VIEW_DESC view{kind == 1 ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM,
                                             D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
          view.Texture2DArray = {mip, layer, 1, 0};
          D3D12_CPU_DESCRIPTOR_HANDLE at{rtvs->GetCPUDescriptorHandleForHeapStart().ptr + k * rtv_step};
          device->CreateRenderTargetView(texture.Get(), &view, at);
          // an sRGB view's clear is encoded: the values are those that encode to the bytes wanted, 0 and 1
          // exactly, so a typeless round clears its subresources to black or white by the parity of the value
          const uint32_t v = value(round, sub);
          float color[4];
          for (int c = 0; c < 4; c++)
            color[c] = kind == 1 ? float((v >> (8 * c) & 1) | (c == 3)) : float(v >> (8 * c) & 0xff) / 255.0f;
          list->ClearRenderTargetView(at, color, 0, nullptr);
        }
      }
      if (!plain)
        transition(list.Get(), texture.Get(), state, D3D12_RESOURCE_STATE_COPY_SOURCE);
      for (UINT sub = 0; sub < subs; sub++) {
        D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = footprints[sub];
        D3D12_TEXTURE_COPY_LOCATION src{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        src.SubresourceIndex = sub;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      }
      if (plain) {
        // the plain texture is given data after it is read, for the next round's to start zeroed all the same
        transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        void *bytes;
        CHECK(upload->Map(0, nullptr, &bytes));
        memset(bytes, 0x5a, total);
        upload->Unmap(0, nullptr);
        for (UINT sub = 0; sub < subs; sub++) {
          D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
          src.PlacedFootprint = footprints[sub];
          D3D12_TEXTURE_COPY_LOCATION dst{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          dst.SubresourceIndex = sub;
          list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
      }
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      const uint8_t *bytes;
      bool ok = true;
      if (!plain && zeroed) {
        CHECK(first->Map(0, nullptr, (void **)&bytes));
        for (UINT sub = 0; sub < subs && ok; sub++) {
          const auto &fp = footprints[sub];
          for (UINT y = 0; y < fp.Footprint.Height && ok; y++)
            for (UINT x = 0; x < fp.Footprint.Width && ok; x++) {
              uint32_t got;
              memcpy(&got, bytes + fp.Offset + y * fp.Footprint.RowPitch + x * 4, 4);
              ok = expect(got == 0, "before its clears, subresource %u texel (%u,%u) is %08x, want 0", sub, x, y, got);
            }
        }
        first->Unmap(0, nullptr);
      }
      CHECK(readback->Map(0, nullptr, (void **)&bytes));
      for (UINT sub = 0; sub < subs && ok && !undefined; sub++) {
        const auto &fp = footprints[sub];
        for (UINT y = 0; y < fp.Footprint.Height && ok; y++)
          for (UINT x = 0; x < fp.Footprint.Width && ok; x++) {
            uint32_t got;
            memcpy(&got, bytes + fp.Offset + y * fp.Footprint.RowPitch + x * 4, 4);
            uint32_t want = value(round, sub);
            if (plain)
              want = 0;
            else if (kind == 1) {
              uint32_t bits = want;
              want = 0;
              for (int c = 0; c < 4; c++)
                want |= uint32_t((bits >> (8 * c) & 1) | (c == 3) ? 0xff : 0) << (8 * c);
            } else if (is_depth) {
              float d = depth(round, sub);
              memcpy(&want, &d, 4);
            }
            ok = expect(got == want, "subresource %u texel (%u,%u) is %08x, want %08x", sub, x, y, got, want);
          }
      }
      readback->Unmap(0, nullptr);
      if (!ok)
        return verdict();
    }

  // direct writes to recycled pooled targets (without an intervening read barrier) followed by SHADER_RESOURCE reads
  D3D12_ROOT_PARAMETER draw_param{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
  draw_param.Constants = {0, 0, 5};
  auto draw_rs = root_signature(device.Get(), {1, &draw_param});
  D3D12_DESCRIPTOR_RANGE srv_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2};
  D3D12_ROOT_PARAMETER read_params[3]{{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                      {D3D12_ROOT_PARAMETER_TYPE_UAV},
                                      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  read_params[0].DescriptorTable = {1, &srv_range};
  read_params[2].Constants = {0, 0, 4};
  auto read_rs = root_signature(device.Get(), {UINT(std::size(read_params)), read_params});
  if (!expect(bool(draw_rs) && bool(read_rs), "root signatures missing"))
    return verdict();

  ComPtr<ID3D12PipelineState> color_pso, depth_less_pso, depth_always_pso, read_color_pso, read_ds_pso;
  {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{draw_rs.Get(), bytecode(vs), bytecode(ps)};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    CHECK(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&color_pso)));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC dp{draw_rs.Get(), bytecode(vs)};
    dp.SampleMask = UINT_MAX;
    dp.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    dp.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    dp.RasterizerState.DepthClipEnable = TRUE;
    dp.DepthStencilState.DepthEnable = TRUE;
    dp.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    dp.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    dp.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dp.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    dp.SampleDesc.Count = 1;
    CHECK(device->CreateGraphicsPipelineState(&dp, IID_PPV_ARGS(&depth_less_pso)));
    dp.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    CHECK(device->CreateGraphicsPipelineState(&dp, IID_PPV_ARGS(&depth_always_pso)));

    D3D12_COMPUTE_PIPELINE_STATE_DESC cp{read_rs.Get(), bytecode(cs_color)};
    CHECK(device->CreateComputePipelineState(&cp, IID_PPV_ARGS(&read_color_pso)));
    cp.CS = bytecode(cs_ds);
    CHECK(device->CreateComputePipelineState(&cp, IID_PPV_ARGS(&read_ds_pso)));
  }

  D3D12_DESCRIPTOR_HEAP_DESC srv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ComPtr<ID3D12DescriptorHeap> srv_heap;
  CHECK(device->CreateDescriptorHeap(&srv_heap_desc, IID_PPV_ARGS(&srv_heap)));
  const UINT srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  auto out_uav = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 6 * sizeof(UINT), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto out_rb = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 6 * sizeof(UINT), D3D12_RESOURCE_STATE_COPY_DEST);
  auto pred_buf = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 16, D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(out_uav && out_rb && pred_buf, "helper buffers missing"))
    return verdict();
  {
    UINT64 *pred_words = nullptr;
    CHECK(pred_buf->Map(0, nullptr, (void **)&pred_words));
    pred_words[0] = 0;
    pred_words[1] = 1;
    pred_buf->Unmap(0, nullptr);
  }

  const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
  const float seed_color[4] = {0.75f, 0.50f, 0.25f, 1.0f};
  const D3D12_RESOURCE_STATES read_state =
      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

  auto seed_color_pool = [&](const D3D12_RESOURCE_DESC &desc) -> HRESULT {
    ComPtr<ID3D12Resource> seed;
    HRESULT hr = device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                 D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&seed));
    if (FAILED(hr))
      return hr;
    if (FAILED(hr = allocator->Reset()) || FAILED(hr = list->Reset(allocator.Get(), nullptr)))
      return hr;
    const UINT sub_count = UINT(desc.MipLevels) * UINT(desc.DepthOrArraySize);
    for (UINT sub = 0; sub < sub_count; sub++) {
      const UINT mip = sub % desc.MipLevels, layer = sub / desc.MipLevels;
      D3D12_RENDER_TARGET_VIEW_DESC view{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
      view.Texture2DArray = {mip, layer, 1, 0};
      D3D12_CPU_DESCRIPTOR_HANDLE at{rtvs->GetCPUDescriptorHandleForHeapStart().ptr + sub * rtv_step};
      device->CreateRenderTargetView(seed.Get(), &view, at);
      list->ClearRenderTargetView(at, seed_color, 0, nullptr);
    }
    return submit(device.Get(), queue.Get(), list.Get());
  };

  auto check_color_samples = [&](ID3D12Resource *rt, UINT total_mips, UINT total_layers, UINT mip, UINT layer,
                                 const UINT want[3], const char *label) -> bool {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray = {0, total_mips, 0, total_layers, 0, 0.0f};
    auto h0 = srv_heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(rt, &srv, h0);
    device->CreateShaderResourceView(rt, &srv, D3D12_CPU_DESCRIPTOR_HANDLE{h0.ptr + srv_step});
    if (FAILED(forget(out_rb.Get())) || FAILED(allocator->Reset()) ||
        FAILED(list->Reset(allocator.Get(), read_color_pso.Get()))) {
      expect(false, "%s: command list setup failed", label);
      return false;
    }
    ID3D12DescriptorHeap *heaps[] = {srv_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(read_rs.Get());
    list->SetComputeRootDescriptorTable(0, srv_heap->GetGPUDescriptorHandleForHeapStart());
    list->SetComputeRootUnorderedAccessView(1, out_uav->GetGPUVirtualAddress());
    UINT c[4] = {mip, layer, std::max(width >> mip, 1u), std::max(height >> mip, 1u)};
    list->SetComputeRoot32BitConstants(2, 4, c, 0);
    list->Dispatch(1, 1, 1);
    transition(list.Get(), out_uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(out_rb.Get(), out_uav.Get());
    transition(list.Get(), out_uav.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (FAILED(submit(device.Get(), queue.Get(), list.Get()))) {
      expect(false, "%s: readback submit failed", label);
      return false;
    }
    UINT *got = nullptr;
    if (FAILED(out_rb->Map(0, nullptr, (void **)&got))) {
      expect(false, "%s: readback map failed", label);
      return false;
    }
    bool ok = true;
    for (UINT i = 0; i < 3 && ok; i++)
      ok = expect(got[i] == want[i], "%s mip %u layer %u sample %u is %08x, want %08x", label, mip, layer, i, got[i],
                  want[i]);
    out_rb->Unmap(0, nullptr);
    return ok;
  };

  auto check_color_sub = [&](ID3D12Resource *rt, UINT total_mips, UINT total_layers, UINT mip, UINT layer,
                             UINT want, const char *label) -> bool {
    const UINT wants[3] = {want, want, want};
    return check_color_samples(rt, total_mips, total_layers, mip, layer, wants, label);
  };

  // case 1: recycled multi-mip/array RT drawn directly via PreDraw (no prior clear/read) -> SHADER_RESOURCE
  {
    step("recycled multi-subresource RT drawn without prior clear");
    const D3D12_RESOURCE_DESC rt_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, layers, mips,
                                      DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    CHECK(seed_color_pool(rt_desc));
    ComPtr<ID3D12Resource> rt;
    CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt)));
    D3D12_RENDER_TARGET_VIEW_DESC rtv_view{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
    rtv_view.Texture2DArray = {0, 0, 1, 0};
    auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(rt.Get(), &rtv_view, rtv);
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), color_pso.Get()));
    list->SetGraphicsRootSignature(draw_rs.Get());
    const float draw_consts[5] = {0.2f, 0.6f, 0.8f, 1.0f, 0.5f};
    list->SetGraphicsRoot32BitConstants(0, 5, draw_consts, 0);
    D3D12_VIEWPORT vp{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, LONG(width), LONG(height)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    transition(list.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, read_state);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    for (UINT layer = 0; layer < layers; layer++)
      for (UINT mip = 0; mip < mips; mip++) {
        const UINT want = (mip == 0 && layer == 0) ? 0xffcc9933u : 0u;
        if (!check_color_sub(rt.Get(), mips, layers, mip, layer, want, "pooled multi-sub RT draw"))
          return verdict();
      }
  }

  // case 2: recycled multi-mip/array RT cleared on one subresource via ClearRenderTargetView -> SHADER_RESOURCE
  {
    step("recycled multi-subresource RT cleared on one subresource");
    const D3D12_RESOURCE_DESC rt_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, layers, mips,
                                      DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    CHECK(seed_color_pool(rt_desc));
    ComPtr<ID3D12Resource> rt;
    CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt)));
    D3D12_RENDER_TARGET_VIEW_DESC rtv_view{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
    rtv_view.Texture2DArray = {1, 1, 1, 0};
    auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(rt.Get(), &rtv_view, rtv);
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    const float clear_color[4] = {0.4f, 0.8f, 0.2f, 1.0f};
    list->ClearRenderTargetView(rtv, clear_color, 0, nullptr);
    transition(list.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, read_state);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    for (UINT layer = 0; layer < layers; layer++)
      for (UINT mip = 0; mip < mips; mip++) {
        const UINT want = (mip == 1 && layer == 1) ? 0xff33cc66u : 0u;
        if (!check_color_sub(rt.Get(), mips, layers, mip, layer, want, "pooled multi-sub RT clear"))
          return verdict();
      }
  }

  // cases 3 & 4: recycled D32_FLOAT_S8X24_UINT DSV cleared depth-only or drawn depth-only -> SHADER_RESOURCE
  const D3D12_RESOURCE_DESC ds_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1,
                                    DXGI_FORMAT_R32G8X24_TYPELESS, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
  auto seed_ds_pool = [&]() -> HRESULT {
    ComPtr<ID3D12Resource> seed;
    HRESULT hr = device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &ds_desc,
                                                 D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&seed));
    if (FAILED(hr))
      return hr;
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv_view{DXGI_FORMAT_D32_FLOAT_S8X24_UINT, D3D12_DSV_DIMENSION_TEXTURE2D};
    auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateDepthStencilView(seed.Get(), &dsv_view, dsv);
    if (FAILED(hr = allocator->Reset()) || FAILED(hr = list->Reset(allocator.Get(), nullptr)))
      return hr;
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, 0x5a, 0, nullptr);
    return submit(device.Get(), queue.Get(), list.Get());
  };

  auto check_ds = [&](ID3D12Resource *ds, float want_depth, UINT want_stencil, const char *label) -> bool {
    D3D12_SHADER_RESOURCE_VIEW_DESC d_srv{};
    d_srv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    d_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d_srv.Texture2D = {0, 1, 0, 0.0f};
    D3D12_SHADER_RESOURCE_VIEW_DESC s_srv{};
    s_srv.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    s_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    s_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s_srv.Texture2D = {0, 1, 1, 0.0f};
    auto h0 = srv_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE h1{h0.ptr + srv_step};
    device->CreateShaderResourceView(ds, &d_srv, h0);
    device->CreateShaderResourceView(ds, &s_srv, h1);
    if (FAILED(forget(out_rb.Get())) || FAILED(allocator->Reset()) ||
        FAILED(list->Reset(allocator.Get(), read_ds_pso.Get()))) {
      expect(false, "%s: command list setup failed", label);
      return false;
    }
    ID3D12DescriptorHeap *heaps[] = {srv_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(read_rs.Get());
    list->SetComputeRootDescriptorTable(0, srv_heap->GetGPUDescriptorHandleForHeapStart());
    list->SetComputeRootUnorderedAccessView(1, out_uav->GetGPUVirtualAddress());
    UINT c[4] = {width, height, 0, 0};
    list->SetComputeRoot32BitConstants(2, 4, c, 0);
    list->Dispatch(1, 1, 1);
    transition(list.Get(), out_uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(out_rb.Get(), out_uav.Get());
    transition(list.Get(), out_uav.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (FAILED(submit(device.Get(), queue.Get(), list.Get()))) {
      expect(false, "%s: readback submit failed", label);
      return false;
    }
    UINT *got = nullptr;
    if (FAILED(out_rb->Map(0, nullptr, (void **)&got))) {
      expect(false, "%s: readback map failed", label);
      return false;
    }
    UINT want_depth_bits = 0;
    memcpy(&want_depth_bits, &want_depth, sizeof(want_depth_bits));
    bool ok = true;
    for (UINT i = 0; i < 3 && ok; i++) {
      ok = expect(got[i * 2] == want_depth_bits, "%s sample %u depth bits %08x, want %08x", label, i, got[i * 2],
                  want_depth_bits) &&
           expect(got[i * 2 + 1] == want_stencil, "%s sample %u stencil %u, want %u", label, i, got[i * 2 + 1],
                  want_stencil);
    }
    out_rb->Unmap(0, nullptr);
    return ok;
  };

  for (bool clear_depth_only : {true, false}) {
    step(clear_depth_only ? "recycled D32S8 DSV depth-only clear + draw"
                          : "recycled D32S8 DSV direct draw (in-pass fast path)");
    CHECK(seed_ds_pool());
    ComPtr<ID3D12Resource> ds;
    CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &ds_desc,
                                          D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&ds)));
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv_view{DXGI_FORMAT_D32_FLOAT_S8X24_UINT, D3D12_DSV_DIMENSION_TEXTURE2D};
    auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateDepthStencilView(ds.Get(), &dsv_view, dsv);
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), clear_depth_only ? depth_less_pso.Get() : depth_always_pso.Get()));
    if (clear_depth_only)
      list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    list->SetGraphicsRootSignature(draw_rs.Get());
    const float z = clear_depth_only ? 0.625f : 0.75f;
    const float draw_consts[5] = {0.0f, 0.0f, 0.0f, 0.0f, z};
    list->SetGraphicsRoot32BitConstants(0, 5, draw_consts, 0);
    D3D12_VIEWPORT vp{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, LONG(width), LONG(height)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    transition(list.Get(), ds.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, read_state);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    if (!check_ds(ds.Get(), z, 0,
                  clear_depth_only ? "pooled D32S8 depth-only clear" : "pooled D32S8 direct draw fast path"))
      return verdict();
  }

  const D3D12_RESOURCE_DESC single_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1,
                                        DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};

  // case 5: recycled single-subresource RT with predicated full ClearRenderTargetView (run + skipped)
  for (UINT pred_index : {1u, 0u}) {
    step(pred_index ? "recycled RT predicated full clear (runs)" : "recycled RT predicated full clear (skipped)");
    CHECK(seed_color_pool(single_desc));
    ComPtr<ID3D12Resource> rt;
    CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &single_desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt)));
    auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(rt.Get(), nullptr, rtv);
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    list->SetPredication(pred_buf.Get(), UINT64(pred_index) * 8, D3D12_PREDICATION_OP_EQUAL_ZERO);
    const float clear_color[4] = {0.2f, 0.6f, 0.8f, 1.0f};
    list->ClearRenderTargetView(rtv, clear_color, 0, nullptr);
    list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    transition(list.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, read_state);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    const UINT want = pred_index ? 0xffcc9933u : 0u;
    if (!check_color_sub(rt.Get(), 1, 1, 0, 0, want, pred_index ? "pooled RT predicated run" : "pooled RT predicated skip"))
      return verdict();
  }

  // cases 6 & 7: full ResolveSubresource and partial ResolveSubresourceRegion into a recycled pooled RT
  {
    const D3D12_RESOURCE_DESC msaa_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1,
                                        DXGI_FORMAT_R8G8B8A8_UNORM, {4, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> msaa;
    CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &msaa_desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&msaa)));
    auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(msaa.Get(), nullptr, rtv);
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    const float msaa_color[4] = {0.2f, 0.6f, 0.8f, 1.0f};
    list->ClearRenderTargetView(rtv, msaa_color, 0, nullptr);
    transition(list.Get(), msaa.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));

    // case 6: full ResolveSubresource (fast path clears needs_zero without extra zero pass)
    {
      step("recycled RT full ResolveSubresource");
      CHECK(seed_color_pool(single_desc));
      ComPtr<ID3D12Resource> rt;
      CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &single_desc,
                                            D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&rt)));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      list->ResolveSubresource(rt.Get(), 0, msaa.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
      transition(list.Get(), rt.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, read_state);
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      if (!check_color_sub(rt.Get(), 1, 1, 0, 0, 0xffcc9933u, "pooled RT full resolve"))
        return verdict();
    }

    // case 7: partial ResolveSubresourceRegion keeps resolved rect and zeroes untouched pixels
    {
      step("recycled RT partial ResolveSubresourceRegion");
      ComPtr<ID3D12GraphicsCommandList1> list1;
      CHECK(list.As(&list1));
      CHECK(seed_color_pool(single_desc));
      ComPtr<ID3D12Resource> rt;
      CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &single_desc,
                                            D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&rt)));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      D3D12_RECT src_rect{0, 0, LONG(width / 2), LONG(height / 2)};
      list1->ResolveSubresourceRegion(rt.Get(), 0, 0, 0, msaa.Get(), 0, &src_rect, DXGI_FORMAT_R8G8B8A8_UNORM,
                                      D3D12_RESOLVE_MODE_AVERAGE);
      transition(list.Get(), rt.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, read_state);
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      const UINT wants[3] = {0xffcc9933u, 0u, 0u};
      if (!check_color_samples(rt.Get(), 1, 1, 0, 0, wants, "pooled RT partial resolve"))
        return verdict();
    }
  }

  // case 8: predicated CopyResource into a recycled pooled RT (run + skipped)
  {
    ComPtr<ID3D12Resource> copy_src;
    CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &single_desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&copy_src)));
    auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(copy_src.Get(), nullptr, rtv);
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    const float src_color[4] = {0.4f, 0.8f, 0.2f, 1.0f};
    list->ClearRenderTargetView(rtv, src_color, 0, nullptr);
    transition(list.Get(), copy_src.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));

    for (UINT pred_index : {1u, 0u}) {
      step(pred_index ? "recycled RT predicated CopyResource (runs)" : "recycled RT predicated CopyResource (skipped)");
      CHECK(seed_color_pool(single_desc));
      ComPtr<ID3D12Resource> rt;
      CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &single_desc,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rt)));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      list->SetPredication(pred_buf.Get(), UINT64(pred_index) * 8, D3D12_PREDICATION_OP_EQUAL_ZERO);
      list->CopyResource(rt.Get(), copy_src.Get());
      list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
      transition(list.Get(), rt.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read_state);
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      const UINT want = pred_index ? 0xff33cc66u : 0u;
      if (!check_color_sub(rt.Get(), 1, 1, 0, 0, want,
                           pred_index ? "pooled RT predicated copy run" : "pooled RT predicated copy skip"))
        return verdict();
    }
  }

  return verdict();
}
