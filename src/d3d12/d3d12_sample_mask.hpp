#pragma once
#include <cstdint>

namespace mullion {

// a sample mask that keeps every one of the `samples` a pipeline rasterizes is none, whatever its other bits (0xff with
// one sample): a pixel shader that writes its coverage takes Metal's hidden surface removal away
constexpr uint32_t
EffectiveSampleMask(uint32_t mask, uint32_t samples) {
  uint32_t all = samples >= 32 ? ~0u : (1u << samples) - 1;
  return (mask & all) == all ? ~0u : mask;
}

} // namespace mullion
