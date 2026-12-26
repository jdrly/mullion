// what mullion_diag.hpp calls only while profiling
#pragma once
#include <windows.h>

inline BOOL
QueryPerformanceFrequency(LARGE_INTEGER *frequency) {
  frequency->QuadPart = 1;
  return true;
}
inline BOOL
QueryPerformanceCounter(LARGE_INTEGER *ticks) {
  ticks->QuadPart = 0;
  return true;
}
inline DWORD
GetCurrentThreadId() {
  return 0;
}
