// contract: Present waits 33 ms for a covered window and 100 ms for a minimized one, looks at a minimized one every
// 16 ms at most, stops as soon as the window is seen again, and does not wait at all for one that is seen, whichever
// window has the focus (mullion_window.hpp). the window and the bridge are fakes here, on a clock of their own
#include <windows.h>
#include <cstdint>
#include <cstdio>

static struct {
  bool iconic, occluded;
  uint32_t time, restored_at, seen_at, longest;
} window;

static void
Pass(uint32_t ms) {
  window.time += ms;
  window.longest = ms > window.longest ? ms : window.longest;
  if (window.time >= window.restored_at)
    window.iconic = false;
}

typedef void *DPI_AWARENESS_CONTEXT;
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 nullptr
enum { GA_ROOT = 2, SM_CXSCREEN = 0, SM_CYSCREEN = 1 };
static DPI_AWARENESS_CONTEXT SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT) { return nullptr; }
static HWND GetAncestor(HWND hwnd, int) { return hwnd; }
static void GetClientRect(HWND, RECT *) {}
static void GetWindowRect(HWND, RECT *) {}
static void MapWindowPoints(HWND, HWND, POINT *, int) {}
static int GetSystemMetrics(int) { return 0; }
static bool IsIconic(HWND) { return window.iconic; }
static void Sleep(uint32_t ms) { Pass(ms); }

#include "../../src/mullion/mullion_window.hpp"

bool MetalView_setPlacement(obj_handle_t, const WMTWindowPlacement *) { return true; }
bool MetalView_isOccluded(obj_handle_t) { return window.occluded; }
// the bridge's: woken when the view is seen (mullion_occlusion.h)
bool
MetalView_waitUntilVisible(obj_handle_t, uint32_t ms) {
  if (window.occluded && window.seen_at <= window.time + ms) {
    Pass(window.seen_at - window.time);
    window.occluded = false;
  } else if (window.occluded) {
    Pass(ms);
  }
  return !window.occluded;
}

static int failures;

static void
expect(const char *what, bool iconic, bool occluded, bool view, uint32_t restored_at, uint32_t seen_at, uint32_t waits) {
  window = {iconic, occluded, 0, restored_at, seen_at, 0};
  WMT::Object metal_view{view ? 1u : 0u};
  if (mullion::isWindowOccluded(metal_view, iconic))
    mullion::waitWindowVisible(HWND(1), metal_view);
  if (window.time != waits || (iconic && window.longest > 16))
    failures++, std::printf("wrong: %s: waited %u ms, %u at once\n", what, window.time, window.longest);
}

int
main() {
  const uint32_t never = ~0u;
  // the focus has no part in it: a window beside the focused one is neither
  expect("seen", false, false, true, never, never, 0);
  expect("seen, through GDI", false, false, false, never, never, 0);
  expect("covered", false, true, true, never, never, 33);
  expect("covered, then seen", false, true, true, never, 5, 5);
  expect("minimized", true, true, true, never, never, 100);
  expect("minimized, macOS not saying so", true, false, true, never, never, 100);
  expect("minimized, through GDI", true, false, false, never, never, 100);
  expect("minimized, then seen", true, true, true, never, 21, 21);
  expect("minimized, then restored behind another", true, true, true, 40, never, 48);
  expect("minimized, then restored through GDI", true, false, false, 40, never, 48);
  // a window restored since Present looked at it
  window = {false, false, 0, never, never, 0};
  mullion::waitWindowVisible(HWND(1), WMT::Object{1});
  if (window.time)
    failures++, std::printf("wrong: restored already: waited %u ms\n", window.time);
  std::printf(failures ? "failed\n" : "passed\n");
  return failures != 0;
}
