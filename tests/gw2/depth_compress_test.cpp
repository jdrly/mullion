// MULLION_DEPTH_COMPRESS: which depth textures are made without Metal's format view (ds::FormatViewOf), and that a
// stencil view of one never reads an allocation without it (ds::RenamesOnClear).
// g++ -std=c++20 -Wall -Wextra -Isrc/d3d11 tests/gw2/depth_compress_test.cpp -o /tmp/t && /tmp/t
#include "check.hpp"
#include "d3d11_gw2_ds.hpp"

#include <random>
#include <vector>

using namespace mullion;
using ds::FormatView;

namespace {

struct Format {
  const char *name;
  // the Metal format's planes, and whether the DXGI format is typeless
  uint32_t planes;
  bool typeless;
};

constexpr Format kFormats[] = {
    {"R24G8_TYPELESS", 3, true},        {"D24_UNORM_S8_UINT", 3, false},
    {"R32G8X24_TYPELESS", 3, true},     {"D32_FLOAT_S8X24_UINT", 3, false},
    {"R32_TYPELESS as depth", 1, true}, {"D32_FLOAT", 1, false},
    {"R16_TYPELESS as depth", 1, true}, {"D16_UNORM", 1, false},
    {"R32_TYPELESS as color", 0, true}, {"R8G8B8A8_UNORM", 0, false},
};

void
Chooses() {
  for (auto &format : kFormats)
    for (bool target : {false, true})
      for (bool can_move : {false, true}) {
        bool stencil = format.planes == 3;
        // off, the usage is what it was: every stencil format's, and every typeless depth texture's
        auto before = stencil || (format.typeless && format.planes) ? FormatView::Always : FormatView::None;
        CHECK(ds::FormatViewOf(false, format.planes, format.typeless, target, can_move) == before);
        auto after = ds::FormatViewOf(true, format.planes, format.typeless, target, can_move);
        // on, only a depth target its maker can move changes (pDefersFormatView)
        if (!target || !can_move || before == FormatView::None)
          CHECK(after == before);
        // one with a stencil plane is made to move, never without a way to its stencil
        else
          CHECK(after == (stencil ? FormatView::Deferred : FormatView::None));
      }

  // GW2's scene depth: R24G8_TYPELESS, drawn to and sampled (by ReShade too, through R24_UNORM_X8_TYPELESS)
  static_assert(ds::FormatViewOf(true, 3, true, true, true) == FormatView::Deferred);
  // the same shared, or on a Direct3D 12 device, and the staging or sampled-only end of a copy
  static_assert(ds::FormatViewOf(true, 3, true, true, false) == FormatView::Always);
  static_assert(ds::FormatViewOf(true, 3, true, false, true) == FormatView::Always);
}

// clears that take the pool's allocations, stencil reads and the move the first of those asks for, in any order: a
// stencil view always finds an allocation with the format view, and the values last written
void
MovesOnce() {
  std::mt19937 random(575);
  for (unsigned run = 0; run < 20000; run++) {
    const bool compress = random() % 4, renamable = random() % 4;
    const bool defers = ds::FormatViewOf(compress, 3, true, true, true) == FormatView::Deferred;
    struct Allocation {
      bool format_view;
      int stencil = 0;
    };
    std::vector<Allocation> pool(4, {!defers});
    Allocation moved{true}, *current = &pool[0];
    unsigned next = 0, moves = 0;
    int written = 0;
    for (unsigned step = 0; step < 16; step++) {
      if (random() % 2) {
        if (renamable && ds::RenamesOnClear(defers, current->format_view))
          current = &pool[++next % pool.size()];
        current->stencil = written = step + 1;
      } else {
        if (defers && !moves) {
          moved.stencil = current->stencil;
          current = &moved;
          moves++;
        }
        CHECK(current->format_view && current->stencil == written);
      }
    }
    // without the switch a clear renames as it did
    CHECK(defers || ds::RenamesOnClear(defers, true));
  }
}

} // namespace

int
main() {
  Chooses();
  MovesOnce();
  puts("depth_compress_test: ok");
}
