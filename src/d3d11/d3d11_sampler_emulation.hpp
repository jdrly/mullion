#pragma once

#include "airconv_public.h"
#include "winemetal.h"

namespace mullion {

// the emulations a shader's samples can leave out, unless a sampler bound to it needs one
constexpr SM50_SHADER_FLAG kSamplerEmulations = SM50_SHADER_FLAG(
    SM50_SHADER_FLAG_NO_MINMAX_FILTER | SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO | SM50_SHADER_FLAG_NO_ANISO_BIAS
);

// the slots of a stage whose samplers can need an emulation, a bit each, read off their metadata
// (SM50_SAMPLER_METADATA) as the shader's own tests do (Converter::MinMaxFilter, ComparePointAtZero, SampleImplicit)
struct SamplerEmulation {
  uint16_t reduces = 0, compares_equal = 0, anisotropic = 0, biased = 0;

  // an empty slot needs none: its metadata is 0
  void
  bind(uint32_t slot, uint64_t metadata) {
    auto field = [&](unsigned shift, unsigned bits) { return metadata >> shift & ((1ull << bits) - 1); };
    auto mark = [&](uint16_t &slots, bool on) { slots = uint16_t((slots & ~(1u << slot)) | uint32_t(on) << slot); };
    auto compare =
        field(SM50_SAMPLER_METADATA_COMPARE, SM50_SAMPLER_METADATA_ADDRESS - SM50_SAMPLER_METADATA_COMPARE);
    auto linear = metadata & (1ull << SM50_SAMPLER_METADATA_MIN_LINEAR | 1ull << SM50_SAMPLER_METADATA_MAG_LINEAR);
    mark(reduces, field(SM50_SAMPLER_METADATA_REDUCTION, SM50_SAMPLER_METADATA_REDUCTION_BITS));
    mark(compares_equal, !linear && (compare == WMTCompareFunctionEqual || compare == WMTCompareFunctionNotEqual));
    mark(anisotropic, field(SM50_SAMPLER_METADATA_ANISOTROPY, SM50_SAMPLER_METADATA_ANISOTROPY_BITS) > 1);
    mark(biased, uint16_t(metadata));
  }

  // those of kSamplerEmulations that the stage's shader can leave out
  SM50_SHADER_FLAG
  unneeded(const MTL_SHADER_REFLECTION &shader, bool pixel) const {
    uint32_t needed = 0;
    if (reduces & shader.SamplerSlotMask)
      needed |= SM50_SHADER_FLAG_NO_MINMAX_FILTER;
    if (compares_equal & shader.SamplerSlotMask)
      needed |= SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO;
    // only a pixel shader has implicit LODs. its own bias is known only when it samples
    if (pixel && anisotropic & (shader.PixelShader.BiasedSamplers | (shader.PixelShader.ImplicitSamplers & biased)))
      needed |= SM50_SHADER_FLAG_NO_ANISO_BIAS;
    return SM50_SHADER_FLAG(kSamplerEmulations & ~needed);
  }
};

} // namespace mullion
