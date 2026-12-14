#include <algorithm>
#include <cassert>
#include <cstdint>

using UINT = uint32_t;
using LONG = int32_t;
struct D3D12_RECT {
  LONG left, top, right, bottom;
};
struct BufferView {
  struct {
    uint64_t byteOffset;
    uint32_t byteLength, elementCount;
  } slice;
};

static bool
blit(BufferView View, UINT &stride, LONG &width) {
#include "blit.inc"
  assert(first == 1ll << 32);
  stride = element_stride;
  width = whole.right;
  return true;
}

static void
check(UINT count, UINT bytes, UINT expected_stride, LONG expected_width) {
  struct {
    BufferView UAVBuffer;
  } Descriptor{{{1ull << 34, bytes, count}}};

  UINT stride = 0;
  LONG blit_width = 0;
  assert(blit(Descriptor.UAVBuffer, stride, blit_width));
  assert(stride == expected_stride && blit_width == expected_width);

  uint64_t first = 0;
  int64_t width = -1;
  UINT element_stride = 1;
  do {
#include "compute.inc"
  } while (false);
  assert(width == expected_width);
  assert(!width || first == 1ull << 32);
  assert(!width || element_stride == expected_stride);
}

int
main() {
  check(0, 16, 0, 0);
  check(1, 0, 0, 0);
  check(1, 3, 0, 0);
  check(8, 15, 1, 3);
  check(1u << 30, 16, 1, 4);
  check((1u << 30) + 1, 16, 1, 4);
  check(1, 4, 1, 1);
  check(5, 80, 4, 5);
}
