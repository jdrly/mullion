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
  assert(!IsColorFormat(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));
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
  auto full = Dimensions(3840, 2075, .5);
  assert(AcceptsColorCandidate(false, {}, 1280, 720));
  assert(!AcceptsColorCandidate(false, {}, 1279, 720));
  assert(AcceptsColorCandidate(true, full, 3840, 2075));
  assert(!AcceptsColorCandidate(true, full, 1280, 720));
  assert(!AcceptsColorCandidate(true, full, 2048, 2048));
  auto small = Dimensions(1280, 720, .5);
  assert(AcceptsColorCandidate(true, small, 1280, 720));
  assert(!AcceptsColorCandidate(true, small, 1900, 1024));
  assert(!AcceptsColorCandidate(true, {}, 1920, 1080));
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

struct Pass {
  enum Kind { Null, Render, Clear, Blit, Predicate } kind = Render;
  Pass *next = nullptr;
  const char *name = "";
  std::shared_ptr<Target> main_color_rt;
  uint8_t scene_scale_flags = 0;
  std::shared_ptr<Target> main_depth_rt;
  struct {
    bool attachment = false;
    WMTLoadAction load_action = WMTLoadActionLoad;
  } depth{};
  bool reads_main_color = false;
  bool omitted = false;
  bool stamps = false;
  uint64_t commands = 100;
  const uint32_t *predicate_skips = nullptr;
  Pass *predicate_end = nullptr;
};

static void
Link(std::vector<Pass> &list) {
  for (size_t i = 0; i + 1 < list.size(); i++)
    list[i].next = &list[i + 1];
  if (!list.empty())
    list.back().next = nullptr;
}

static std::pair<Pass *, Pass *>
ListEnds(Pass *head) {
  Pass *first = nullptr, *last = nullptr;
  for (auto p = head; p; p = p->next)
    if (p->kind != Pass::Null) {
      if (!first)
        first = p;
      last = p;
    }
  return {first, last};
}

struct Trace {
  std::vector<std::string> events;
  std::vector<std::vector<std::string>> parallel_batches;
  std::vector<std::vector<char>> parallel_kept;
  std::vector<std::vector<std::shared_ptr<Target>>> parallel_retained;
  unsigned upscales = 0;
  unsigned depth_folded = 0;
  unsigned settles = 0;
  bool open = false;
  bool unresolved = false;

  void
  Run(const std::vector<Pass *> &recorded, const std::vector<std::pair<Pass *, Pass *>> &ends,
      const std::vector<char> &joins, bool parallel, bool split_passes, uint64_t min_commands,
      std::shared_ptr<Target> &active, std::shared_ptr<Target> &pending_depth) {
    const uint32_t *decided = nullptr;
    auto is_parallel = [](const Pass *p, ParallelRun<Target> &run) {
      if (p->stamps)
        return false;
      switch (p->kind) {
      case Pass::Null:
        return true;
      case Pass::Blit:
        return run.AddBlit(p->reads_main_color);
      case Pass::Clear:
      case Pass::Render:
        return !p->omitted && run.Add(p, p->kind == Pass::Clear);
      default:
        return false;
      }
    };
    bool ok = SchedulePasses(
        recorded, ends, joins, parallel, split_passes, min_commands, active,
        [&] { return !unresolved; },
        [&] { return !!pending_depth; },
        is_parallel,
        [](const Pass *p) { return p->kind == Pass::Render; },
        [](const Pass *p) { return p->commands; },
        [&](const std::vector<std::pair<Pass *, uint64_t>> &passes, const std::vector<char> &kept, uint64_t) {
          assert(!open);
          std::vector<std::string> batch;
          std::vector<std::shared_ptr<Target>> retained;
          bool batch_open = false;
          for (size_t k = 0; k < passes.size(); k++) {
            auto p = passes[k].first;
            if (p->kind == Pass::Render) {
              batch_open = kept[k] != 0;
            }
            if ((p->kind == Pass::Render || p->kind == Pass::Clear) && IsScaledScenePass(p)) {
              KeepTarget(retained, p->main_color_rt);
              KeepTarget(retained, p->main_depth_rt);
            }
            batch.push_back(p->name);
            events.push_back(std::string("P:") + p->name);
          }
          assert(!batch_open);
          parallel_batches.push_back(std::move(batch));
          parallel_kept.push_back(kept);
          parallel_retained.push_back(std::move(retained));
          return true;
        },
        [&](size_t, Pass *current, const Pass *kept, std::span<Pass *const>, const Pass *stop, bool single,
            Pass *&after) {
          while (current && current != stop) {
            bool render = current->kind == Pass::Render || current->kind == Pass::Clear;
            bool scaled = render && IsScaledScenePass(current);
            bool native = render && current->main_color_rt && (!scaled || current->main_color_rt != active);
            bool reads = current->kind == Pass::Blit && current->reads_main_color;
            if (NeedsUpscale(!!active, native, reads)) {
              assert(!open);
              upscales++;
              events.push_back("UPSCALE");
              active.reset();
            }
            if (scaled)
              active = current->main_color_rt;
            if (render && SetsPendingDepth(current, current->kind == Pass::Clear, scaled))
              pending_depth = current->main_depth_rt;
            if (scaled && pending_depth && pending_depth == current->main_depth_rt && current->depth.attachment) {
              depth_folded++;
              pending_depth.reset();
            }
            if (current->kind == Pass::Render) {
              open = (current == kept && !unresolved);
            } else if (current->kind == Pass::Predicate) {
              if (std::exchange(decided, current->predicate_skips) != current->predicate_skips)
                settles++;
              if (current->predicate_skips && *current->predicate_skips)
                current = current->predicate_end;
            }
            events.push_back(std::string("S:") + current->name);
            current = current->next;
            if (single)
              break;
          }
          after = current;
          return true;
        }
    );
    assert(ok && !open);
  }
};

