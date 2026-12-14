#include <cassert>
#include <cstdint>
#include <utility>

struct D3D12_RECT {
  int32_t left, top, right, bottom;
  bool operator==(const D3D12_RECT &) const = default;
};

struct ResolveParameters {
  int pDstResource, pSrcResource, Format, ResolveMode;
};

struct Subresource {
  int DstSubresource, DstX, DstY, SrcSubresource;
  const D3D12_RECT SrcRect;
};

static void
check(D3D12_RECT rect, bool whole) {
  std::pair<ResolveParameters, Subresource> pass_resolves_[] = {{{}, {0, 0, 0, 0, rect}}};
  bool called = false;
  auto ResolveSubresourceRegion = [&](int, int, int, int, int, int, D3D12_RECT *src, int, int) {
    called = true;
    if (whole)
      assert(src == nullptr);
    else {
      assert(src == &pass_resolves_[0].second.SrcRect);
      assert(*src == rect);
    }
  };
#include "resolve.inc"
  assert(called);
}

int
main() {
  check({}, true);
  check({0, 0, 64, 32}, false);
  check({3, 5, 17, 29}, false);
  check({1, 0, 0, 0}, false);
  check({0, 1, 0, 0}, false);
  check({0, 0, 1, 0}, false);
  check({0, 0, 0, 1}, false);
}
