// contract: Direct3D 12's passes and those of mullion_context.hpp are types of their own (C++ [basic.def.odr]): their
// objects are linked into one DLL, which keeps one of each inline function of a name. a name both headers give a type
// is an error in here, where one file has both
#include <windows.h>
#include <cstdio>
#include <type_traits>
// mullion_diag.hpp's, which only a Windows compiler knows
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
DWORD GetCurrentThreadId();
#include "../../src/mullion/mullion_context.hpp"
// ray tracing's, newer than the native d3d12.h
struct D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC {};
struct D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC {};
enum D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE {};
#include "../../src/d3d12/d3d12_command_encoder.hpp"

// ArgumentEncodingContext's are not in a namespace of their own, so only Direct3D 12's have a second name
static_assert(std::is_base_of_v<mullion::d3d12::EncoderData, mullion::d3d12::RenderEncoderData>);
static_assert(!std::is_base_of_v<mullion::d3d12::EncoderData, mullion::SignalEventData>);

// what mullion_diag.hpp's variables start from
void
WMTDiagTimeCalls() {}
std::string
mullion::env::getEnvVar(const char *) {
  return {};
}
const mullion::trace::Mask &
mullion::trace::Get() {
  static const Mask none;
  return none;
}

int
main() {
  std::puts("passed");
}
