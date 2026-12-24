#pragma once

#include "mullion_pacing.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

// how D3D11 presents are paced for Guild Wars 2, after my DXMT fork's present pacing: which present Metal is asked for,
// how long the presenting thread sleeps, and how fast a window in the background may present. every switch is off by
// default. only decisions are here, on clocks and window states the caller reads, so tests/gw2/pace.cpp builds it
// without Windows or Metal
namespace mullion::gw2 {

// what a present asks of the presenter beyond its minimum duration
struct PresentPacing {
  // CAMetalLayer's displaySyncEnabled for a present without a minimum duration, which turns it on by itself
  bool display_sync = false;
  // seconds from its encoding to the time a present without a minimum duration asks for (presentDrawable:atTime:);
  // 0 for a plain present
  double deadline = 0;
  // MULLION_PACE=1: a present the layer gave no drawable still passes its fences on
  bool relay_fences = false;
};

// presents `drawable` on `cmdbuf` in one of the three ways Metal has: a minimum duration goes before a deadline
template <typename CommandBuffer, typename Drawable>
void
PresentThrough(CommandBuffer &cmdbuf, Drawable drawable, double after, double deadline) {
  if (after > 0)
    cmdbuf.presentDrawableAfterMinimumDuration(drawable, after);
  else if (deadline > 0)
    cmdbuf.presentDrawableWithDeadline(drawable, deadline);
  else
    cmdbuf.presentDrawable(drawable);
}

struct PaceSwitches {
  // MULLION_PACE=1: a present without a minimum duration has a deadline, a frame interval that is no whole number of
  // refreshes is kept by sleeping, the refresh rate is read again when a display mode ends, and presents without a
  // drawable pass their fences on
  bool pace = false;
  // MULLION_DISPLAY_SYNC=1: a frame shown for one refresh waits for the display's vsync alone
  bool display_sync = false;

  bool
  any() const {
    return pace || display_sync;
  }
};

constexpr double kAssumedRefreshRate = 60;

// a rate a display can have. DBL_MAX is the swap chain's for "unknown", and a mode may say 0
inline bool
KnownRate(double rate) {
  return rate >= 1 && rate <= 1000;
}

struct FrameRequest {
  unsigned sync_interval = 0;
  // the refresh rates of the display mode, which the sync interval counts in, and of the screen, which shows the
  // frame; not KnownRate where unknown
  double mode_rate = 0, screen_rate = 0;
  // d3d11.preferredMaxFrameRate, 0 for none
  int cap = 0;
  // the minimum duration Mullion's own pacing gives the frame, in seconds
  double duration = 0;
};

struct FramePacing {
  const char *mode = "plain";
  // seconds: the present's minimum duration, and the interval the presenting thread sleeps to; at most one is not 0
  double after = 0, limiter = 0;
  // seconds a frame is meant to stay on screen, 0 where nothing says
  double shown = 0;
  PresentPacing present;
};

// a plain present tells macOS no time it has to be ready by, and macOS then runs the GPU at the lowest clock it gets
// away with: GW2 ran most of the time at the minimum clock while the CPU waited for it. a deadline one refresh ahead
// ends that. a minimum duration of exactly one refresh on top of vsync makes a frame that is a hair late wait a whole
// refresh more, so longer ones are half a refresh short and land on the refresh they are meant for. neither can show
// a frame for 1.2 refreshes (50 fps at 60 Hz): the presenting thread keeps that interval by sleeping, and the frames
// alternate between one refresh and two
inline FramePacing
Pace(const PaceSwitches &on, const FrameRequest &frame) {
  FramePacing pacing;
  pacing.after = pacing.shown = frame.duration;
  if (!on.any())
    return pacing;
  // a mode of 0 Hz has no duration, and one whose rate is unknown (DBL_MAX) next to none
  if (!std::isfinite(frame.duration) || frame.duration < 1e-6)
    pacing.after = pacing.shown = 0;
  const double refresh = 1 / (KnownRate(frame.screen_rate) ? frame.screen_rate
                              : KnownRate(frame.mode_rate) ? frame.mode_rate
                                                           : kAssumedRefreshRate);
  const bool vsync = on.display_sync && frame.sync_interval;
  double interval = frame.sync_interval * (KnownRate(frame.mode_rate) ? 1 / frame.mode_rate : refresh);
  // without the limiter, an interval the screen's refreshes do not divide is the whole refreshes in it
  if (!on.pace)
    interval = PaceToScreen(interval, 1 / refresh);
  if (frame.cap > 0)
    interval = std::max(interval, 1.0 / frame.cap);
  const double refreshes = interval / refresh;
  const bool whole = std::abs(refreshes - std::round(refreshes)) < 0.02;

  if (on.pace && interval > 0 && !whole && (refreshes > 1 || !frame.sync_interval)) {
    pacing.mode = frame.sync_interval ? "vsync+limiter" : "limiter";
    pacing.after = 0;
    pacing.limiter = pacing.shown = interval;
    pacing.present.display_sync = frame.sync_interval;
  } else if (vsync) {
    pacing.after = refreshes > 1.5 ? interval - refresh / 2 : 0;
    pacing.mode = pacing.after > 0 ? "vsync+after" : refreshes < 1.02 ? "vsync" : "vsync (cap dropped)";
    pacing.shown = std::max(1.0, std::ceil(pacing.after / refresh)) * refresh;
    pacing.present.display_sync = true;
  } else if (pacing.after > 0) {
    pacing.mode = "after";
  } else {
    pacing.present.display_sync = frame.sync_interval;
  }
  if (on.pace) {
    pacing.present.relay_fences = true;
    if (!(pacing.after > 0))
      pacing.present.deadline = refresh;
  }
  return pacing;
}

// the times a thread that keeps an interval sleeps until, in ns of a clock its caller reads. a late frame starts over
// from now, and an oversleep comes off the next sleep
class Cadence {
public:
  // how long to sleep before this frame, 0 for not at all. an interval of 0 or less turns it off, and the first call
  // with one only starts it
  int64_t
  Step(int64_t now, int64_t interval) {
    if (interval <= 0 || !started_) {
      started_ = interval > 0;
      deadline_ = now;
      return 0;
    }
    deadline_ += interval;
    if (deadline_ <= now) {
      deadline_ = now;
      return 0;
    }
    return deadline_ - now;
  }