static void
PassLevelSplitting() {
  auto color = std::make_shared<Target>(), depth = std::make_shared<Target>();
  auto other = std::make_shared<Target>();

  {
    std::vector<std::shared_ptr<Target>> kept;
    KeepTarget(kept, color);
    KeepTarget(kept, depth);
    KeepTarget(kept, color);
    KeepTarget(kept, depth);
    KeepTarget(kept, std::shared_ptr<Target>{});
    assert(kept.size() == 2 && kept[0] == color && kept[1] == depth);
  }

  {
    std::vector<Pass> list = {
        {Pass::Render, nullptr, "shadow", nullptr, 0, nullptr, {}, false, false, false, 100},
        {Pass::Render, nullptr, "world1", color, DrawFlags(true, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 200},
        {Pass::Render, nullptr, "world2", color, DrawFlags(true, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 200},
        {Pass::Render, nullptr, "world3", color, DrawFlags(true, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 200},
        {Pass::Render, nullptr, "ui1", color, DrawFlags(false, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 100},
        {Pass::Render, nullptr, "ui2", color, DrawFlags(false, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 200},
        {Pass::Render, nullptr, "ui3", color, DrawFlags(false, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 200},
    };
    Link(list);
    std::vector<Pass *> recorded = {&list[0]};
    std::vector<std::pair<Pass *, Pass *>> ends = {ListEnds(&list[0])};
    std::vector<char> joins = {0};
    std::shared_ptr<Target> active, pending_depth;
    Trace trace;
    trace.Run(recorded, ends, joins, true, true, 300, active, pending_depth);
    assert(trace.upscales == 1);
    assert(!active && !pending_depth);
    assert(trace.parallel_batches.size() == 2);
    assert((trace.parallel_batches[0] == std::vector<std::string>{"shadow", "world1", "world2", "world3"}));
    assert((trace.parallel_batches[1] == std::vector<std::string>{"ui2", "ui3"}));
    assert(trace.parallel_retained[0].size() == 2 && trace.parallel_retained[0][0] == color &&
           trace.parallel_retained[0][1] == depth);
    assert(trace.parallel_retained[1].empty());
    assert((trace.events == std::vector<std::string>{"P:shadow", "P:world1", "P:world2", "P:world3",
                                                     "UPSCALE", "S:ui1", "P:ui2", "P:ui3"}));
  }

  {
    std::vector<Pass> list0 = {
        {Pass::Render, nullptr, "w1", color, DrawFlags(true, 3), depth, {}, false, false, false, 200},
        {Pass::Render, nullptr, "w2", color, DrawFlags(true, 3), depth, {}, false, false, false, 200},
    };
    std::vector<Pass> list1 = {
        {Pass::Render, nullptr, "w3", color, DrawFlags(true, 3), depth, {}, false, false, false, 200},
        {Pass::Render, nullptr, "ui1", color, DrawFlags(false, 3), depth, {}, false, false, false, 100},
        {Pass::Render, nullptr, "ui2", color, DrawFlags(false, 3), depth, {}, false, false, false, 200},
    };
    std::vector<Pass> list2 = {
        {Pass::Render, nullptr, "ui3", color, DrawFlags(false, 3), depth, {}, false, false, false, 200},
        {Pass::Render, nullptr, "ui4", color, DrawFlags(false, 3), depth, {}, false, false, false, 200},
    };
    std::vector<Pass> list3 = {
        {Pass::Null, nullptr, "null3", nullptr, 0, nullptr, {}, false, false, false, 1},
        {Pass::Render, nullptr, "omitted", color, DrawFlags(false, 3), depth, {}, false, true, false, 50},
    };
    Link(list0);
    Link(list1);
    Link(list2);
    Link(list3);
    std::vector<Pass *> recorded = {&list0[0], &list1[0], &list2[0], &list3[0]};
    std::vector<std::pair<Pass *, Pass *>> ends = {ListEnds(&list0[0]), ListEnds(&list1[0]),
                                                   ListEnds(&list2[0]), ListEnds(&list3[0])};
    std::vector<char> joins = {0, 1, 1, 1};
    std::shared_ptr<Target> active, pending_depth;
    Trace trace;
    trace.Run(recorded, ends, joins, true, true, 300, active, pending_depth);
    assert(trace.upscales == 1);
    assert(trace.parallel_batches.size() == 2);
    assert((trace.parallel_batches[0] == std::vector<std::string>{"w1", "w2", "w3"}));
    assert((trace.parallel_kept[0] == std::vector<char>{0, 1, 0}));
    assert((trace.parallel_batches[1] == std::vector<std::string>{"ui2", "ui3", "ui4", "null3"}));
    assert((trace.parallel_kept[1] == std::vector<char>{1, 0, 0, 0}));
    assert(trace.events.back() == "S:omitted");
  }

  {
    std::vector<Pass> list = {
        {Pass::Render, nullptr, "world1", color, DrawFlags(true, 3), depth, {}, false, false, false, 200},
        {Pass::Render, nullptr, "world2", color, DrawFlags(true, 3), depth, {}, false, false, false, 200},
        {Pass::Blit, nullptr, "copy_swap", nullptr, 0, nullptr, {}, true, false, false, 10},
        {Pass::Blit, nullptr, "post1", nullptr, 0, nullptr, {}, false, false, false, 200},
        {Pass::Blit, nullptr, "post2", nullptr, 0, nullptr, {}, false, false, false, 200},
    };
    Link(list);
    std::vector<Pass *> recorded = {&list[0]};
    std::vector<std::pair<Pass *, Pass *>> ends = {ListEnds(&list[0])};
    std::vector<char> joins = {0};
    std::shared_ptr<Target> active, pending_depth;
    Trace trace;
    trace.Run(recorded, ends, joins, true, true, 300, active, pending_depth);
    assert(trace.upscales == 1 && !active);
    assert(trace.parallel_batches.size() == 2);
    assert((trace.parallel_batches[0] == std::vector<std::string>{"world1", "world2"}));
    assert((trace.parallel_batches[1] == std::vector<std::string>{"post1", "post2"}));
    assert((trace.events == std::vector<std::string>{"P:world1", "P:world2", "UPSCALE", "S:copy_swap",
                                                     "P:post1", "P:post2"}));
  }

  {
    std::vector<Pass> list = {
        {Pass::Render, nullptr, "shadow1", nullptr, 0, nullptr, {}, false, false, false, 200},
        {Pass::Render, nullptr, "shadow2", nullptr, 0, nullptr, {}, false, false, false, 200},
        {Pass::Clear, nullptr, "dclear", nullptr, Flags(false, 1), depth, {true, WMTLoadActionClear}, false, false, false, 10},
        {Pass::Render, nullptr, "world1", color, DrawFlags(true, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 200},
        {Pass::Render, nullptr, "world2", color, DrawFlags(true, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 200},
        {Pass::Render, nullptr, "world3", color, DrawFlags(true, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 200},
        {Pass::Render, nullptr, "ui1", color, DrawFlags(false, 3), depth, {true, WMTLoadActionLoad}, false, false, false, 50},
    };
    Link(list);
    std::vector<Pass *> recorded = {&list[0]};
    std::vector<std::pair<Pass *, Pass *>> ends = {ListEnds(&list[0])};
    std::vector<char> joins = {0};
    std::shared_ptr<Target> active, pending_depth;
    Trace trace;
    trace.Run(recorded, ends, joins, true, true, 300, active, pending_depth);
    assert(trace.upscales == 1 && trace.depth_folded == 1 && !active && !pending_depth);
    assert(trace.parallel_batches.size() == 2);
    assert((trace.parallel_batches[0] == std::vector<std::string>{"shadow1", "shadow2"}));
    assert((trace.parallel_batches[1] == std::vector<std::string>{"world2", "world3"}));
    assert((trace.events == std::vector<std::string>{"P:shadow1", "P:shadow2", "S:dclear", "S:world1",
                                                     "P:world2", "P:world3", "UPSCALE", "S:ui1"}));
  }

  {
    std::vector<Pass> list0 = {
        {Pass::Render, nullptr, "w_small", color, DrawFlags(true, 3), depth, {}, false, false, false, 50},
        {Pass::Render, nullptr, "w_other1", other, DrawFlags(true, 3), depth, {}, false, false, false, 200},
        {Pass::Render, nullptr, "w_other2", other, DrawFlags(true, 3), depth, {}, false, false, false, 200},
        {Pass::Render, nullptr, "w_other3", other, DrawFlags(true, 3), depth, {}, false, false, false, 200},
    };
    uint32_t skip_flag = 1;
    std::vector<Pass> list1 = {
        {Pass::Predicate, nullptr, "pred1", nullptr, 0, nullptr, {}, false, false, false, 1, &skip_flag, nullptr},
        {Pass::Render, nullptr, "skipped1", other, DrawFlags(false, 3), depth, {}, false, false, false, 200},
        {Pass::Predicate, nullptr, "pred2", nullptr, 0, nullptr, {}, false, false, false, 1, &skip_flag, nullptr},
        {Pass::Render, nullptr, "skipped2", other, DrawFlags(false, 3), depth, {}, false, false, false, 200},
        {Pass::Render, nullptr, "after_pred", other, DrawFlags(false, 3), depth, {}, false, false, false, 50},
    };
    Link(list0);
    Link(list1);
    list1[0].predicate_end = &list1[1];
    list1[2].predicate_end = &list1[3];
    std::vector<Pass *> recorded = {nullptr, &list0[0], nullptr, &list1[0]};
    std::vector<std::pair<Pass *, Pass *>> ends = {{nullptr, nullptr}, ListEnds(&list0[0]),
                                                   {nullptr, nullptr}, ListEnds(&list1[0])};
    std::vector<char> joins = {0, 0, 0, 0};
    std::shared_ptr<Target> active, pending_depth;
    Trace trace;
    trace.Run(recorded, ends, joins, true, true, 300, active, pending_depth);
    assert(trace.upscales == 2 && trace.settles == 1 && !active);
    assert(trace.parallel_batches.size() == 1);
    assert((trace.parallel_batches[0] == std::vector<std::string>{"w_other2", "w_other3"}));
    assert((trace.events == std::vector<std::string>{"S:w_small", "UPSCALE", "S:w_other1",
                                                     "P:w_other2", "P:w_other3", "S:skipped1", "S:skipped2",
                                                     "UPSCALE", "S:after_pred"}));
  }

  {
    std::vector<Pass> list = {
        {Pass::Render, nullptr, "r1", nullptr, 0, nullptr, {}, false, false, false, 200},
        {Pass::Render, nullptr, "r2", nullptr, 0, nullptr, {}, false, false, false, 200},
        {Pass::Render, nullptr, "stamped", nullptr, 0, nullptr, {}, false, false, true, 50},
        {Pass::Render, nullptr, "r3", nullptr, 0, nullptr, {}, false, false, false, 200},
        {Pass::Render, nullptr, "r4", nullptr, 0, nullptr, {}, false, false, false, 200},
    };
    Link(list);
    std::vector<Pass *> recorded = {&list[0]};
    std::vector<std::pair<Pass *, Pass *>> ends = {ListEnds(&list[0])};
    std::vector<char> joins = {0};
    std::shared_ptr<Target> active, pending_depth;
    Trace trace;
    trace.Run(recorded, ends, joins, true, false, 300, active, pending_depth);
    assert(trace.parallel_batches.empty());
    assert((trace.events == std::vector<std::string>{"S:r1", "S:r2", "S:stamped", "S:r3", "S:r4"}));
  }

  {
    std::vector<Pass> list = {
        {Pass::Render, nullptr, "w1", color, DrawFlags(true, 3), depth, {}, false, false, false, 500},
        {Pass::Render, nullptr, "w2", color, DrawFlags(true, 3), depth, {}, false, false, false, 500},
        {Pass::Render, nullptr, "ui1", color, DrawFlags(false, 3), depth, {}, false, false, false, 500},
    };
    Link(list);
    std::vector<Pass *> recorded = {&list[0]};
    std::vector<std::pair<Pass *, Pass *>> ends = {ListEnds(&list[0])};
    std::vector<char> joins = {0};
    std::shared_ptr<Target> active, pending_depth;
    Trace trace;
    trace.Run(recorded, ends, joins, false, true, 300, active, pending_depth);
    assert(trace.parallel_batches.empty() && trace.upscales == 1 && !active);
    assert((trace.events == std::vector<std::string>{"S:w1", "S:w2", "UPSCALE", "S:ui1"}));
  }
}

int
main() {
  SwitchAndSizes();
  Formats();
  Routing();
  ParallelRuns();
  RecordRectangles();
  PassLevelSplitting();
  std::puts("scene scale passed");
}
