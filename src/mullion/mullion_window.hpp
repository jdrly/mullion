#pragma once

#include "Metal.hpp"
#include "winemetal.h"
#include <algorithm>
#include <cstring>
#include <windows.h>

namespace mullion {

// where a window's client area is (WMTWindowPlacement), in pixels no DPI awareness has scaled
inline WMTWindowPlacement
windowPlacement(HWND hWindow) {
  auto awareness = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  auto top_level = GetAncestor(hWindow, GA_ROOT);
  RECT client{}, around{}, win_rect{};
  GetClientRect(hWindow, &client);
  GetClientRect(top_level, &around);
  GetWindowRect(top_level, &win_rect);
  MapWindowPoints(hWindow, top_level, reinterpret_cast<POINT *>(&client), 2);
  WMTWindowPlacement placement{
      (uint64_t)(uintptr_t)top_level,
      client.left,
      client.top,
      client.right - client.left,
      client.bottom - client.top,
      around.right,
      around.bottom,
      win_rect.right - win_rect.left,
      win_rect.bottom - win_rect.top,
      (uint32_t)GetSystemMetrics(SM_CXSCREEN),
      (uint32_t)GetSystemMetrics(SM_CYSCREEN),
  };
  SetThreadDpiAwarenessContext(awareness);
  return placement;
}

// keeps a Metal view where its window's client area is, for a Wine whose views do not follow their windows
class WindowFollower {
public:
  // the placement to make the window's view with
  WMTWindowPlacement
  placement(HWND hWindow) {
    return placement_ = windowPlacement(hWindow);
  }
  // after the view is made, and before each frame is presented
  void
  follow(HWND hWindow, WMT::Object view, bool created = false) {
    if (created)
      follows_ = view && WMT::SetMetalViewPlacement(view, placement_);
    if (!follows_)
      return;
    if (IsIconic(hWindow))
      return;
    auto now = windowPlacement(hWindow);
    if (now.width <= 0 || now.height <= 0)
      return;
    if (!memcmp(&now, &placement_, sizeof(now)))
      return;
    placement_ = now;
    WMT::SetMetalViewPlacement(view, now);
  }

private:
  WMTWindowPlacement placement_{};
  bool follows_ = false;
};

// how long a Present of a window nobody sees waits for it to be seen
constexpr uint32_t kOccludedWaitMs = 33, kMinimizedWaitMs = 100;

inline bool
isWindowOccluded(WMT::Object view, bool minimized) {
  return minimized || (view && WMT::IsMetalViewOccluded(view));
}

// macOS wakes the wait when the view is seen again; a restore Wine alone knows of is polled for
inline void
waitWindowVisible(HWND hWindow, WMT::Object view) {
  if (!IsIconic(hWindow)) {
    WMT::WaitMetalViewVisible(view, kOccludedWaitMs);
    return;
  }
  for (uint32_t waited = 0; waited < kMinimizedWaitMs && IsIconic(hWindow);) {
    uint32_t step = std::min<uint32_t>(kMinimizedWaitMs - waited, 16);
    if (!WMT::IsMetalViewOccluded(view))
      Sleep(step);
    else if (WMT::WaitMetalViewVisible(view, step))
      return;
    waited += step;
  }
}

} // namespace mullion