  void
  Restart(int64_t now) {
    started_ = true;
    deadline_ = now;
  }

private:
  int64_t deadline_ = 0;
  bool started_ = false;
};

// runs of presents whose layer gave no drawable: nextDrawable timed out, as it can while macOS changes Spaces, or its
// drawable size is 0
class DrawableRun {
public:
  // a present asked for a drawable. true when a run begins or ends: Lost says which, Missed how many it had by then
  bool
  Asked(bool got) {
    const bool changed = lost_ == got;
    if (changed && !got)
      missed_ = 0;
    missed_ += !got;
    lost_ = !got;
    return changed;
  }

  bool
  Lost() const {
    return lost_;
  }

  uint64_t
  Missed() const {
    return missed_;
  }

private:
  bool lost_ = false;
  uint64_t missed_ = 0;
};

enum class BackgroundPolicy { Focus, Occlusion };

struct BackgroundSettings {
  // MULLION_BG_FPS: the rate in the background, and MULLION_BG_FPS_MINIMIZED: while minimized. 0 is no limit of its
  // own, so a minimized window without one is in the background like any other
  uint32_t fps = 0, fps_minimized = 0;
  // MULLION_BG_POLICY: `focus`, the background is another process's window in front, or `occlusion`, it is a window
  // nobody can see, so that a GW2 beside a small window in front keeps its rate
  BackgroundPolicy policy = BackgroundPolicy::Focus;
  bool policy_known = true;

  static uint32_t
  Rate(const std::string &text) {
    char *end = nullptr;
    auto rate = std::strtol(text.c_str(), &end, 10);
    return !text.empty() && !*end && rate > 0 && rate <= 1000 ? uint32_t(rate) : 0;
  }

  static BackgroundSettings
  Parse(const std::string &fps, const std::string &fps_minimized, std::string_view policy) {
    BackgroundSettings settings{Rate(fps), Rate(fps_minimized)};
    if (policy == "occlusion")
      settings.policy = BackgroundPolicy::Occlusion;
    else
      settings.policy_known = policy.empty() || policy == "focus";
    return settings;
  }

  bool
  any() const {
    return fps || fps_minimized;
  }
};

enum class BackgroundReason { None, Minimized, OtherProcess, NoForeground, Occluded };

inline const char *
ReasonText(BackgroundReason reason) {
  switch (reason) {
  case BackgroundReason::None:
    break;
  case BackgroundReason::Minimized:
    return "the window is minimized";
  case BackgroundReason::OtherProcess:
    return "another process's window is in front";
  case BackgroundReason::NoForeground:
    return "no window is in front";
  case BackgroundReason::Occluded:
    return "the window can't be seen";
  }
  return "in front";
}

struct BackgroundLimit {
  uint32_t fps = 0;
  BackgroundReason reason = BackgroundReason::None;

  bool operator==(const BackgroundLimit &) const = default;
};

// the rate a window may present at. `foreground` is the process of the window in front, 0 for none, and `own` this one:
// GW2's swap chain window is not the one Wine calls the foreground window, so the processes are compared.
// `holds_window(process)`, asked only about another process in front, says whether that process has the window the swap
// chain's is in or belongs to, as Steam's has for the overlay's process: it is in front together with it
template <typename HoldsWindow>
BackgroundLimit
LimitInBackground(
    const BackgroundSettings &settings, bool minimized, bool occluded, uint32_t foreground, uint32_t own,
    HoldsWindow &&holds_window
) {
  if (minimized && settings.fps_minimized)
    return {settings.fps_minimized, BackgroundReason::Minimized};
  if (!settings.fps)
    return {};
  if (settings.policy == BackgroundPolicy::Occlusion)
    return occluded ? BackgroundLimit{settings.fps, BackgroundReason::Occluded} : BackgroundLimit{};
  if (!foreground)
    return {settings.fps, BackgroundReason::NoForeground};
  if (foreground == own || holds_window(foreground))
    return {};
  return {settings.fps, BackgroundReason::OtherProcess};
}

// holds a swap chain's presents to the limit it has now
class BackgroundThrottle {
public:
  // true when the limit is another one than the last present's. its cadence starts from now
  bool
  Change(const BackgroundLimit &limit, int64_t now) {
    if (limit == limit_)
      return false;
    limit_ = limit;
    cadence_.Restart(now);
    return true;
  }

  // how long this present sleeps, in ns
  int64_t
  Step(int64_t now) {
    return limit_.fps ? cadence_.Step(now, 1'000'000'000 / limit_.fps) : 0;
  }

  const BackgroundLimit &
  Limit() const {
    return limit_;
  }

private:
  BackgroundLimit limit_;
  Cadence cadence_;
};

} // namespace mullion::gw2
