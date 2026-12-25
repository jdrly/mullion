#pragma once

#include <cstdint>

namespace mullion {

// what a MetalFX scaler makes of a frame; no size where there is nothing to upscale
struct UpscaleSize {
  uint32_t width = 0, height = 0;

  explicit
  operator bool() const {
    return width && height;
  }
  bool operator==(const UpscaleSize &) const = default;
};

// none for a frame shown at its own size or smaller in either direction
constexpr UpscaleSize
UpscaleTo(UpscaleSize input, UpscaleSize shown) {
  if (shown == input || shown.width < input.width || shown.height < input.height)
    return {};
  return shown;
}

} // namespace mullion
