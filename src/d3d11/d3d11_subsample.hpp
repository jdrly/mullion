#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

struct IMTLD3D11DeviceContext;

namespace mullion {

// a draw of one triangle pair or less whose pixel shader reads one texture, as far as SubsampleScaling looks at it
struct StretchDraw {
  uint32_t target_width, target_height, target_samples;
  float viewport_x, viewport_y, viewport_width, viewport_height;
  bool blended;
  uint32_t source_width, source_height, source_mips, source_samples;
  // the source can be drawn or written by a shader, so it may be a scene and is no picture the application loaded
  bool source_rendered;
};

// d3d11.metalSpatialUpscale: a game that renders its 3D scene below the swap chain's size (GW2's Render Sampling:
// Subsample) stretches it over a full-size target with one draw, then draws its UI there. this finds that draw and
// keeps the upscalers it samples in place of the scene. off until it has a size
template <typename Upscaler> class SubsampleScaling {
public:
  // the size of the swap chain's buffers. another one drops the upscalers made for the last
  void
  Resize(uint32_t width, uint32_t height) {
    if (width == width_ && height == height_)
      return;
    width_ = width;
    height_ = height;
    entries_.clear();
  }

  bool
  Enabled() const {
    return width_ && height_;
  }

  bool
  Matches(const StretchDraw &draw) const {
    return Enabled() && draw.target_width == width_ && draw.target_height == height_ && draw.target_samples == 1 &&
           draw.viewport_x == 0 && draw.viewport_y == 0 && draw.viewport_width == width_ &&
           draw.viewport_height == height_ && !draw.blended && draw.source_rendered && draw.source_mips == 1 &&
           draw.source_samples == 1 && Scales(draw.source_width, draw.source_height);
  }

  // the upscaler of a source of this size and format, from `make` the first time. what `make` could not make is kept
  // too, so it isn't tried again every frame
  template <typename Make>
  Upscaler &
  Get(uint32_t source_width, uint32_t source_height, uint32_t format, Make &&make) {
    for (auto &entry : entries_)
      if (entry.width == source_width && entry.height == source_height && entry.format == format)
        return entry.upscaler;
    // each holds a full-size texture: a game that keeps changing its scene's size must not collect them
    if (entries_.size() == kMaxUpscalers)
      entries_.erase(entries_.begin());
    entries_.push_back({source_width, source_height, format, make(width_, height_)});
    return entries_.back().upscaler;
  }

  static constexpr size_t kMaxUpscalers = 4;

private:
  struct Entry {
    uint32_t width, height, format;
    Upscaler upscaler;
  };

  // smaller by the same factor on both axes, up to 4. the 2% are for a scene size the game rounds
  bool
  Scales(uint32_t width, uint32_t height) const {
    if (!width || !height || width >= width_ || height >= height_)
      return false;
    if (uint64_t(width) * 4 < width_ || uint64_t(height) * 4 < height_)
      return false;
    int64_t across = int64_t(width) * height_, down = int64_t(height) * width_;
    return std::abs(across - down) * 50 <= across;
  }

  uint32_t width_ = 0, height_ = 0;
  std::vector<Entry> entries_;
};

// has the immediate context upscale the scenes stretched to this size, that of the swap chain's buffers
void UpscaleScenesTo(IMTLD3D11DeviceContext *immediate, uint32_t width, uint32_t height);

} // namespace mullion
