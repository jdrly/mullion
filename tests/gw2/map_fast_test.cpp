// MULLION_MAP_FAST: what UpdateSubresource does to a buffer (update::PlanBuffer) and how it writes one the CPU renames
// (update::WriteDynamic).
// g++ -std=c++20 -Wall -Wextra -Isrc/d3d11 tests/gw2/map_fast_test.cpp -o /tmp/t && /tmp/t
#include "check.hpp"
#include "d3d11_context_impl.hpp"

#include <cstring>
#include <memory>
#include <optional>
#include <random>
#include <vector>

using namespace mullion;
using update::Path;

namespace {

// UpdateSubresource1's rules as they were written before PlanBuffer
update::Buffer
Reference(uint32_t size, bool box, uint32_t left, uint32_t right, bool constant, uint32_t flags) {
  uint32_t offset = 0, length = size;
  if (box) {
    if (right <= left)
      return {Path::Drop, 0, 0};
    offset = left;
    length = right - left;
  }
  if (constant && ((offset % 16) || (length % 16) || ((offset || length != size) && !(flags & (2 | 1)))))
    return {Path::Drop, 0, 0};
  if ((flags & 2) || (length == size && offset == 0))
    return {Path::Discard, offset, length};
  if (flags & 1)
    return {Path::NoOverwrite, offset, length};
  return {Path::Copy, offset, length};
}

void
PlansAsBefore() {
  for (uint32_t size : {16u, 32u, 48u, 60u})
    for (bool constant : {false, true})
      for (uint32_t flags = 0; flags < 4; flags++)
        for (uint32_t left = 0; left <= size + 1; left++)
          for (uint32_t right = 0; right <= size + 1; right++) {
            auto want = Reference(size, true, left, right, constant, flags);
            auto plan = update::PlanBuffer(size, left, right, constant, flags);
            CHECK(plan.path == want.path && plan.offset == want.offset && plan.length == want.length);
          }
  for (uint32_t size : {16u, 60u, 65536u})
    for (bool constant : {false, true})
      for (uint32_t flags = 0; flags < 4; flags++) {
        auto want = Reference(size, false, 0, 0, constant, flags);
        auto plan = update::PlanBuffer(size, 0, size, constant, flags);
        CHECK(plan.path == want.path && plan.offset == want.offset && plan.length == want.length);
      }
}

struct Allocation {
  std::vector<uint8_t> memory;
  uint32_t size, count;
  Allocation(uint32_t size, uint32_t count) : memory(size * count), size(size), count(count) {}
  void
  updateContents(uint64_t offset, const void *data, uint64_t length, uint32_t suballocation) {
    CHECK(suballocation < count && offset + length <= size);
    memcpy(memory.data() + suballocation * size + offset, data, length);
  }
};

// DynamicBuffer's suballocations: the next in the allocation, or 0 after its last
struct Dynamic {
  std::shared_ptr<Allocation> name;
  uint32_t current = 0;
  uint32_t
  nextSuballocation() {
    return current + 1 < name->count ? ++current : 0;
  }
  std::shared_ptr<Allocation>
  immediateName() {
    return name;
  }
  uint32_t
  immediateSuballocation() {
    return current;
  }
};

struct Fixture {
  Dynamic dynamic;
  uint32_t advanced = 0, renamed = 0;
  // the suballocation the encoding thread has current, which must follow the recorded one
  uint32_t encoded = 0;

  Fixture(uint32_t size, uint32_t count) : dynamic{std::make_shared<Allocation>(size, count)} {}

