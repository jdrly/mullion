// contract: d3d11.metalSpatialUpscale upscales the draw that stretches a game's 3D scene over the swap chain's size and
// no other, keeps an upscaler for each size and format of the scene until the swap chain's size changes, and does
// nothing without a size, which only the option gives it (d3d11_subsample.hpp)
#include "../../src/d3d11/d3d11_subsample.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>

using mullion::StretchDraw;
using mullion::SubsampleScaling;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

// null for one MetalFX did not make
using Upscaler = std::shared_ptr<int>;
using Scaling = SubsampleScaling<Upscaler>;

static StretchDraw
Stretch(uint32_t source_width, uint32_t source_height, uint32_t width, uint32_t height) {
  return {
      .target_width = width,
      .target_height = height,
      .target_samples = 1,
      .viewport_x = 0,
      .viewport_y = 0,
      .viewport_width = float(width),
      .viewport_height = float(height),
      .blended = false,
      .source_width = source_width,
      .source_height = source_height,
      .source_mips = 1,
      .source_samples = 1,
      .source_rendered = true,
  };
}

static bool
Matches(const Scaling &scaling, void (*change)(StretchDraw &)) {
  auto draw = Stretch(2688, 1512, 3840, 2160);
  change(draw);
  return scaling.Matches(draw);
}

static void
Detection() {
  Scaling scaling;
  scaling.Resize(3840, 2160);
  // the scales GW2 renders at, and one whose size is rounded
  EXPECT(scaling.Matches(Stretch(2688, 1512, 3840, 2160)));
  EXPECT(scaling.Matches(Stretch(1920, 1080, 3840, 2160)));
  EXPECT(scaling.Matches(Stretch(960, 540, 3840, 2160)));
  scaling.Resize(3024, 1964);
  EXPECT(scaling.Matches(Stretch(2116, 1374, 3024, 1964)));
  EXPECT(scaling.Matches(Stretch(1512, 982, 3024, 1964)));

  scaling.Resize(3840, 2160);
  // a scene at full size, or larger
  EXPECT(!scaling.Matches(Stretch(3840, 2160, 3840, 2160)));
  EXPECT(!scaling.Matches(Stretch(5120, 2880, 3840, 2160)));
  // smaller on one axis, by different factors, or by more than 4
  EXPECT(!scaling.Matches(Stretch(1920, 2160, 3840, 2160)));
  EXPECT(!scaling.Matches(Stretch(1920, 1200, 3840, 2160)));
  EXPECT(!scaling.Matches(Stretch(256, 256, 3840, 2160)));
  EXPECT(!scaling.Matches(Stretch(959, 540, 3840, 2160)));
  EXPECT(!scaling.Matches(Stretch(0, 0, 3840, 2160)));
  // into a target of another size, as the steps of a bloom are
  EXPECT(!scaling.Matches(Stretch(960, 540, 1920, 1080)));

  EXPECT(Matches(scaling, [](StretchDraw &) {}));
  // what the UI draws
  EXPECT(!Matches(scaling, [](StretchDraw &draw) { draw.blended = true; }));
  EXPECT(!Matches(scaling, [](StretchDraw &draw) { draw.source_rendered = false; }));
  // over a part of the target
  EXPECT(!Matches(scaling, [](StretchDraw &draw) { draw.viewport_x = 1; }));
  EXPECT(!Matches(scaling, [](StretchDraw &draw) { draw.viewport_y = 1; }));
  EXPECT(!Matches(scaling, [](StretchDraw &draw) { draw.viewport_width = 1920; }));
  EXPECT(!Matches(scaling, [](StretchDraw &draw) { draw.viewport_height = 1080; }));
  // what the upscale has no counterpart of
  EXPECT(!Matches(scaling, [](StretchDraw &draw) { draw.source_mips = 2; }));
  EXPECT(!Matches(scaling, [](StretchDraw &draw) { draw.source_samples = 4; }));
  EXPECT(!Matches(scaling, [](StretchDraw &draw) { draw.target_samples = 4; }));
}

static void
Off() {
  // d3d11.metalSpatialUpscale = False: no swap chain gives a size
  Scaling scaling;
  EXPECT(!scaling.Enabled());
  EXPECT(!scaling.Matches(Stretch(2688, 1512, 3840, 2160)));
  EXPECT(!scaling.Matches(Stretch(0, 0, 0, 0)));
}

static void
Cache() {
  Scaling scaling;
  int made = 0;
  uint32_t to_width = 0, to_height = 0;
  auto make = [&](uint32_t width, uint32_t height) {
    to_width = width, to_height = height;
    return std::make_shared<int>(++made);
  };
  scaling.Resize(3840, 2160);
  EXPECT(scaling.Enabled());
  std::weak_ptr<int> first = scaling.Get(2688, 1512, 80, make);
  EXPECT(made == 1 && to_width == 3840 && to_height == 2160);
  EXPECT(scaling.Get(2688, 1512, 80, make) == first.lock() && made == 1);
  // another size or format of the scene, with the first kept
  EXPECT(*scaling.Get(1920, 1080, 80, make) == 2);
  EXPECT(*scaling.Get(2688, 1512, 81, make) == 3);
  EXPECT(*scaling.Get(2688, 1512, 80, make) == 1);

  // the buffers made again at the same size keep them, at another drop them, also with one a queued frame still holds
  scaling.Resize(3840, 2160);
  EXPECT(*scaling.Get(2688, 1512, 80, make) == 1 && made == 3);
  auto queued = scaling.Get(1920, 1080, 80, make);
  scaling.Resize(5120, 2880);
  EXPECT(first.expired() && *queued == 2 && queued.use_count() == 1);
  EXPECT(!scaling.Matches(Stretch(2688, 1512, 3840, 2160)));
  EXPECT(scaling.Matches(Stretch(2560, 1440, 5120, 2880)));
  EXPECT(*scaling.Get(2688, 1512, 80, make) == 4 && to_width == 5120 && to_height == 2880);

  // one MetalFX does not make is asked for once, and again after a resize
  int refused = 0;
  auto refuse = [&](uint32_t, uint32_t) { return refused++, Upscaler(); };
  EXPECT(!scaling.Get(2560, 1440, 80, refuse) && !scaling.Get(2560, 1440, 80, refuse) && refused == 1);
  scaling.Resize(3840, 2160);
  EXPECT(!scaling.Get(2560, 1440, 80, refuse) && refused == 2);

  // a scene whose size keeps changing leaves the newest
  scaling.Resize(4000, 4000);
  made = 0;
  std::vector<std::weak_ptr<int>> all;
  for (uint32_t size = 0; size < 3 * Scaling::kMaxUpscalers; size++)
    all.push_back(scaling.Get(2000 + size, 2000 + size, 80, make));
  size_t kept = 0;
  for (auto &upscaler : all)
    kept += !upscaler.expired();
  EXPECT(kept == Scaling::kMaxUpscalers && !all.back().expired() && all.front().expired());
}

int
main() {
  Detection();
  Off();
  Cache();
  std::printf("ok\n");
}
