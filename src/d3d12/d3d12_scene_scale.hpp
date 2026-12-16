#pragma once

#include "../winemetal/winemetal.h"
#include <dxgiformat.h>
#include <algorithm>
#include <cstring>
#include <memory_resource>
#include <span>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>

namespace mullion::scene {

inline bool
IsColorFormat(DXGI_FORMAT format) {
  return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
         format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
}

inline bool
IsDepthFormat(DXGI_FORMAT format) {
  return format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || format == DXGI_FORMAT_R32G8X24_TYPELESS ||
         format == DXGI_FORMAT_D24_UNORM_S8_UINT || format == DXGI_FORMAT_R24G8_TYPELESS;
}

inline bool
IsScalerFormat(WMTPixelFormat format) {
  return format == WMTPixelFormatRGBA8Unorm;
}

inline double
Parse(const std::string &text, const double &fallback) {
  if (text.empty() || text == "0")
    return fallback;
  double value = 0;
  auto end = text.data() + text.size();
  auto result = std::from_chars(text.data(), end, value, std::chars_format::fixed);
  return result.ec == std::errc{} && result.ptr == end && value >= 0.5 && value <= 0.95 ? value : 0;
}

inline bool
Upscales(uint32_t w, uint32_t h, uint32_t output_w, uint32_t output_h) {
  return output_w > w || output_h > h;
}

struct Size {
  uint32_t width = 0, height = 0, scaled_width = 0, scaled_height = 0;

  bool
  Matches(uint32_t w, uint32_t h, bool depth) const {
    return width && ((width == w && height == h) ||
                     (depth && w == std::max(width, 1900u) && h == std::max(height, 1024u)));
  }

  WMTViewport
  Viewport(WMTViewport v) const {
    auto scale = [](double &origin, double &extent, double source, double target) {
      auto edge = [&](double x) { return std::clamp(x * (target / source), 0.0, target); };
      double end = edge(origin + extent);
      origin = edge(origin);
      extent = std::max(0.0, end - origin);
    };
    scale(v.originX, v.width, width, scaled_width);
    scale(v.originY, v.height, height, scaled_height);
    return v;
  }

  WMTScissorRect
  Scissor(WMTScissorRect r) const {
    auto scale = [](uint64_t &origin, uint64_t &extent, double source, double target) {
      auto edge = [&](double x) { return uint64_t(std::round(std::min(x, source) * (target / source))); };
      auto end = edge(double(origin) + double(extent));
      origin = edge(double(origin));
      extent = end - origin;
    };
    scale(r.x, r.width, width, scaled_width);
    scale(r.y, r.height, height, scaled_height);
    return r;
  }
};

inline Size
Dimensions(uint32_t w, uint32_t h, double scale) {
  if (w < 1280 || h < 720 || !(scale >= 0.5 && scale <= 0.95))
    return {};
  auto even = [scale](uint32_t x) { return 2u * uint32_t(std::round(x * scale / 2)); };
  Size size{w, h, std::max(640u, even(w)), std::max(360u, even(h))};
  return size.scaled_width < w && size.scaled_height < h ? size : Size{};
}

enum : uint8_t { kClearsMainColor = 1, kUses3DDepth = 2 };

inline uint8_t
Flags(bool clears_color, unsigned depth_stencil_mask) {
  return (clears_color ? kClearsMainColor : 0) | (depth_stencil_mask & 1 ? kUses3DDepth : 0);
}

inline uint8_t
DrawFlags(bool depth_enabled, unsigned bound_planes) {
  return Flags(false, depth_enabled ? bound_planes : 0);
}

template <typename Pass>
bool
IsScaledScenePass(const Pass *pass) {
  return pass->main_color_rt && (pass->scene_scale_flags & (kClearsMainColor | kUses3DDepth));
}

template <typename Pass>
bool
Continues(const Pass *a, const Pass *b) {
  return IsScaledScenePass(a) == IsScaledScenePass(b);
}

inline bool
NeedsUpscale(bool active, bool native_color, bool reads_main_color) {
  return active && (native_color || reads_main_color);
}

inline void
EncodeScaledCommands(auto &encoder, const Size &size, wmtcmd_render_nop head, std::span<const uint16_t> sizes) {
  std::pmr::monotonic_buffer_resource scratch;
  auto tail = &head.next;
  for (auto bytes : sizes) {
    auto copy = static_cast<wmtcmd_base *>(std::memcpy(scratch.allocate(bytes, 16), tail->ptr, bytes));
    tail->set(copy);
    tail = &copy->next;
    switch (copy->type) {
    case WMTRenderCommandSetViewports: {
      auto &cmd = *reinterpret_cast<wmtcmd_render_setviewports *>(copy);
      auto views = static_cast<WMTViewport *>(scratch.allocate(sizeof(WMTViewport) * cmd.viewport_count));
      std::transform(static_cast<WMTViewport *>(cmd.viewports.ptr),
                     static_cast<WMTViewport *>(cmd.viewports.ptr) + cmd.viewport_count, views,
                     [&](auto v) { return size.Viewport(v); });
      cmd.viewports.set(views);
      break;
    }
    case WMTRenderCommandSetScissorRects: {
      auto &cmd = *reinterpret_cast<wmtcmd_render_setscissorrects *>(copy);
      auto rects = static_cast<WMTScissorRect *>(scratch.allocate(sizeof(WMTScissorRect) * cmd.rect_count));
      std::transform(static_cast<WMTScissorRect *>(cmd.scissor_rects.ptr),
                     static_cast<WMTScissorRect *>(cmd.scissor_rects.ptr) + cmd.rect_count, rects,
                     [&](auto r) { return size.Scissor(r); });
      cmd.scissor_rects.set(rects);
      break;
    }
    }
  }
  encoder.encodeCommands(&head);
}

}
