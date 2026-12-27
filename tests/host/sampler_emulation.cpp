// contract: a D3D11 pixel shader leaves out the emulation of an LOD bias under anisotropic filtering only when no
// sample of it can have both. D3D11.3 7.18.11 adds the sampler's bias and the shader's to the LOD of the clamped
// footprint, which Metal gives by itself without anisotropy or without a bias. a level-zero comparison's emulation
// (D3D11.3 22.4.3) stays always, and minimum and maximum filters keep theirs (5.9.4.5.6)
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

// a sampler's metadata as Sampler::createSampler packs these fields
static uint64_t
Metadata(unsigned anisotropy, float bias, unsigned reduction = SM50_SAMPLER_REDUCTION_NONE, unsigned compare = 0) {
  auto steps = std::lround(std::ldexp(bias, SM50_SAMPLER_METADATA_LOD_FRACTION_BITS));
  return uint16_t(int16_t(steps)) | uint64_t(anisotropy) << SM50_SAMPLER_METADATA_ANISOTROPY |
         uint64_t(reduction) << SM50_SAMPLER_METADATA_REDUCTION | uint64_t(compare) << SM50_SAMPLER_METADATA_COMPARE |
         // the fields around them: linear filters, addresses, clamps
         7ull << SM50_SAMPLER_METADATA_MIN_LINEAR | 7ull << SM50_SAMPLER_METADATA_ADDRESS_W |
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
    SM50_SHADER_FLAG emulation, const MTL_SHADER_REFLECTION &ps,
    std::initializer_list<std::pair<uint32_t, uint64_t>> bound
) {
  uint32_t needed = 0;
  for (auto [slot, metadata] : bound)
    needed |= NeededSamplerEmulations(ps, slot, metadata);
  EXPECT(!(needed & ~uint32_t(kSamplerEmulations)));
  return !(needed & emulation);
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

static void
OthersStay() {
  // the point comparison's emulation is never left out, whatever compares
  EXPECT(!(kSamplerEmulations & SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO));
  constexpr auto flag = SM50_SHADER_FLAG_NO_MINMAX_FILTER;
  for (auto reduction : {SM50_SAMPLER_REDUCTION_MINIMUM, SM50_SAMPLER_REDUCTION_MAXIMUM}) {
    auto sampler = Metadata(1, 0, reduction);
    // of any kind of sample, and each emulation by itself
    EXPECT(!LeavesOut(flag, Shader(0, 0, 4), {{2, sampler}}) && LeavesOut(flag, Shader(0, 0, 4), {{1, sampler}}));
    EXPECT(LeavesOut(SM50_SHADER_FLAG_NO_ANISO_BIAS, Shader(4, 0), {{2, sampler}}));
  }
  EXPECT(LeavesOut(flag, Shader(1, 1), {{0, Metadata(16, -1)}}));
}

int
main() {
  AnisotropicBias();
  OthersStay();
  std::printf("ok\n");
}
