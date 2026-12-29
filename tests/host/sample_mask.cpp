// contract: a pipeline's SampleMask says which samples may be written
// (D3D11.3 17.17, "SampleMask is always applied"), so a mask that keeps every
// sample the pipeline has masks nothing, and its pixel shader must not write a
// coverage for it. one that leaves a sample out stays as it is
#include "../../src/d3d12/d3d12_sample_mask.hpp"
#include <cstdio>

int main() {
  using mullion::EffectiveSampleMask;
  struct Case {
    uint32_t mask, samples, expected;
  } cases[] = {
      // one sample: bit 0 alone counts
      {0xff, 1, ~0u},
      {1, 1, ~0u},
      {~0u, 1, ~0u},
      {0, 1, 0},
      {0xfe, 1, 0xfe},
      {0x80000000, 1, 0x80000000},
      // more: each has its bit
      {0xff, 2, ~0u},
      {0xf, 4, ~0u},
      {0xff, 4, ~0u},
      {0xff, 8, ~0u},
      {1, 4, 1},
      {7, 4, 7},
      {0xf, 8, 0xf},
      {0, 4, 0},
      {0xfffffff0, 4, 0xfffffff0},
      {0xffff, 16, ~0u},
      {0x7fffffff, 32, 0x7fffffff},
      {~0u, 32, ~0u},
  };
  int wrong = 0;
  for (auto [mask, samples, expected] : cases)
    if (auto got = EffectiveSampleMask(mask, samples); got != expected)
      wrong++, printf("wrong: mask %#x with %u samples is %#x, not %#x\n", mask,
                      samples, got, expected);
  return wrong != 0;
}
