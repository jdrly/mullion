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

struct Target {
  Size size = Dimensions(1920, 1080, .75);
};

struct Render {
  std::shared_ptr<Target> main_color_rt;
  uint8_t scene_scale_flags;
  std::shared_ptr<Target> main_depth_rt;
  struct {
    bool attachment = false;
    WMTLoadAction load_action = WMTLoadActionLoad;
  } depth{};
};

static void
ParallelRuns() {
  auto color = std::make_shared<Target>(), depth = std::make_shared<Target>();
  Render world{color, DrawFlags(true, 3), depth}, ui{color, DrawFlags(false, 3), depth};
  Render clear{color, Flags(true, 0), nullptr}, other{std::make_shared<Target>(), Flags(true, 0), nullptr};
  Render depth_clear{nullptr, Flags(false, 1), depth, {true, WMTLoadActionClear}};
  ParallelRun<Target> run{};
  auto candidate = run;
  assert(candidate.Add(&world, false) && !candidate.Add(&ui, false));
  assert(!run.active);
  assert(run.Add(&clear, true) && run.Add(&world, false) && run.Add(&world, false));
  assert(run.active == color && !run.Add(&other, true) && run.active == color);
  assert(run.AddBlit(false) && !run.AddBlit(true));
  assert(!run.Add(&ui, false));
  run.active.reset();
  assert(run.Add(&ui, false) && run.Add(&ui, false) && !run.active);
  assert(!run.AddBlit(true));
  assert(!run.Add(&depth_clear, true));
  run.pending_depth = true;
  assert(run.Add(&ui, false) && !run.Add(&world, false) && !run.Add(&clear, true));
  run = {color, false};
  assert(run.Add(&world, false) && run.Add(&world, false));
  depth_clear.depth.load_action = WMTLoadActionLoad;
  assert(run.Add(&depth_clear, true));
  depth_clear.depth = {false, WMTLoadActionClear};
  assert(run.Add(&depth_clear, true));
}

static void
RecordRectangles() {
  Render pass{std::make_shared<Target>(), DrawFlags(true, 3), nullptr};
  WMTViewport view{-10, 0, 1930, 1100, .1, .9};
  WMTScissorRect rect{1900, 1200, UINT64_MAX, 42};
  auto size = RecordSize(&pass);
  assert(size);
  pass.scene_scale_flags |= kClearsMainColor;
  assert(RecordSize(&pass) == size);
  auto v = size->Viewport(view);
  auto r = size->Scissor(rect);
  assert(v.originX == 0 && v.width == 1440 && v.height == 810 && v.znear == .1 && v.zfar == .9);
  assert(r.x == 1425 && r.y == 810 && r.width == 15 && !r.height);
  v = size->Viewport({4, 8, 320, 256, 1, 0});
  r = size->Scissor({4, 8, 320, 256});
  assert(v.originX == 3 && v.originY == 6 && v.width == 240 && v.height == 192 && v.znear == 1 && !v.zfar);
  assert(r.x == 3 && r.y == 6 && r.width == 240 && r.height == 192);
  assert(size->Scissor({2, 0, 1, 1}).width == 0);
  pass.scene_scale_flags = DrawFlags(false, 3);
  assert(!RecordSize(&pass));
  pass.main_color_rt.reset();
  pass.scene_scale_flags = DrawFlags(true, 3);
  assert(!RecordSize(&pass));
}

int
main() {
  SwitchAndSizes();
  Formats();
  Routing();
  ParallelRuns();
  RecordRectangles();
  std::puts("scene scale passed");
}
