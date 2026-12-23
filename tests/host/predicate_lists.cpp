#define COM_NO_WINDOWS_H
#include "../../src/d3d12/d3d12_scene_scale.hpp"
#include <cstdio>

using namespace mullion;

namespace stats { constexpr bool on = false; }

enum class EncoderType { Render, Kernel, Predicate };

struct Target {
  scene::Size size;
};

struct EncoderData {
  EncoderType type;
  EncoderData *next = nullptr;
  uint32_t *skips = nullptr;
  EncoderData *end = nullptr;
  std::shared_ptr<Target> main_color_rt, main_depth_rt;
  uint8_t scene_scale_flags = 0;
  struct {
    bool attachment = false;
    WMTLoadAction load_action = WMTLoadActionLoad;
  } depth;
};
using PredicateEncoderData = EncoderData;
struct CountedPredicate : EncoderData {
  struct {
    void decide(uint32_t) {}
  } copy;
};

struct Result {
  unsigned settles = 0, drawn = 0, batches = 0;
};

static Result
Execute(const std::vector<EncoderData *> &recorded, const std::vector<uint32_t> &decisions, bool parallel) {
  struct Allocator {
    int *ptr() { return nullptr; }
  };
  struct {
    std::vector<Allocator> allocators;
  } keeps{std::vector<Allocator>(recorded.size())};
  Result result;
  std::vector<std::pair<uint32_t *, uint32_t>> pending;
  size_t kernels = 0;
  auto run = [&](EncoderData *pass) {
    if (pass->type == EncoderType::Kernel)
      pending.push_back({pass->skips, decisions[kernels++]});
    else
      result.drawn++;
  };
  auto settle = [&] {
    result.settles++;
    for (auto &[skips, value] : pending)
      *skips = value;
    pending.clear();
  };
#include "state.inc"
  auto encode = [&](auto &, EncoderData *current, int *, const EncoderData *, std::span<EncoderData *const>,
                    const EncoderData *stop, bool single, EncoderData **after) {
    while (current && current != stop) {
      switch (current->type) {
#include "predicate.inc"
      default:
        run(current);
      }
      current = current->next;
      if (single)
        break;
    }
    *after = current;
    return true;
  };
  std::vector<std::pair<EncoderData *, EncoderData *>> ends;
  for (auto pass : recorded) {
    auto last = pass;
    while (last->next)
      last = last->next;
    ends.push_back({pass, last});
  }
  std::shared_ptr<Target> active;
  scene::SchedulePasses(
      recorded, ends, std::vector<char>(recorded.size()), parallel, parallel, 1, active, [] { return true; },
      [] { return false; },
      [](const EncoderData *pass, scene::ParallelRun<Target> &) { return pass->type != EncoderType::Predicate; },
      [](const EncoderData *pass) { return pass->type == EncoderType::Render; },
      [](const EncoderData *) { return uint64_t(1); },
      [&](const std::vector<std::pair<EncoderData *, uint64_t>> &passes, const std::vector<char> &, uint64_t) {
        result.batches++;
        for (auto &[pass, commands] : passes)
          run(pass);
        return true;
      },
#include "serial.inc"
  );
  return result;
}

static int failures = 0;

static void
check(bool ok, const char *what) {
  if (!ok)
    failures++, std::printf("failed: %s\n", what);
}

int
main() {
  for (bool parallel : {false, true}) {
    uint32_t skips = 0;
    EncoderData list[7] = {{EncoderType::Render},    {EncoderType::Kernel}, {EncoderType::Predicate},
                           {EncoderType::Render},    {EncoderType::Render}, {EncoderType::Predicate},
                           {EncoderType::Render}};
    for (int i = 0; i < 6; i++)
      list[i].next = &list[i + 1];
    list[1].skips = list[2].skips = list[5].skips = &skips;
    list[2].end = &list[4];
    list[5].end = &list[6];
    std::printf("%s\n", parallel ? "parallel" : "serial");
    auto once = Execute({list}, {0}, parallel);
    check(once.settles == 1, "one list's regions of one predicate wait once, across its chunks");
    check(once.drawn == 4, "a list whose predicate passes draws all");
    check(!parallel || once.batches == 2, "the list is encoded in chunks around its predicates");
    skips = 0;
    auto twice = Execute({list, list}, {0, 1}, parallel);
    check(twice.settles == 2, "a list run twice in one call waits for its predicate each time");
    check(twice.drawn == 5, "its second run is skipped by its own predicate");
  }
  std::printf("predicate lists %s\n", failures ? "failed" : "passed");
  return failures != 0;
}
