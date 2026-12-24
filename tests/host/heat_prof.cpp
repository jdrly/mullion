// contract: with WINE_HEAT_PROF_HITCH unset or empty the bridge looks up no profiler, reads no clock and reports
// nothing. with it, each Present after a thread's first reports the time since the last as a Direct3D 12 frame, without
// the bridge's own wait before it (mullion_heat_prof.h)
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <thread>
#include <time.h>
#include <vector>

static int lookups, clocks;
static const char *symbol = "heat_prof_frame";
static uint64_t now = 1000;

static void *
Lookup(void *handle, const char *) {
  lookups++;
  return dlsym(handle, symbol);
}

static uint64_t
Clock() {
  clocks++;
  return now += 10;
}

#undef CLOCK_UPTIME_RAW
#define CLOCK_UPTIME_RAW
#define clock_gettime_nsec_np Clock
#define dlsym Lookup
#include "unix/mullion_heat_prof.h"
#undef dlsym

struct Frame {
  uint64_t begin, end;
  uint32_t flags;
  bool operator==(const Frame &) const = default;
};
static std::vector<Frame> frames;

extern "C" __attribute__((visibility("default"), used)) void
heat_prof_frame(uint64_t begin_ns, uint64_t end_ns, uint32_t flags) {
  frames.push_back({begin_ns, end_ns, flags});
}

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

int
main() {
  unsetenv("WINE_HEAT_PROF_HITCH");
  WMTHeatProfInit();
  EXPECT(!WMTHeatProfPresented(true));
  setenv("WINE_HEAT_PROF_HITCH", "", 1);
  WMTHeatProfInit();
  EXPECT(!WMTHeatProfPresented(true) && !WMTHeatProfPresented(false));
  EXPECT(!lookups && !clocks && frames.empty());

  // a Wine without the profiler
  setenv("WINE_HEAT_PROF_HITCH", "1", 1);
  symbol = "heat_prof_frame_of_another_wine";
  WMTHeatProfInit();
  EXPECT(lookups == 1 && !WMTHeatProfPresented(true) && !clocks);

  symbol = "heat_prof_frame";
  WMTHeatProfInit();
  EXPECT(lookups == 2);
  EXPECT(WMTHeatProfPresented(true) && frames.empty());
  EXPECT(WMTHeatProfPresented(true) && WMTHeatProfPresented(true));
  EXPECT((frames == std::vector<Frame>{{1010, 1020, 2}, {1020, 1030, 2}}));
  // a hidden window's wait, from 1030 to 1040
  EXPECT(WMTHeatProfPresented(false) && frames.size() == 2);
  EXPECT(WMTHeatProfPresented(true) && frames.size() == 3 && (frames[2] == Frame{1040, 1050, 2}));
  // another thread's frames are its own
  std::thread([] { WMTHeatProfPresented(true), WMTHeatProfPresented(true); }).join();
  EXPECT(frames.size() == 4 && (frames[3] == Frame{1060, 1070, 2}));
  EXPECT(WMTHeatProfPresented(true) && (frames[4] == Frame{1050, 1080, 2}));
  std::printf("passed\n");
}
