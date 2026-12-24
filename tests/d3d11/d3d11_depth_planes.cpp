// contract: what a depth-stencil view holds doesn't depend on which draws of a pass test it. a draw with depth and
// stencil disabled leaves both planes as they are (D3D11.3 17.9 and 17.12), and a later draw that enables one of them
// tests against the clear or the draws before it. expected values are the states' own results on four columns, on the
// immediate and on a deferred context.
#include "d3d11_test.hpp"
#include <array>

static const char kHlsl[] = R"hlsl(
cbuffer Draw : register(b0) { float z; uint color; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, z, 1);
}
uint ps() : SV_Target { return color; }
)hlsl";

static constexpr UINT kWidth = 4;

int
main() {
  auto vertex = compile(kHlsl, "vs", "vs"), pixel = compile(kHlsl, "ps", "ps");
  if (!expect(vertex && pixel, "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> immediate, deferred;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                          nullptr, &immediate));
  CHECK(device->CreateDeferredContext(0, &deferred));
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  CHECK(device->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &vs));
  CHECK(device->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &ps));
  struct Constants {
    float z;
    UINT color;
    UINT padding[2];
  };
  D3D11_BUFFER_DESC constants_desc{sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
  ComPtr<ID3D11Buffer> constants;
  CHECK(device->CreateBuffer(&constants_desc, nullptr, &constants));
  D3D11_RASTERIZER_DESC raster_desc{D3D11_FILL_SOLID, D3D11_CULL_NONE};
  raster_desc.DepthClipEnable = raster_desc.ScissorEnable = TRUE;
  ComPtr<ID3D11RasterizerState> raster;
  CHECK(device->CreateRasterizerState(&raster_desc, &raster));

  D3D11_DEPTH_STENCIL_DESC state_desc{};
  state_desc.DepthFunc = D3D11_COMPARISON_LESS;
  state_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
  state_desc.StencilReadMask = state_desc.StencilWriteMask = 0xff;
  state_desc.FrontFace = state_desc.BackFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_INCR,
                                                D3D11_COMPARISON_EQUAL};
  ComPtr<ID3D11DepthStencilState> disabled, depth_only, stencil_only;
  CHECK(device->CreateDepthStencilState(&state_desc, &disabled));
  state_desc.DepthEnable = TRUE;
  CHECK(device->CreateDepthStencilState(&state_desc, &depth_only));
  state_desc.DepthEnable = FALSE;
  state_desc.StencilEnable = TRUE;
  CHECK(device->CreateDepthStencilState(&state_desc, &stencil_only));

  struct Texel {
    UINT color;
    float depth;
    UINT stencil;
  };
  using Row = std::array<Texel, kWidth>;

  for (bool defer : {false, true}) {
    auto context = defer ? deferred.Get() : immediate.Get();
    D3D11_TEXTURE2D_DESC desc{kWidth, 1, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0}, D3D11_USAGE_DEFAULT,
                              D3D11_BIND_RENDER_TARGET};
    ComPtr<ID3D11Texture2D> color, color_copy, depth, color_read, depth_read;
    CHECK(device->CreateTexture2D(&desc, nullptr, &color));
    CHECK(device->CreateTexture2D(&desc, nullptr, &color_copy));
    desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    CHECK(device->CreateTexture2D(&desc, nullptr, &depth));
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(device->CreateTexture2D(&desc, nullptr, &depth_read));
    desc.Format = DXGI_FORMAT_R32_UINT;
    CHECK(device->CreateTexture2D(&desc, nullptr, &color_read));
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    CHECK(device->CreateRenderTargetView(color.Get(), nullptr, &rtv));
    CHECK(device->CreateDepthStencilView(depth.Get(), nullptr, &dsv));

    auto begin = [&] {
      context->ClearState();
      context->RSSetState(raster.Get());
      context->VSSetShader(vs.Get(), nullptr, 0);
      context->PSSetShader(ps.Get(), nullptr, 0);
      context->VSSetConstantBuffers(0, 1, constants.GetAddressOf());
      context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      D3D11_VIEWPORT viewport{0, 0, kWidth, 1, 0, 1};
      context->RSSetViewports(1, &viewport);
      context->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get());
    };
    // over columns `first` to `last` - 1
    auto draw = [&](ID3D11DepthStencilState *state, UINT number, float z, LONG first, LONG last) {
      Constants values{z, number};
      context->UpdateSubresource(constants.Get(), 0, nullptr, &values, 0, 0);
      D3D11_RECT scissor{first, 0, last, 1};
      context->RSSetScissorRects(1, &scissor);
      context->OMSetDepthStencilState(state, 7);
      context->Draw(3, 0);
    };
    auto check = [&](const Row &want) {
      if (defer) {
        ComPtr<ID3D11CommandList> commands;
        CHECK(deferred->FinishCommandList(FALSE, &commands));
        immediate->ExecuteCommandList(commands.Get(), FALSE);
      }
      immediate->CopyResource(color_read.Get(), color.Get());
      immediate->CopyResource(depth_read.Get(), depth.Get());
      D3D11_MAPPED_SUBRESOURCE colors{}, depths{};
      CHECK(immediate->Map(color_read.Get(), 0, D3D11_MAP_READ, 0, &colors));
      CHECK(immediate->Map(depth_read.Get(), 0, D3D11_MAP_READ, 0, &depths));
      for (UINT x = 0; x < kWidth; x++) {
        UINT number = static_cast<const UINT *>(colors.pData)[x], word = static_cast<const UINT *>(depths.pData)[x];
        // D24_UNORM_S8_UINT has depth in the low 24 bits. the depths here are within a step of a D24 value
        int off = int(word & 0xffffff) - int(want[x].depth * 0xffffff + .5f);
        expect(number == want[x].color && off >= -1 && off <= 1 && word >> 24 == want[x].stencil,
               "column %u: color %u/%u, depth %#x/%g, stencil %u/%u", x, number, want[x].color, word & 0xffffff,
               want[x].depth, word >> 24, want[x].stencil);
      }
      immediate->Unmap(color_read.Get(), 0);
      immediate->Unmap(depth_read.Get(), 0);
      return 0;
    };

    step("%s: draws that use depth, stencil or neither in turn", defer ? "deferred" : "immediate");
    begin();
    context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, .5f, 7);
    // the pass that takes the clear; what comes after the copy starts without either plane. a staging
    // copy wouldn't do that in a command list
    draw(disabled.Get(), 9, 0, 0, kWidth);
    context->CopyResource(color_copy.Get(), color.Get());
    draw(disabled.Get(), 1, 0, 0, kWidth);
    draw(depth_only.Get(), 2, .25f, 1, kWidth);
    draw(stencil_only.Get(), 3, 0, 2, kWidth);
    draw(depth_only.Get(), 4, .375f, 0, kWidth); // behind what the second draw wrote
    draw(disabled.Get(), 5, 0, 3, kWidth);
    if (check({{{4, .375f, 7}, {2, .25f, 7}, {3, .25f, 8}, {5, .25f, 8}}}))
      return 1;

    step("%s: a clear that no draw tests", defer ? "deferred" : "immediate");
    begin();
    context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 3);
    draw(disabled.Get(), 6, 0, 0, kWidth);
    if (check({{{6, 1, 3}, {6, 1, 3}, {6, 1, 3}, {6, 1, 3}}}))
      return 1;
  }
  return verdict();
}
