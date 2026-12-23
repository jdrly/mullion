#pragma once

#include "../winemetal/winemetal.h"
#include <dxgiformat.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace mullion::scene {

inline bool
IsColorFormat(DXGI_FORMAT format) {
  return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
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

  bool operator==(const Size &) const = default;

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

inline bool
AcceptsColorCandidate(bool has_swapchain, const Size &size, uint32_t w, uint32_t h) {
  return w >= 1280 && h >= 720 && (!has_swapchain || size.Matches(w, h, false));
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

inline const Size *
RecordSize(const auto *pass) {
  return IsScaledScenePass(pass) ? &pass->main_color_rt->size : nullptr;
}

inline bool
SetsPendingDepth(const auto *pass, bool clear, bool scaled) {
  return clear && !scaled && pass->main_depth_rt && pass->depth.attachment &&
         pass->depth.load_action == WMTLoadActionClear;
}

template <typename Target>
struct ParallelRun {
  std::shared_ptr<Target> active;
  bool pending_depth;

  static bool
  AddBlit(bool reads_main_color) {
    return !reads_main_color;
  }

  bool
  Add(const auto *pass, bool clear) {
    bool scaled = IsScaledScenePass(pass);
    bool native = pass->main_color_rt && (!scaled || pass->main_color_rt != active);
    if (NeedsUpscale(!!active, native, false) || (scaled && pending_depth) || SetsPendingDepth(pass, clear, scaled))
      return false;
    if (scaled)
      active = pass->main_color_rt;
    return true;
  }
};

template <typename Target>
inline void
KeepTarget(std::vector<std::shared_ptr<Target>> &targets, const std::shared_ptr<Target> &target) {
  if (target && std::ranges::find(targets, target) == targets.end())
    targets.push_back(target);
}

template <typename Pass, typename Target, typename CanParallel, typename HasPendingDepth, typename IsParallel,
          typename IsRender, typename PassCost, typename RunParallel, typename RunSerial>
inline bool
SchedulePasses(
    const std::vector<Pass *> &recorded, const std::vector<std::pair<Pass *, Pass *>> &ends,
    const std::vector<char> &joins, bool parallel, bool split_passes, uint64_t min_commands,
    std::shared_ptr<Target> &active, CanParallel &&can_parallel, HasPendingDepth &&has_pending_depth,
    IsParallel &&is_parallel, IsRender &&is_render, PassCost &&pass_cost, RunParallel &&run_parallel,
    RunSerial &&run_serial
) {
  std::vector<std::pair<Pass *, uint64_t>> passes;
  std::vector<char> kept;
  std::vector<Pass *> chain;
  auto clear_last_kept = [&] {
    if (auto last = std::ranges::find_if(passes.rbegin(), passes.rend(),
                                         [&](auto &pass) { return is_render(pass.first); });
        last != passes.rend())
      kept[passes.rend() - last - 1] = false;
  };
  if (!parallel || !split_passes) {
    for (size_t i = 0; i < recorded.size();) {
      size_t j = i;
      uint64_t commands = 0;
      passes.clear();
      kept.clear();
      ParallelRun<Target> run{active, has_pending_depth()};
      for (; parallel && can_parallel() && j < recorded.size(); j++) {
        auto first = passes.size();
        auto pass = recorded[j];
        auto candidate = run;
        for (; pass && is_parallel(pass, candidate); pass = pass->next) {
          commands += passes.emplace_back(pass, pass_cost(pass)).second;
          kept.push_back(j + 1 < recorded.size() && joins[j + 1] && pass == ends[j].second);
        }
        if (pass) {
          for (auto k = first; k < passes.size(); k++)
            commands -= passes[k].second;
          passes.resize(first);
          kept.resize(first);
          break;
        }
        run = std::move(candidate);
      }
      clear_last_kept();
      if (commands >= min_commands && passes.size() > 1) {
        if (!run_parallel(passes, kept, commands))
          return false;
        active = std::move(run.active);
        i = j;
        continue;
      }
      for (j = parallel ? std::max(j, i + 1) : recorded.size(); i < j; i++) {
        chain.clear();
        for (auto k = i + 1; k < j && joins[k] && (k == i + 1 || ends[k - 1].first == ends[k - 1].second); k++)
          chain.push_back(ends[k].first);
        Pass *after = nullptr;
        if (!run_serial(i, recorded[i], chain.empty() ? nullptr : ends[i].second, chain, nullptr, false, after))
          return false;
      }
    }
    return true;
  }
  size_t i = 0;
  Pass *cur = recorded.empty() ? nullptr : recorded[0];
  auto advance_empty = [&] {
    while (i < recorded.size() && !cur)
      cur = ++i < recorded.size() ? recorded[i] : nullptr;
  };
  for (advance_empty(); i < recorded.size(); advance_empty()) {
    size_t j = i;
    Pass *next = cur;
    bool reached_first = false;
    uint64_t commands = 0;
    passes.clear();
    kept.clear();
    ParallelRun<Target> run{active, has_pending_depth()};
    while (can_parallel() && j < recorded.size()) {
      if (!next) {
        if (++j < recorded.size())
          next = recorded[j];
        reached_first = false;
        continue;
      }
      if (!is_parallel(next, run))
        break;
      if (next == ends[j].first)
        reached_first = true;
      commands += passes.emplace_back(next, pass_cost(next)).second;
      kept.push_back(j + 1 < recorded.size() && joins[j + 1] && next == ends[j].second);
      next = next->next;
    }
    clear_last_kept();
    if (commands >= min_commands && passes.size() > 1) {
      if (!run_parallel(passes, kept, commands))
        return false;
      active = std::move(run.active);
      i = j;
      cur = next;
      continue;
    }
    if (passes.empty()) {
      Pass *after = nullptr;
      if (!run_serial(i, cur, nullptr, {}, nullptr, true, after))
        return false;
      cur = after;
      continue;
    }
    auto in_span = [&](size_t k) { return k < recorded.size() && (k < j || (k == j && reached_first)); };
    size_t last_list = j < recorded.size() && (j == i ? next != cur : next != recorded[j]) ? j : j - 1;
    for (size_t m = i; m <= last_list; m++) {
      Pass *start = m == i ? cur : recorded[m];
      Pass *stop = m == j ? next : nullptr;
      if (start == stop)
        continue;
      chain.clear();
      if (!stop) {
        for (auto k = m + 1; in_span(k) && joins[k] && (k == m + 1 || ends[k - 1].first == ends[k - 1].second); k++)
          chain.push_back(ends[k].first);
      }
      Pass *after = nullptr;
      if (!run_serial(m, start, chain.empty() ? nullptr : ends[m].second, chain, stop, false, after))
        return false;
    }
    i = j;
    cur = next;
  }
  return true;
}

}
