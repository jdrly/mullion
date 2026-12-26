// contract: a profile reads the GPU driver's statistics about once a second on a thread of its own, never on one that
// records frames, and says when it read them and whether the driver answered (mullion_diag.hpp). the bridge and the
// clock are fakes here
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

// the clock counts nanoseconds, and moves when a test says so
static std::atomic<uint64_t> now = 1'000'000'000;
inline BOOL
QueryPerformanceFrequency(LARGE_INTEGER *frequency) {
  frequency->QuadPart = 1'000'000'000;
  return true;
}
inline BOOL
QueryPerformanceCounter(LARGE_INTEGER *ticks) {
  ticks->QuadPart = now;
  return true;
}
inline DWORD
GetCurrentThreadId() {
  return 7;
}

#include "../../src/mullion/mullion_diag.hpp"
#include <chrono>
#include <mutex>
#include <set>
#include <thread>

using namespace mullion;
using namespace mullion::diag;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)

static constexpr obj_handle_t kDevice = 1;
static std::mutex fake;
static std::string written;
static std::set<std::thread::id> writers, readers;
static std::vector<std::chrono::steady_clock::time_point> reads;
static int references = 0;

uint32_t
WMTDiagWrite(const char *, const char *lines, uint64_t length) {
  std::lock_guard lock(fake);
  written.append(lines, length);
  if (std::string_view(lines, length).starts_with("gpu"))
    writers.insert(std::this_thread::get_id());
  return 1;
}
void
WMTDiagCallTotals(WMTDiagCall calls[WMTUnixCallCount]) {
  std::fill_n(calls, uint32_t(WMTUnixCallCount), WMTDiagCall{});
}
void
MTLDevice_sampleTimestamps(obj_handle_t, uint64_t *cpu, uint64_t *gpu) {
  *cpu = *gpu = now;
}
// the driver answers the first read, with more than the caller's buffer holds, and no other
uint64_t
WMTGPUStatistics(obj_handle_t device, char *buffer, uint64_t size) {
  static const std::string text = "\tDevice Utilization %=42\tlong=" + std::string(5000, '1');
  std::lock_guard lock(fake);
  EXPECT(device == kDevice && references == 1);
  readers.insert(std::this_thread::get_id());
  static bool answered = false;
  if (answered) {
    reads.push_back(std::chrono::steady_clock::now());
    return 0;
  }
  if (size < text.size())
    return text.size();
  answered = true;
  reads.push_back(std::chrono::steady_clock::now());
  std::memcpy(buffer, text.data(), text.size());
  return text.size();
}
void
NSObject_retain(obj_handle_t) {
  std::lock_guard lock(fake);
  references++;
}
void
NSObject_release(obj_handle_t) {}
void
WMTDiagTimeCalls() {}
std::string
env::getEnvVar(const char *) {
  return {};
}
void
env::setThreadName(const std::string &) {}
void
mullion::Logger::err(const std::string &) {}
void
mullion::Logger::warn(const std::string &) {}
const trace::Mask &
mullion::trace::Get() {
  static const Mask off{};
  return off;
}
std::string
mullion::trace::Directory() {
  return {};
}

static size_t
Count(const std::string &text, std::string_view part) {
  size_t count = 0;
  for (size_t at = 0; (at = text.find(part, at)) != text.npos; at += part.size())
    count++;
  return count;
}

static void
Profiled() {
  auto began = std::chrono::steady_clock::now();
  uint64_t number = 0;
  auto frame = [&](uint64_t after) {
    now += after;
    Frame(WMT::Device{kDevice}, std::string("d3d12:1"), ++number);
  };
  // frames as fast as a game's, for a little over three snapshots
  while (std::chrono::steady_clock::now() - began < std::chrono::milliseconds(3500)) {
    frame(1000);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::lock_guard lock(fake);
  EXPECT(number > 300);
  EXPECT(reads.size() >= 2 && reads.size() <= 3);
  for (size_t i = 1; i < reads.size(); i++)
    EXPECT(reads[i] - reads[i - 1] >= std::chrono::seconds(1));
  EXPECT(readers.size() == 1 && !readers.count(std::this_thread::get_id()) && writers == readers);
  EXPECT(Count(written, "frame\t") == number);
  EXPECT(Count(written, "\tvalid=1\tDevice Utilization %=42\tlong=1") == 1);
  EXPECT(Count(written, "\tvalid=0\n") == reads.size() - 1);
}

int
main() {
  Profiled();
  std::printf("passed: host_diag_background\n");
  std::fflush(stdout);
  // the profile's thread runs until the process ends
  std::_Exit(0);
}
