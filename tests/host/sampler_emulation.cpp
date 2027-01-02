// contract: a D3D11 shader leaves out an emulation only when no sampler bound to a slot it samples with can need it.
// a pixel shader's LOD bias under anisotropic filtering: D3D11.3 7.18.11 adds the sampler's bias and the shader's to
// the LOD of the clamped footprint, which Metal gives by itself without anisotropy or without a bias. a level-zero
// comparison of a point sampler for equality, whose denormal texels are zeros (22.4.3). minimum and maximum filters
// (5.9.4.5.6)
#include "../../src/d3d11/d3d11_sampler_emulation.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <utility>

using namespace mullion;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

// a sampler's metadata as Sampler::createSampler packs these fields. `linear`: its minification, magnification and mip
// filters, a bit each
static uint64_t
Metadata(
    unsigned anisotropy, float bias, unsigned reduction = SM50_SAMPLER_REDUCTION_NONE, unsigned compare = 0,
    unsigned linear = 7
) {
  auto steps = std::lround(std::ldexp(bias, SM50_SAMPLER_METADATA_LOD_FRACTION_BITS));
  return uint16_t(int16_t(steps)) | uint64_t(anisotropy) << SM50_SAMPLER_METADATA_ANISOTROPY |
         uint64_t(reduction) << SM50_SAMPLER_METADATA_REDUCTION | uint64_t(compare) << SM50_SAMPLER_METADATA_COMPARE |
         uint64_t(linear) << SM50_SAMPLER_METADATA_MIN_LINEAR |
         // the fields around them: addresses, clamps
         7ull << SM50_SAMPLER_METADATA_ADDRESS_W |
         0xffffffull << SM50_SAMPLER_METADATA_MIN_LOD | 31ull << SM50_SAMPLER_METADATA_ADDRESS;
}

static MTL_SHADER_REFLECTION
Shader(uint32_t implicit, uint32_t biased, uint32_t others = 0) {
  MTL_SHADER_REFLECTION ps{};
  ps.SamplerSlotMask = implicit | biased | others;
  ps.PixelShader.ImplicitSamplers = implicit;
  ps.PixelShader.BiasedSamplers = biased;
  return ps;
}

// whether the shader leaves `emulation` out with these samplers bound, each a slot and its metadata
static bool
LeavesOut(
    SM50_SHADER_FLAG emulation, const MTL_SHADER_REFLECTION &shader,
    std::initializer_list<std::pair<uint32_t, uint64_t>> bound, bool pixel = true
) {
  SamplerEmulation samplers;
  // what a slot had before makes no difference
  for (uint32_t slot = 0; slot < 16; slot++)
    samplers.bind(slot, Metadata(16, 1, SM50_SAMPLER_REDUCTION_MINIMUM, WMTCompareFunctionEqual, 0));
  for (uint32_t slot = 0; slot < 16; slot++)
    samplers.bind(slot, 0);
  for (auto [slot, metadata] : bound)
    samplers.bind(slot, metadata);
  auto unneeded = samplers.unneeded(shader, pixel);
  EXPECT(!(unneeded & ~uint32_t(kSamplerEmulations)));
  return unneeded & emulation;
}

static void
AnisotropicBias() {
  constexpr auto flag = SM50_SHADER_FLAG_NO_ANISO_BIAS;
  constexpr float step = 1.0f / (1 << SM50_SAMPLER_METADATA_LOD_FRACTION_BITS);
  const auto plain = Shader(1, 0), biased = Shader(0, 1), both = Shader(1, 1);
  for (float bias : {-16.0f, -1.0f, -step, 0.0f, step, 1.0f, 15.99f})
    for (unsigned anisotropy : {0u, 1u, 2u, 4u, 16u}) {
      auto sampler = Metadata(anisotropy, bias);
      EXPECT(LeavesOut(flag, plain, {{0, sampler}}) == (anisotropy <= 1 || bias == 0));
      // the shader's own bias is any
      EXPECT(LeavesOut(flag, biased, {{0, sampler}}) == (anisotropy <= 1));
      EXPECT(LeavesOut(flag, both, {{0, sampler}}) == (anisotropy <= 1));
    }
  // a bias the metadata rounds to none is none to the shader's test
  EXPECT(LeavesOut(flag, plain, {{0, Metadata(16, step / 4)}}));

  // each sampler counts in the slots that sample with it, and one of them is enough
  const auto unbiased = Metadata(16, 0), offset = Metadata(16, -1), isotropic = Metadata(1, -1);
  for (uint32_t slot = 0; slot < 16; slot++) {
    auto ps = Shader(1u << slot, 1u << (15 - slot));
    EXPECT(!LeavesOut(flag, ps, {{slot, offset}, {15 - slot, isotropic}}));
    EXPECT(LeavesOut(flag, ps, {{slot, unbiased}, {15 - slot, isotropic}}));
    EXPECT(!LeavesOut(flag, ps, {{slot, isotropic}, {15 - slot, unbiased}}));
    for (uint32_t other = 0; other < 16; other++)
      EXPECT(LeavesOut(flag, ps, {{other, offset}}) == (other != slot && other != 15 - slot));
  }
  // slots that only gather, take gradients or a level, or sample no 2D texture, and slots without a sampler
  EXPECT(LeavesOut(flag, Shader(0, 0, 1), {{0, offset}}));
  EXPECT(LeavesOut(flag, both, {}) && LeavesOut(flag, both, {{0, 0}}));
}

// what any stage's shader needs, of any kind of sample, and each emulation by itself
static void
EveryStage() {
  constexpr auto minmax = SM50_SHADER_FLAG_NO_MINMAX_FILTER, point = SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO,
                 aniso = SM50_SHADER_FLAG_NO_ANISO_BIAS;
  for (bool pixel : {true, false}) {
    for (auto reduction : {SM50_SAMPLER_REDUCTION_MINIMUM, SM50_SAMPLER_REDUCTION_MAXIMUM}) {
      auto sampler = Metadata(1, 0, reduction);
      EXPECT(!LeavesOut(minmax, Shader(0, 0, 4), {{2, sampler}}, pixel));
      EXPECT(LeavesOut(minmax, Shader(0, 0, 4), {{1, sampler}}, pixel));
      EXPECT(LeavesOut(aniso, Shader(4, 0), {{2, sampler}}, pixel));
      EXPECT(LeavesOut(point, Shader(4, 0), {{2, sampler}}, pixel));
    }
    // the mip filter has no part in a comparison at one level
    for (unsigned compare = WMTCompareFunctionNever; compare <= WMTCompareFunctionAlways; compare++)
      for (unsigned linear = 0; linear < 8; linear++) {
        bool exact = (compare == WMTCompareFunctionEqual || compare == WMTCompareFunctionNotEqual) && !(linear & 3);
        auto sampler = Metadata(1, 0, SM50_SAMPLER_REDUCTION_NONE, compare, linear);
        EXPECT(LeavesOut(point, Shader(0, 0, 4), {{2, sampler}}, pixel) == !exact);
        EXPECT(LeavesOut(point, Shader(0, 0, 4), {{3, sampler}}, pixel));
        EXPECT(LeavesOut(minmax, Shader(0, 0, 4), {{2, sampler}}, pixel));
      }
    EXPECT(LeavesOut(minmax, Shader(1, 1), {{0, Metadata(16, -1)}}, pixel));
  }
  // what the other stages' reflections have in the pixel shader's place is no slot of theirs
  EXPECT(LeavesOut(aniso, Shader(1, 1), {{0, Metadata(16, -1)}}, false));
}

int
main() {
  AnisotropicBias();
  EveryStage();
  std::printf("ok\n");
}
