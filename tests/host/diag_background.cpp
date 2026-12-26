// contract: a profile reads the GPU driver's statistics about once a second on a thread of its own, never on one that
// records frames, and says when it read them and whether the driver answered; a presented interval over 33.3 ms is
// written with what was near it, by that thread too; and recording takes no lock that a full buffer could hold: what
// does not fit is dropped and counted (mullion_diag.hpp). the bridge and the clock are fakes here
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
#include "stub_diag.hpp"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>
#include <thread>

// a chunk's profile only holds it
class mullion::Presenter : public RcObject {};

using namespace mullion;
using namespace mullion::diag;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)

static constexpr obj_handle_t kDevice = 1;
// Metal's host clock is behind the fake one by this much
static constexpr uint64_t kOffset = 500;
static std::mutex fake;
static std::string written;
static std::set<std::thread::id> writers, readers;
static std::vector<std::chrono::steady_clock::time_point> reads;
static int references = 0;
// the statistics are read and their line isn't written yet
static bool unwritten = false;
static std::condition_variable wrote;

uint32_t
WMTDiagWrite(const char *, const char *lines, uint64_t length) {
  std::lock_guard lock(fake);
  written.append(lines, length);
  if (std::string_view(lines, length).starts_with("gpu")) {
    writers.insert(std::this_thread::get_id());
    unwritten = false;
    wrote.notify_all();
  }
  return 1;
}
void
WMTDiagCallTotals(WMTDiagCall calls[WMTUnixCallCount]) {
  std::fill_n(calls, uint32_t(WMTUnixCallCount), WMTDiagCall{});
  calls[1] = {2, 30, "_SM50Compile"};
  calls[2] = {1, 40, "_MTLDevice_newRenderPipelineState"};
  calls[3] = {5, 50, "_CacheReader_get"};
  calls[4] = {9, 60, "_MTLCommandBuffer_commit"};
}
void
MTLDevice_sampleTimestamps(obj_handle_t, uint64_t *cpu, uint64_t *gpu) {
  *cpu = *gpu = now - kOffset;
}
// the driver answers the first read, with more than the caller's buffer holds, and no other
uint64_t
WMTGPUStatistics(obj_handle_t device, char *buffer, uint64_t size) {
  static const std::string text = "\tDevice Utilization %=42\tlong=" + std::string(5000, '1');
  std::lock_guard lock(fake);
  EXPECT(device == kDevice && references == 1);
  readers.insert(std::this_thread::get_id());
  unwritten = true;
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
env::setThreadName(const std::string &) {}

static HitchEvent
Present(const char *queue, uint64_t number, uint64_t at, uint64_t dropped = 0) {
  HitchEvent event{.kind = HitchEvent::Frame, .number = number, .ended = at, .dropped = dropped};
  event.Name(queue);
  return event;
}
static HitchEvent
ChunkOf(const char *queue, uint64_t number, uint64_t submitted, uint64_t completed) {
  HitchEvent event{.kind = HitchEvent::Chunk, .number = number, .began = submitted, .ended = completed};
  event.Name(queue);
  return event;
}
static size_t
Count(const std::string &text, std::string_view part) {
  size_t count = 0;
  for (size_t at = 0; (at = text.find(part, at)) != text.npos; at += part.size())
    count++;
  return count;
}

static void
Ring() {
  HitchRing ring;
  HitchEvent event;
  EXPECT(!ring.Pop(event));
  // twice around, so slots are used again
  for (int turn = 0; turn < 2; turn++) {
    for (uint64_t i = 0; i < HitchRing::kEvents + 10; i++)
      ring.Push({.number = i});
    EXPECT(ring.Dropped() == 10u * (turn + 1));
    for (uint64_t i = 0; i < HitchRing::kEvents; i++)
      EXPECT(ring.Pop(event) && event.number == i);
    EXPECT(!ring.Pop(event));
  }
}

// each event is popped once, whole and in its thread's order, or counted as dropped
static void
Threads() {
  constexpr uint64_t kThreads = 3, kPushes = 100'000;
  HitchRing ring;
  std::atomic<uint64_t> pushing = kThreads;
  std::vector<std::thread> threads;
  for (uint64_t thread = 0; thread < kThreads; thread++)
    threads.emplace_back([&, thread] {
      for (uint64_t i = 1; i <= kPushes; i++)
        ring.Push({.number = thread, .began = i, .presents = ~i});
      pushing--;
    });
  uint64_t popped = 0, last[kThreads] = {};
  HitchEvent event;
  for (bool done = false;;) {
    if (ring.Pop(event)) {
      popped++;
      EXPECT(event.number < kThreads && event.presents == ~event.began && event.began > last[event.number]);
      last[event.number] = event.began;
    } else if (done) {
      break;
    } else {
      done = !pushing;
    }
  }
  for (auto &thread : threads)
    thread.join();
  EXPECT(popped + ring.Dropped() == kThreads * kPushes);
}

static void
Intervals() {
  constexpr uint64_t ms = 1'000'000, limit = 33'300'000;
  HitchRing ring;
  Hitches hitches;
  ring.Push(Present("a", 1, 100 * ms));
  // at the limit, which is none; past it; and another queue's first, which has no interval
  ring.Push(Present("a", 2, 100 * ms + limit));
  ring.Push(Present("b", 1, 500 * ms));
  ring.Push(Present("a", 3, 100 * ms + 2 * limit + 1));
  EXPECT(hitches.Drain(ring).empty());
  // the hitch's chunk completes after the drain that found it. Metal gave no time, and nothing was shown
  ring.Push(ChunkOf("a", 3, 100 * ms + 2 * limit, 190 * ms));
  ring.Push(ChunkOf("b", 3, 100 * ms + 2 * limit, 190 * ms));
  auto lines = hitches.Drain(ring);
  EXPECT(lines == "hitch\ta\t3\t133300000\t166600001\t0\t0\t0\t0:0\t0:0\t0:0\n"
                  "hitch-chunk\ta\t3\t3\t166600000\t0\t190000000\t-\t-\t0\t0\t0\n");
  EXPECT(hitches.Drain(ring).empty());

  // what is near is bounded: the longest stay, in the order they came, and the others are counted
  ring.Push(Present("a", 4, 190 * ms));
  ring.Push(Present("a", 5, 300 * ms));
  for (uint64_t i = 0; i < 20; i++) {
    ring.Push(ChunkOf("a", 100 + i, 210 * ms, 220 * ms + i));
    ring.Push({.kind = HitchEvent::Wait, .number = i, .began = 210 * ms, .ended = 220 * ms + i, .what = "cpu"});
  }
  // over before the hitch began, and begun after it ended
  ring.Push(ChunkOf("a", 200, 100 * ms, 190 * ms));
  ring.Push(ChunkOf("a", 201, 301 * ms, 400 * ms));
  EXPECT(hitches.Drain(ring).empty());
  lines = hitches.Drain(ring);
  EXPECT(lines.starts_with("hitch\ta\t5\t190000000\t300000000\t0\t4\t12\t") && Count(lines, "hitch\t") == 1);
  EXPECT(Count(lines, "hitch-chunk") == Hitches::kChunks && Count(lines, "hitch-wait") == Hitches::kWaits);
  EXPECT(lines.find("\ta\t5\t104\t") < lines.find("\ta\t5\t119\t") && lines.find("\ta\t5\t103\t") == lines.npos);
  EXPECT(lines.find("\tcpu\t12\t") != lines.npos && lines.find("\tcpu\t11\t") == lines.npos);

  // a hitch over dropped events says so, and the count is written when it changes
  ring.Push(Present("a", 6, 400 * ms, 3));
  hitches.Drain(ring);
  EXPECT(hitches.Drain(ring).starts_with("hitch\ta\t6\t300000000\t400000000\t3\t"));
  for (uint64_t i = 0; i < HitchRing::kEvents + 2; i++)
    ring.Push({.kind = HitchEvent::Wait, .number = i, .what = "cpu"});
  EXPECT(hitches.Drain(ring) == "hitch-dropped\t2\n");
  EXPECT(hitches.Drain(ring).empty());
}

static void
Profiled() {
  auto began = std::chrono::steady_clock::now();
  uint64_t number = 0;
  auto frame = [&](uint64_t after) {
    now += after;
    Frame(WMT::Device{kDevice}, std::string("d3d11:1"), ++number);
  };
  frame(0);
  // 60 ms, with a wait and two passes in its chunk
  auto start = now.load();
  now += 10'000'000;
  Waited("latency", start + 1'000'000);
  frame(50'000'000);
  ProfileBuffer buffer;
  buffer.submitted = start + 60'000'000;
  buffer.committed = start + 61'000'000;
  buffer.presents = 1;
  buffer.passes.push_back({.runs = "Render:1*2*6*0|Tile:9*1*0*0|Render:2*30*0*9"});
  buffer.passes.push_back({.runs = ""});
  buffer.passes.push_back({.runs = "Compute:3*4*0*0"});
  Completed("d3d11:1", 2, buffer, start + 70'000'000, start + 62'000'000 - kOffset, start + 69'000'000 - kOffset, 1,
            start + 5'000'000);
  // frames as fast as a game's, for a little over three snapshots
  while (std::chrono::steady_clock::now() - began < std::chrono::milliseconds(3500)) {
    frame(1000);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::unique_lock lock(fake);
  EXPECT(wrote.wait_for(lock, std::chrono::seconds(10), [] { return !unwritten; }));
  EXPECT(number > 300);
  EXPECT(reads.size() >= 2 && reads.size() <= 3);
  for (size_t i = 1; i < reads.size(); i++)
    EXPECT(reads[i] - reads[i - 1] >= std::chrono::seconds(1));
  EXPECT(readers.size() == 1 && !readers.count(std::this_thread::get_id()) && writers == readers);
  EXPECT(Count(written, "frame\t") == number);
  EXPECT(Count(written, "\tvalid=1\tDevice Utilization %=42\tlong=1") == 1);
  EXPECT(Count(written, "\tvalid=0\n") == reads.size() - 1);
  auto hitch = str::format("hitch\td3d11:1\t2\t", start, '\t', start + 60'000'000, "\t0\t0\t0\t2:30\t1:40\t5:50\n",
                           "hitch-chunk\td3d11:1\t2\t2\t", start + 60'000'000, '\t', start + 61'000'000, '\t',
                           start + 70'000'000, '\t', start + 62'000'000, ':', start + 69'000'000, "\t1:",
                           start + 5'000'000, "\t3\t36\t1\n", "hitch-wait\td3d11:1\t2\tlatency\t7\t", start + 1'000'000,
                           "\t9000000\n");
  EXPECT(Count(written, hitch) == 1 && Count(written, "hitch\t") == 1);
}

int
main() {
  Ring();
  Threads();
  Intervals();
  Profiled();
  std::printf("passed: host_diag_background\n");
  std::fflush(stdout);
  // the profile's thread runs until the process ends
  std::_Exit(0);
}
