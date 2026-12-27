#pragma once

#include "airconv_public.h"

namespace mullion {

// the emulations a pixel shader's samples can leave out, unless a sampler bound to it needs one
constexpr SM50_SHADER_FLAG kSamplerEmulations =
    SM50_SHADER_FLAG(SM50_SHADER_FLAG_NO_MINMAX_FILTER | SM50_SHADER_FLAG_NO_ANISO_BIAS);

// those of kSamplerEmulations that pixel shader `ps` needs for the sampler of `metadata` (SM50_SAMPLER_METADATA) in
// `slot`, read off it as the shader's own tests do (Converter::MinMaxFilter, SampleImplicit). an empty slot needs none:
// its metadata is 0
inline SM50_SHADER_FLAG
NeededSamplerEmulations(const MTL_SHADER_REFLECTION &ps, uint32_t slot, uint64_t metadata) {
  auto field = [&](unsigned shift, unsigned bits) { return metadata >> shift & ((1ull << bits) - 1); };
  auto uses = [&](uint32_t slots) { return (slots >> slot & 1) != 0; };
  uint32_t needed = 0;
  if (uses(ps.SamplerSlotMask) && field(SM50_SAMPLER_METADATA_REDUCTION, SM50_SAMPLER_METADATA_REDUCTION_BITS))
    needed |= SM50_SHADER_FLAG_NO_MINMAX_FILTER;
  // the shader's own bias is known only when it samples, the sampler's is the metadata's low 16 bits
  if (field(SM50_SAMPLER_METADATA_ANISOTROPY, SM50_SAMPLER_METADATA_ANISOTROPY_BITS) > 1 &&
      (uses(ps.PixelShader.BiasedSamplers) || (uses(ps.PixelShader.ImplicitSamplers) && uint16_t(metadata))))
    needed |= SM50_SHADER_FLAG_NO_ANISO_BIAS;
  return SM50_SHADER_FLAG(needed);
}

} // namespace mullion