  bool
  Write(const update::Buffer &plan, const void *data, bool renames = true) {
    return update::WriteDynamic(
        dynamic, plan, data,
        [&](uint32_t next) {
          CHECK(next == dynamic.current && next);
          encoded = next;
          advanced++;
        },
        [&] {
          if (!renames)
            return false;
          // as MapDynamicBuffer, which asks for a suballocation again: there still is none
          CHECK(!dynamic.nextSuballocation());
          dynamic = {std::make_shared<Allocation>(dynamic.name->size, dynamic.name->count)};
          encoded = 0;
          renamed++;
          return true;
        }
    );
  }
  std::vector<uint8_t>
  Contents() const {
    auto begin = dynamic.name->memory.begin() + dynamic.current * dynamic.name->size;
    return {begin, begin + dynamic.name->size};
  }
};

// a discard takes each suballocation once and a new allocation after the last one, also where there is only one
void
WalksTheWindow() {
  for (uint32_t count : {1u, 2u, 4u}) {
    Fixture buffer(16, count);
    for (uint32_t i = 1; i <= 3 * count; i++) {
      std::vector<uint8_t> data(16, uint8_t(i));
      auto before = buffer.dynamic.name;
      CHECK(buffer.Write(update::PlanBuffer(16, 0, 16, true, 0), data.data()));
      CHECK(buffer.dynamic.current == i % count && buffer.encoded == i % count);
      CHECK((buffer.dynamic.name != before) == (i % count == 0));
      CHECK(buffer.Contents() == data);
    }
    CHECK(buffer.renamed == 3 && buffer.advanced == 3 * count - 3);
  }
}

// a rename that fails writes nothing over what the last draws read
void
KeepsContentsWithoutMemory() {
  Fixture buffer(16, 1);
  std::vector<uint8_t> data(16, 7);
  CHECK(!buffer.Write(update::PlanBuffer(16, 0, 16, true, 0), data.data(), false));
  CHECK(buffer.Contents() == std::vector<uint8_t>(16, 0));
}

// what a draw reads stays as it was when it was recorded, whatever the updates after it, but for the ranges the
// application promised not to touch
void
LeavesEarlierDrawsAlone() {
  std::mt19937 random(575);
  struct Draw {
    std::shared_ptr<Allocation> name;
    uint32_t current;
    std::vector<uint8_t> contents;
  };
  for (unsigned run = 0; run < 200; run++) {
    const uint32_t size = 64, count = 1 + random() % 5;
    Fixture buffer(size, count);
    std::vector<Draw> draws;
    for (unsigned step = 0; step < 60; step++) {
      uint32_t left = random() % 4 * 16, right = left + 16 + random() % 4 * 16;
      if (right > size)
        right = size;
      auto plan = update::PlanBuffer(size, left, right, random() % 2, update::kDiscard);
      CHECK(plan.path == Path::Discard);
      std::vector<uint8_t> data(plan.length);
      for (auto &byte : data)
        byte = random();
      CHECK(buffer.Write(plan, data.data()));
      auto contents = buffer.Contents();
      CHECK(!memcmp(contents.data() + plan.offset, data.data(), plan.length));
      CHECK(buffer.encoded == buffer.dynamic.current);
      draws.push_back({buffer.dynamic.name, buffer.dynamic.current, contents});
      for (auto &draw : draws)
        CHECK(!memcmp(draw.name->memory.data() + draw.current * size, draw.contents.data(), size));
    }
  }
  // no-overwrite stays in the current suballocation and changes its own range alone
  Fixture buffer(48, 3);
  std::vector<uint8_t> first(48, 1), second(16, 2);
  buffer.Write(update::PlanBuffer(48, 0, 48, false, 0), first.data());
  auto plan = update::PlanBuffer(48, 16, 32, false, update::kNoOverwrite);
  CHECK(plan.path == Path::NoOverwrite);
  buffer.Write(plan, second.data());
  std::vector<uint8_t> want(48, 1);
  std::fill(want.begin() + 16, want.begin() + 32, 2);
  CHECK(buffer.dynamic.current == 1 && buffer.advanced == 1 && !buffer.renamed && buffer.Contents() == want);
}

} // namespace

int
main() {
  PlansAsBefore();
  WalksTheWindow();
  KeepsContentsWithoutMemory();
  LeavesEarlierDrawsAlone();
  puts("map_fast_test: ok");
}
