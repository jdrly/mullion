// MULLION_ELIDE_UNUSED_DS and MULLION_ELIDE_UNUSED_STENCIL: which planes a pass uses, which it leaves out or discards,
// and that nothing a command could read changes by it (d3d11_gw2_ds.hpp).
// g++ -std=c++20 -Wall -Wextra -pthread -Isrc/d3d11 tests/gw2/elide_ds_test.cpp -o /tmp/t && /tmp/t
#include "check.hpp"
#include "d3d11_gw2_ds.hpp"

#include <random>
#include <thread>

using namespace mullion;
using ds::kDepth, ds::kStencil, ds::kPlanes;

namespace {

// D3D11_DEPTH_STENCIL_DESC
struct Face {
  int StencilFailOp = 1, StencilDepthFailOp = 1, StencilPassOp = 1, StencilFunc = 8;
};
struct Desc {
  int DepthEnable = 0, DepthWriteMask = 0, DepthFunc = 8, StencilEnable = 0;
  uint8_t StencilReadMask = 0xff, StencilWriteMask = 0xff;
  Face FrontFace, BackFace;
};

bool
Passes(int func, uint32_t left, uint32_t right) {
  switch (func) {
  case 1: return false;
  case 2: return left < right;
  case 3: return left == right;
  case 4: return left <= right;
  case 5: return left > right;
  case 6: return left != right;
  case 7: return left >= right;
  default: return true;
  }
}

uint8_t
Apply(int op, uint8_t stored, uint8_t ref) {
  switch (op) {
  case 2: return 0;
  case 3: return ref;
  case 4: return stored == 255 ? 255 : stored + 1;
  case 5: return stored ? stored - 1 : 0;
  case 6: return ~stored;
  case 7: return stored + 1;
  case 8: return stored - 1;
  default: return stored;
  }
}

// a plane called unused passes every sample and keeps every value (D3D11.3 17.12)
void
UnusedPlanesDoNothing() {
  unsigned unused = 0;
  for (int func = 1; func <= 8; func++)
    for (int fail = 1; fail <= 8; fail++)
      for (int depth_fail = 1; depth_fail <= 8; depth_fail++)
        for (int pass = 1; pass <= 8; pass++)
          for (int write_mask : {0, 1, 0xff})
            for (bool back : {false, true}) {
              Desc desc;
              desc.StencilEnable = 1;
              desc.StencilWriteMask = write_mask;
              (back ? desc.BackFace : desc.FrontFace) = {fail, depth_fail, pass, func};
              if (ds::PlanesUsed(desc) & kStencil)
                continue;
              unused++;
              for (int ref : {0, 1, 0x80, 0xff})
                for (int stored : {0, 1, 0x80, 0xff}) {
                  CHECK(Passes(func, ref, stored));
                  for (int op : {depth_fail, pass})
                    CHECK(((stored & ~write_mask) | (Apply(op, stored, ref) & write_mask)) == stored);
                }
            }
  // the test always passes and either nothing is written (8^3 operations) or all three keep (2 masks), for each face
  CHECK(unused == 2 * (512 + 2));

  for (int enable : {0, 1})
    for (int func = 1; func <= 8; func++)
      for (int write : {0, 1}) {
        Desc desc;
        desc.DepthEnable = enable;
        desc.DepthFunc = func;
        desc.DepthWriteMask = write;
        CHECK(ds::PlanesUsed(desc) == (enable && (func != 8 || write) ? kDepth : 0u));
      }
  // depth off with stencil on, and the other way around
  Desc desc;
  desc.StencilEnable = 1;
  desc.FrontFace.StencilPassOp = 3;
  CHECK(ds::PlanesUsed(desc) == kStencil);
  desc.StencilEnable = 0;
  desc.DepthEnable = 1;
  desc.DepthFunc = 2;
  CHECK(ds::PlanesUsed(desc) == kDepth);
}

struct Pipeline {
  int id;
};
struct State {
  int id;
};
using Group = ds::PassGroup<Pipeline, State>;
using Tracker = ds::PassTracker<Group>;

constexpr ds::Switches kOff{}, kDs{true, false}, kStencilOnly{false, true}, kBoth{true, true};
constexpr ds::Target kCombined{kPlanes, 0, true, true}, kDepthOnly{kDepth, 0, true, false};

Group
Make(ds::Target target, uint32_t used, uint32_t cleared = 0, uint32_t dead = 0) {
  Group group;
  group.target = target;
  group.used = used;
  group.cleared = cleared;
  group.dead = dead;
  return group;
}

void
Decides() {
  CHECK(Make(kCombined, 0).Omits(kOff) == 0);
  CHECK(Make(kCombined, 0).Omits(kDs) == kPlanes);
  CHECK(Make(kCombined, 0).Omits(kStencilOnly) == kStencil);
  CHECK(Make(kCombined, kDepth).Omits(kDs) == 0);
  CHECK(Make(kCombined, kDepth).Omits(kBoth) == kStencil);
  CHECK(Make(kCombined, kStencil).Omits(kBoth) == 0);
  CHECK(Make(kCombined, kPlanes).Omits(kBoth) == 0);
  CHECK(Make(kDepthOnly, 0).Omits(kBoth) == kDepth);
  CHECK(Make(kDepthOnly, 0).Omits(kStencilOnly) == 0);
  // without a color target a pass needs its depth stencil one, but not its stencil
  ds::Target no_color = kCombined;
  no_color.has_color = false;
  CHECK(Make(no_color, 0).Omits(kDs) == 0);
  CHECK(Make(no_color, kDepth).Omits(kBoth) == kStencil);
  // a plane a clear fills keeps its attachment, which the clear is made part of
  CHECK(Make(kCombined, 0, kPlanes).Omits(kBoth) == 0);
  CHECK(Make(kCombined, 0, kStencil).Omits(kBoth) == 0);
  CHECK(Make(kCombined, kDepth, kDepth).Omits(kBoth) == kStencil);
  // and no target at all has nothing to leave out
  CHECK(Make({0, 0, true, false}, 0).Omits(kBoth) == 0);

  // unused alone is no reason to discard: something may read the plane later
  CHECK(Make(kCombined, 0).Discards(kBoth) == 0);
  CHECK(Make(kCombined, 0, 0, kPlanes).Discards(kOff) == 0);
  CHECK(Make(kCombined, 0, 0, kPlanes).Discards(kBoth) == kPlanes);
  CHECK(Make(kCombined, 0, 0, kPlanes).Discards(kStencilOnly) == kStencil);
  CHECK(Make(kCombined, kDepth, 0, kPlanes).Discards(kBoth) == kStencil);
  CHECK(Make(kCombined, 0, kDepth, kPlanes).Discards(kBoth) == kStencil);
  CHECK(Make(kCombined, 0, 0, kDepth).Discards(kBoth) == kDepth);
  ds::Target readonly = kCombined;
  readonly.readonly = kDepth;
  CHECK(Make(readonly, 0, 0, kPlanes).Discards(kBoth) == 0);
  auto merged = Make(kCombined, 0, 0, kPlanes);
  merged.passes = 2;
  CHECK(merged.Discards(kBoth) == 0);
}

void
RecordsObjects() {
  std::array<Pipeline, Group::kMaxObjects + 1> pipelines{};
  State state{};
  Group group = Make(kCombined, 0);
  for (int repeat = 0; repeat < 2; repeat++)
    for (size_t i = 0; i < Group::kMaxObjects; i++)
      group.Add(kBoth, &pipelines[i], &state);
  group.Add(kBoth, nullptr, &state);
  CHECK(group.pipelines.size() == Group::kMaxObjects && group.states.size() == 1 && group.Omits(kBoth) == kPlanes);
  // one more than is kept: the passes run as they are, rather than with a pipeline nothing replaces
  group.Add(kBoth, &pipelines.back(), &state);
  CHECK(group.Omits(kBoth) == 0);

  Group used = Make(kCombined, kPlanes);
  used.Add(kBoth, &pipelines[0], &state);
  CHECK(used.pipelines.empty() && used.states.empty());
}

void
ReplacesAllOrNothing() {
  auto replace = [](std::vector<std::pair<bool, uint64_t>> commands, bool known) {
    ds::HandleMap pipelines, states;
    pipelines.Add(10, 110);
    pipelines.Add(11, 111);
    states.Add(10, 210);
    auto before = commands;
    CHECK(ds::ReplaceHandles(pipelines, states, [&](auto &&visit) {
      for (auto &[pipeline, handle] : commands)
        visit(pipeline, handle);
    }) == known);
    for (size_t i = 0; i < commands.size(); i++)
      CHECK(commands[i].second == before[i].second + (known ? before[i].first ? 100 : 200 : 0));
  };
  replace({}, true);
  replace({{true, 10}, {false, 10}, {true, 11}, {true, 10}}, true);
  // a tile barrier's pipeline, one bound for statistics, and none
  replace({{true, 10}, {false, 10}, {true, 12}}, false);
  replace({{true, 10}, {false, 11}}, false);
  replace({{true, 0}}, false);
}

ds::Signature
Targets(uint64_t color, uint64_t depth) {
  static const int textures[8] = {};
  ds::Signature signature;
  signature.colors[0] = {&textures[color], 0, 0};
  signature.color_count = 1;
  signature.depth_stencil = {&textures[depth], 0, 0};
  return signature;
}

void
Tracks() {
  auto targets = Targets(0, 1);
  auto texture = targets.depth_stencil.texture;
  // passes in a row on the same targets are one group, in one chunk
  Tracker tracker;
  tracker.Begin(targets, kCombined, 1);
  auto first = tracker.End();
  CHECK(!tracker.Open() && !tracker.End());
  tracker.Begin(targets, kCombined, 1);
  CHECK(tracker.Open() == first.get() && first->passes == 2);
  tracker.End();
  tracker.Begin(targets, kCombined, 2);
  CHECK(tracker.Open() != first.get());
  tracker.End();
  tracker.Begin(Targets(2, 1), kCombined, 2);
  CHECK(tracker.Open()->passes == 1);

  // nor are passes that differ only in what their view of the depth stencil lets them write
  auto readonly = targets;
  readonly.dsv_readonly = kDepth;
  ds::Target readonly_target = kCombined;
  readonly_target.readonly = kDepth;
  Tracker views;
  views.Begin(targets, kCombined, 1);
  auto writes = views.End();
  views.Begin(readonly, readonly_target, 1);
  auto reads = views.End();
  views.Begin(targets, kCombined, 1);
  CHECK(writes != reads && views.Open() != reads.get() && writes->passes == 1 && reads->passes == 1);
  CHECK(!writes->target.readonly && reads->target.readonly == kDepth);

  // a clear right after the pass, on its view, drops what the pass leaves
  auto dead = [&](auto &&between, uint64_t view, uint64_t seq) {
    Tracker tracker;
    tracker.Begin(targets, kCombined, 1);
    auto group = tracker.End();
    between(tracker);
    tracker.Clear(texture, view, kStencil, seq);
    return group->dead;
  };
  auto nothing = [](Tracker &) {};
  CHECK(dead(nothing, 0, 1) == kStencil);
  CHECK(dead(nothing, 1, 1) == 0);
  CHECK(dead(nothing, 0, 2) == 0);
  CHECK(dead([](Tracker &tracker) { tracker.Interrupt(); }, 0, 1) == 0);
  CHECK(dead([](Tracker &tracker) {
          tracker.Begin(Targets(2, 3), kCombined, 1);
          tracker.End();
        }, 0, 1) == 0);

  // a pass after the clear is another group, whose planes the clear fills
  Tracker cleared;
  cleared.Begin(targets, kCombined, 1);
  auto before = cleared.End();
  cleared.Clear(texture, 0, kDepth, 1);
  cleared.Clear(texture, 0, kStencil, 1);
  cleared.Begin(targets, kCombined, 1);
  CHECK(cleared.Open() != before.get() && cleared.Open()->cleared == kPlanes && before->dead == kPlanes);
  cleared.End();
  cleared.Begin(Targets(4, 1), kCombined, 1);
  CHECK(!cleared.Open()->cleared);
}

// random command streams, run as they are and as decided: whatever a draw or a copy reads is the same
void
ChangesNothingRead() {
  std::mt19937 random(575);
  unsigned omissions = 0, discards = 0;
  for (unsigned run = 0; run < 60000; run++) {
    const ds::Switches switches{random() % 4 != 0, random() % 4 != 0};
    struct Pass {
      std::shared_ptr<Group> group;
      unsigned depth;
      std::vector<uint32_t> draws; // the planes each uses
    };
    struct Command {
      enum Kind { RunPass, Clear, Read } kind;
      Pass pass;
      unsigned depth = 0;
      uint32_t planes = 0;
    };
    std::vector<Command> commands;
    Tracker tracker;
    uint64_t seq = 1;
    bool in_pass = false;
    Command open{Command::RunPass, {}};
    // MTLD3D11DeviceContextImplBase::InvalidateCurrentPass
    auto invalidate = [&](bool reads_targets) {
      if (std::exchange(in_pass, false)) {
        open.pass.group = tracker.End();
        commands.push_back(std::exchange(open, {Command::RunPass, {}}));
      }
      if (reads_targets)
        tracker.Interrupt();
    };
    unsigned color = 0, depth = 0;
    for (unsigned step = 0; step < 14; step++) {
      switch (random() % 8) {
      case 0:
        color = random() % 2;
        depth = random() % 2;
        invalidate(false);
        break;
      case 1:
      case 2: {
        unsigned target = random() % 4 ? depth : random() % 2;
        uint32_t planes = 1 + random() % 3;
        invalidate(false);
        tracker.Clear(Targets(0, 2 + target).depth_stencil.texture, 0, planes, seq);
        commands.push_back({Command::Clear, {}, target, planes});
        break;
      }
      case 3:
        invalidate(true);
        commands.push_back({Command::Read, {}, unsigned(random() % 2), kPlanes});
        break;
      case 4:
        invalidate(true);
        seq += random() % 2;
        break;
      default:
        if (!in_pass) {
          invalidate(true);
          tracker.Begin(Targets(color, 2 + depth), kCombined, seq);
          open.pass.depth = depth;
          in_pass = true;
        }
        uint32_t used = random() % 3 ? 0 : random() % 4;
        tracker.Open()->used |= used;
        open.pass.draws.push_back(used);
      }
    }
    invalidate(true);

    auto execute = [&](bool elides) {
      uint64_t planes[2][2] = {{1, 2}, {3, 4}}, next = 100;
      std::vector<uint64_t> read;
      for (auto &command : commands) {
        auto &stored = planes[command.kind == Command::RunPass ? command.pass.depth : command.depth];
        for (int plane = 0; plane < 2; plane++) {
          uint32_t bit = 1u << plane;
          if (command.kind == Command::Clear && (command.planes & bit)) {
            stored[plane] = 50;
          } else if (command.kind == Command::Read) {
            read.push_back(stored[plane]);
          } else if (command.kind == Command::RunPass) {
            auto &group = *command.pass.group;
            uint32_t omitted = elides ? group.Omits(switches) : 0;
            uint32_t discarded = elides ? group.Discards(switches) & ~omitted : 0;
            omissions += plane == 0 && omitted;
            discards += plane == 0 && discarded;
            constexpr uint64_t kGarbage = ~0ull;
            uint64_t tile = (omitted | discarded) & bit ? kGarbage : stored[plane];
            for (auto used : command.pass.draws) {
              uint64_t value = next++;
              if (used & bit) {
                read.push_back(tile);
                tile = value;
              }
            }
            if (!(omitted & bit))
              stored[plane] = discarded & bit ? kGarbage : tile;
          }
        }
      }
      for (auto &depth : planes)
        read.insert(read.end(), depth, depth + 2);
      return read;
    };
    CHECK(execute(true) == execute(false));
  }
  CHECK(omissions > 1000 && discards > 1000);
}

// #418: threads that miss a variant at once all get the one the cache makes, complete
void
SharesVariants() {
  for (int run = 0; run < 200; run++) {
    ds::VariantSlots<Pipeline> slots;
    Pipeline no_ds{}, no_stencil{};
    std::atomic<int> created = 0, waiting = 0;
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; i++)
      threads.emplace_back([&] {
        waiting++;
        while (waiting < 4)
          ;
        auto a = slots.Get(ds::Variant::NoDepthStencil, [&] { return created++, &no_ds; });
        auto b = slots.Get(ds::Variant::NoStencil, [&] { return created++, &no_stencil; });
        CHECK(a == &no_ds && b == &no_stencil);
      });
    for (auto &thread : threads)
      thread.join();
    CHECK(created >= 2 && created <= 8);
    CHECK(slots.Get(ds::Variant::NoStencil, []() -> Pipeline * { abort(); }) == &no_stencil);
  }
  // one that could not be made is asked for again
  ds::VariantSlots<Pipeline> slots;
  Pipeline made{};
  CHECK(!slots.Get(ds::Variant::NoStencil, []() -> Pipeline * { return nullptr; }));
  CHECK(slots.Get(ds::Variant::NoStencil, [&] { return &made; }) == &made);
}

} // namespace

int
main() {
  UnusedPlanesDoNothing();
  Decides();
  RecordsObjects();
  ReplacesAllOrNothing();
  Tracks();
  ChangesNothingRead();
  SharesVariants();
  puts("elide_ds_test: ok");
}
