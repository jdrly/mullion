#pragma once

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

// the hitch profiler of my Wine fork, whose ntdll.so exports heat_prof_frame when it has one: the thread that presents
// gives it each frame's begin and end, in nanoseconds of CLOCK_UPTIME_RAW. WINE_HEAT_PROF_HITCH, Wine's own variable,
// turns it on, and without it nothing here looks a symbol up or reads a clock
#define WMT_HEAT_PROF_D3D12 2u

typedef void (*WMTHeatProfFrame)(uint64_t begin_ns, uint64_t end_ns, uint32_t flags);

// set before the bridge's first call
static WMTHeatProfFrame heat_prof_frame_hook;

static inline void
WMTHeatProfInit(void) {
  const char *hitch = getenv("WINE_HEAT_PROF_HITCH");
  if (hitch && *hitch)
    heat_prof_frame_hook = (WMTHeatProfFrame)dlsym(RTLD_DEFAULT, "heat_prof_frame");
}

// a frame begins where the calling thread's last one ended. `report` false only begins one, after a wait of the
// bridge's own that is no frame's. false when nothing takes the frames
static inline bool
WMTHeatProfPresented(bool report) {
  static __thread uint64_t begin_ns;
  if (!heat_prof_frame_hook)
    return false;
  uint64_t end_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (report && begin_ns)
    heat_prof_frame_hook(begin_ns, end_ns, WMT_HEAT_PROF_D3D12);
  begin_ns = end_ns;
  return true;
}
