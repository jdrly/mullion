#define COM_NO_WINDOWS_H
#include "../../src/d3d12/d3d12_scene_scale.hpp"
#include "../../src/util/util_switch.hpp"
#include <cassert>
#include <cstdio>

using namespace mullion;
using namespace mullion::scene;

static std::string input;

static void
SwitchAndSizes() {
  sw::Registry registry([](const char *) { return input; });
  sw::Switch<double> scale{"MULLION_SWTOR_SCENE_SCALE", 0, Parse, registry};
  for (auto invalid : {"", "0", "1", "nan", "-.5", "0.499", ".9501", "0.75x", "0.5 ", "0.5e0", "inf"}) {
    input = invalid;
    assert(!scale());
  }
  input = "0.50";
  auto min = Dimensions(1280, 720, scale());
  assert(min.scaled_width == 640 && min.scaled_height == 360);
  assert(min.Matches(1900, 1024, true) && !min.Matches(1900, 1024, false));
  assert(!min.Matches(1900, 720, true) && min.Matches(1280, 720, false));
  input = ".95";
  auto retina = Dimensions(3024, 1964, scale());
  assert(retina.scaled_width == 2872 && retina.scaled_height == 1866);
  assert(Dimensions(1920, 800, .75).Matches(1920, 1024, true));
  assert(!Dimensions(1279, 900, .75).width && !Dimensions(1280, 719, .75).width);
  assert(!Dimensions(1920, 1080, 0).width && !Dimensions(1920, 1080, 1).width);
  assert(!Upscales(1920, 1080, 1920, 1080));
  assert(!Upscales(1920, 1080, 1280, 720));
  assert(Upscales(1920, 1080, 1921, 1080) && Upscales(1920, 1080, 1920, 1081));
}

static void
Formats() {
  assert(IsColorFormat(DXGI_FORMAT_R8G8B8A8_TYPELESS));
  assert(IsColorFormat(DXGI_FORMAT_R8G8B8A8_UNORM));
  assert(IsColorFormat(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));
  assert(!IsColorFormat(DXGI_FORMAT_B8G8R8A8_UNORM));
  assert(!IsColorFormat(DXGI_FORMAT_R32G8X24_TYPELESS));
  assert(IsDepthFormat(DXGI_FORMAT_R32G8X24_TYPELESS));
  assert(IsDepthFormat(DXGI_FORMAT_D32_FLOAT_S8X24_UINT));
  assert(IsDepthFormat(DXGI_FORMAT_D24_UNORM_S8_UINT));
  assert(IsDepthFormat(DXGI_FORMAT_R24G8_TYPELESS));
  assert(!IsDepthFormat(DXGI_FORMAT_D32_FLOAT));
  assert(!IsDepthFormat(DXGI_FORMAT_R8G8B8A8_TYPELESS));
  assert(IsScalerFormat(WMTPixelFormatRGBA8Unorm));
  assert(!IsScalerFormat(WMTPixelFormatRGBA8Unorm_sRGB));
  assert(!IsScalerFormat(WMTPixelFormatRGBA8Uint));
}

static void
Routing() {
  struct Pass {
    bool main_color_rt;
    uint8_t scene_scale_flags;
  };
  Pass world{true, DrawFlags(true, 3)}, color{true, Flags(true, 0)}, depth{true, Flags(false, 1)};
  Pass ui{true, DrawFlags(false, 3)}, stencil{true, Flags(false, 2)}, map{false, DrawFlags(true, 3)};
  assert(!DrawFlags(true, 0) && !DrawFlags(true, 2) && !DrawFlags(false, 3));
  assert(IsScaledScenePass(&color) && IsScaledScenePass(&depth) && IsScaledScenePass(&world));
  assert(!IsScaledScenePass(&ui) && !IsScaledScenePass(&stencil) && !IsScaledScenePass(&map));
  assert(Continues(&world, &depth) && Continues(&ui, &stencil));
  assert(!Continues(&world, &stencil) && !Continues(&ui, &color));
  assert(NeedsUpscale(true, true, false) && NeedsUpscale(true, false, true));
  assert(!NeedsUpscale(false, true, true) && !NeedsUpscale(true, false, false));
}

static void
Replay() {
  WMTViewport views[]{{-10, 0, 1930, 1100, .1, .9}, {4, 8, 320, 256, 1, 0}};
  WMTScissorRect rects[]{{4, 8, 320, 256}, {1900, 1200, UINT64_MAX, 42}};
  wmtcmd_render_nop head{};
  head.type = WMTRenderCommandNop;
  wmtcmd_render_setviewports view{};
  view.type = WMTRenderCommandSetViewports;
  wmtcmd_render_setscissorrects rect{};
  rect.type = WMTRenderCommandSetScissorRects;
  wmtcmd_render_draw draw{};
  draw.type = WMTRenderCommandDraw;
  head.next.set(&view);
  view.viewports.set(views);
  view.viewport_count = 2;
  view.next.set(&rect);
  rect.scissor_rects.set(rects);
  rect.rect_count = 2;
  rect.next.set(&draw);
  draw.vertex_count = 17;
  uint16_t sizes[]{sizeof(view), sizeof(rect), sizeof(draw)};
  struct Probe {
    void encodeCommands(const wmtcmd_render_nop *head) {
      auto v = static_cast<wmtcmd_render_setviewports *>(head->next.ptr);
      auto r = static_cast<wmtcmd_render_setscissorrects *>(v->next.ptr);
      auto views = static_cast<WMTViewport *>(v->viewports.ptr);
      auto rects = static_cast<WMTScissorRect *>(r->scissor_rects.ptr);
      assert(views[0].originX == 0 && views[0].width == 1440 && views[0].height == 810);
      assert(views[0].znear == .1 && views[0].zfar == .9 && views[1].znear == 1);
      assert(views[1].originX == 3 && views[1].originY == 6 && views[1].height == 192);
      assert(rects[0].x == 3 && rects[0].y == 6 && rects[0].width == 240 && rects[0].height == 192);
      assert(rects[1].x == 1425 && rects[1].y == 810 && rects[1].width == 15 && !rects[1].height);
      assert(static_cast<wmtcmd_render_draw *>(r->next.ptr)->vertex_count == 17);
    }
  } probe;
  for (int i = 0; i < 2; ++i) {
    EncodeScaledCommands(probe, Dimensions(1920, 1080, .75), head, sizes);
    assert(head.next.ptr == &view && view.next.ptr == &rect && rect.next.ptr == &draw);
    assert(view.viewports.ptr == views && rect.scissor_rects.ptr == rects);
    assert(views[0].originX == -10 && views[1].height == 256 && rects[1].width == UINT64_MAX);
  }
}

int
main() {
  SwitchAndSizes();
  Formats();
  Routing();
  Replay();
  std::puts("scene scale passed");
}
