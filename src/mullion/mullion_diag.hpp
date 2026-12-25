#pragma once
#include "Metal.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include "thread.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace mullion {
class Presenter;
}

namespace mullion::diag {
// the compiler checks a flight record's format against its arguments here, which must each be 64 bits
[[gnu::format(printf, 1, 2)]] inline void
FlightFormat(const char *, ...) {}

template <typename T>
uint64_t
FlightWord(T value) {
  static_assert(sizeof(T) == sizeof(uint64_t) || std::is_pointer_v<T>);
  if constexpr (std::is_pointer_v<T>)
    return uint64_t(uintptr_t(value));
  else
    return uint64_t(value);
}

template <typename... Args>
void
Flight(const void *site, Args... args) {
  static_assert(sizeof...(Args) <= 4);
  uint64_t words[4] = {FlightWord(args)...};
  WMTFlightRecord(site, words[0], words[1], words[2], words[3]);
}

// a flight record's line in the trace log too (MULLION_TRACE_<CATEGORY>)
template <typename... Args>
void
FlightTrace(trace::Category category, const char *format, Args... args) {
  uint64_t words[4] = {FlightWord(args)...};
  trace::WriteFlight(category, format, words);
}

struct TimestampSamples {
  mullion::mutex mutex;
  mullion::condition_variable returned;
  std::vector<WMT::Reference<WMT::CounterSampleBuffer>> free;
  uint32_t made = 0;
  // the most samples Metal lets a buffer hold
  uint32_t limit = 0;

  // `metal4`: a Metal 4 counter heap in place of a counter sample buffer
  WMT::Reference<WMT::CounterSampleBuffer>
  Take(WMT::Device metal, bool wait = true, bool metal4 = false) {
    auto make = [&](uint64_t count) {
      return metal4 ? WMT::Reference<WMT::CounterSampleBuffer>(MTL4CounterHeap_new(metal, count))
                    : metal.newCounterSampleBuffer(count);
    };
    std::unique_lock<mullion::mutex> lock(mutex);
    // Metal's validation aborts on a counter heap of more ("entryCount must not be more than 4096") where Metal
    // returns none, and Metal makes none larger without it (M5 Pro, macOS 27.3)
    constexpr uint32_t most = 4096;
    if (!made)
      for (limit = 1; limit < most && make(limit * 2); limit *= 2)
        ;
    for (;;) {
      if (!free.empty()) {
        auto buffer = std::move(free.back());
        free.pop_back();
        return buffer;
      }
      if (auto buffer = make(limit)) {
        made++;
        return buffer;
      }
      if (!made || !wait)
        return {};
      if (Logger::logLevel() == LogLevel::Trace)
        TRACE("timestamps: waits for one of ", made, " sample buffers");
      returned.wait(lock);
    }
  }

  void
  Return(WMT::Reference<WMT::CounterSampleBuffer> &&buffer) {
    std::lock_guard<mullion::mutex> lock(mutex);
    free.push_back(std::move(buffer));
    returned.notify_one();
  }
};

// the bridge times its calls from the first library that profiles
// MULLION_DIAG=profile, or MULLION_TRACE_CPU (whose records go next to the trace log)
inline const bool profile =
    (env::getEnvVar("MULLION_DIAG") == "profile" || trace::On(trace::Cpu)) && (WMTDiagTimeCalls(), true);
// MULLION_D3D12_GPU_ERRORS, or MULLION_TRACE_GPU=heavy: a failed command buffer's report names its passes and what became
// of each, with the most its indirect commands asked for (the GPU records them as it runs)
inline const bool errors = !env::getEnvVar("MULLION_D3D12_GPU_ERRORS").empty() || trace::Heavy(trace::Gpu);
// MULLION_TRACE_ENCODERS, or MULLION_TRACE_PASS=heavy: every D3D11 render pass is logged with its size and draws as it is
// encoded, and D3D12 queues count their Metal encoders
inline const bool trace_encoders = !env::getEnvVar("MULLION_TRACE_ENCODERS").empty() || trace::Heavy(trace::Pass);

inline uint64_t
Nanoseconds(uint64_t ticks) {
  static const uint64_t second = [] {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return frequency.QuadPart;
  }();
  return ticks / second * 1'000'000'000 + ticks % second * 1'000'000'000 / second;
}

inline uint64_t
Now() {
  LARGE_INTEGER ticks;
  QueryPerformanceCounter(&ticks);
  return Nanoseconds(ticks.QuadPart);
}

template <typename... Fields>
std::string
Line(const char *kind, const Fields &...fields) {
  return (std::string(kind) + ... + ('\t' + str::format(fields))) + '\n';
}

inline void
Write(const std::string &lines) {
  static const auto directory = [] {
    auto given = env::getEnvVar("MULLION_DIAG_PATH");
    return given.empty() && trace::On(trace::Cpu) ? trace::Directory() : given;
  }();
  // a record that could not be written ends the profile, said once: a directory that is not there fails them all
  static std::atomic<bool> failed = false;
  if (!failed && !WMTDiagWrite(directory.c_str(), lines.data(), lines.size()) && !failed.exchange(true))
    ERR("Mullion profile: a record could not be written in ", directory, ", so the profile stops");
}

// the bridge calls that make shaders and pipelines or reach the shader cache: how many, and their time
struct CallWork {
  uint64_t count = 0, time = 0;
};
enum CallKind : uint8_t { OtherCall, ConvertCall, MetalCall, CacheCall, CallKinds };
using CallWorks = std::array<CallWork, CallKinds>;

inline CallKind
KindOfCall(std::string_view name) {
  auto has = [&](std::string_view part) { return name.find(part) != name.npos; };
  if (has("SM50"))
    return ConvertCall;
  if (has("newLibrary") || has("PipelineState") || has("newFunction"))
    return MetalCall;
  return has("CacheReader") || has("CacheWriter") ? CacheCall : OtherCall;
}

// the bridge's calls since the frame before: a 'call' line naming each code once, then 'unix' with code:count:time
inline std::string
Calls(CallWorks &works) {
  static bool named[WMTUnixCallCount];
  static CallKind kinds[WMTUnixCallCount];
  WMTDiagCall calls[WMTUnixCallCount];
  WMTDiagCallTotals(calls);
  std::string lines, totals = "unix";
  for (uint32_t code = 0; code < WMTUnixCallCount; code++) {
    if (!calls[code].count)
      continue;
    if (!std::exchange(named[code], true)) {
      lines += Line("call", code, calls[code].name);
      kinds[code] = KindOfCall(calls[code].name);
    }
    auto time = Nanoseconds(calls[code].ticks);
    works[kinds[code]].count += calls[code].count;
    works[kinds[code]].time += time;
    totals += str::format('\t', code, ':', calls[code].count, ':', time);
  }
  return lines + totals + '\n';
}

// a snapshot of the GPU's driver statistics, as the device's IORegistry entry has them: when it was asked for, how
// long that took, and whether the driver answered
inline std::string
Statistics(WMT::Device device) {
  std::string text(4096, '\0');
  auto began = Now();
  uint64_t length = 0;
  // the statistics can grow between two calls
  for (int tries = 0; tries < 4; tries++) {
    length = WMTGPUStatistics(device.handle, text.data(), text.size());
    if (length <= text.size())
      break;
    text.assign(length * 2, '\0');
    length = 0;
  }
  text.resize(length);
  return str::format("gpu\tat=", began, "\ttook=", Now() - began, "\tvalid=", int(length != 0), text, '\n');
}

// what a hitch is told from: a frame at its present, a chunk of a queue once the GPU is done with it, or a wait
struct HitchEvent {
  enum Kind : uint32_t { Frame, Chunk, Wait } kind;
  char queue[20];
  // the frame's or the chunk's, or the thread that waited
  uint64_t number;
  // a chunk's submission and completion; a frame has only its present, in `ended`
  uint64_t began, ended;
  const char *what;
  uint64_t committed, gpu_start, gpu_end, shown, shown_at, draws, passes, presents;
  // of a frame: Mullion's clock less Metal's host clock, and the events dropped before it
  int64_t offset;
  uint64_t dropped;
  CallWorks calls;

  void
  Name(std::string_view name) {
    queue[name.copy(queue, sizeof(queue) - 1)] = '\0';
  }
};

// a bounded queue that any thread pushes to without a lock or a call, and one thread pops (Vyukov's bounded MPMC
// queue): a slot's turn is the position it can be pushed at, and one more once it can be popped. a push into a full
// one is dropped, and counted
class HitchRing {
public:
  static constexpr uint64_t kEvents = 4096;

  HitchRing() {
    for (uint64_t i = 0; i < kEvents; i++)
      slots_[i].turn.store(i, std::memory_order_relaxed);
  }

  void
  Push(const HitchEvent &event) {
    auto at = head_.load(std::memory_order_relaxed);
    Slot *slot;
    for (;;) {
      slot = &slots_[at % kEvents];
      auto ahead = int64_t(slot->turn.load(std::memory_order_acquire) - at);
      if (ahead < 0) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      if (ahead > 0)
        at = head_.load(std::memory_order_relaxed);
      else if (head_.compare_exchange_weak(at, at + 1, std::memory_order_relaxed))
        break;
    }
    slot->event = event;
    slot->turn.store(at + 1, std::memory_order_release);
  }

  bool
  Pop(HitchEvent &event) {
    auto &slot = slots_[tail_ % kEvents];
    if (slot.turn.load(std::memory_order_acquire) != tail_ + 1)
      return false;
    event = slot.event;
    slot.turn.store(tail_++ + kEvents, std::memory_order_release);
    return true;
  }

  uint64_t
  Dropped() const {
    return dropped_.load(std::memory_order_relaxed);
  }

private:
  struct Slot {
    std::atomic_uint64_t turn;
    HitchEvent event;
  };
  std::unique_ptr<Slot[]> slots_ = std::make_unique<Slot[]>(kEvents);
  std::atomic_uint64_t head_ = 0, dropped_ = 0;
  uint64_t tail_ = 0;
};

// finds the hitches among a ring's events, and keeps the latest chunks and waits to say what was near each. of the
// thread that drains
class Hitches {
public:
  static constexpr uint64_t kInterval = 33'300'000;
  // the most chunks and waits a hitch names
  static constexpr size_t kChunks = 16, kWaits = 8;

  // the lines of the hitches the drain before found: by now the chunks presented in them are complete, or late
  std::string
  Drain(HitchRing &ring) {
    auto due = std::exchange(found_, {});
    HitchEvent event;
    // no more than the ring holds, however fast others push
    for (uint64_t i = 0; i < HitchRing::kEvents && ring.Pop(event); i++) {
      if (event.kind != HitchEvent::Frame) {
        auto &kept = event.kind == HitchEvent::Chunk ? chunks_ : waits_;
        if (kept.size() == HitchRing::kEvents)
          kept.pop_front();
        kept.push_back(event);
        continue;
      }
      auto [last, first] = frames_.try_emplace(event.queue, event);
      if (!first && event.ended > last->second.ended + kInterval) {
        event.began = last->second.ended;
        found_.push_back(event);
        found_.back().dropped -= last->second.dropped;
      }
      last->second = event;
    }
    std::string lines;
    for (auto &hitch : due)
      lines += Lines(hitch);
    if (auto dropped = ring.Dropped(); dropped != std::exchange(dropped_, dropped))
      lines += Line("hitch-dropped", dropped);
    return lines;
  }

private:
  std::map<std::string, HitchEvent> frames_;
  std::deque<HitchEvent> chunks_, waits_;
  std::vector<HitchEvent> found_;
  uint64_t dropped_ = 0;

  // of those that overlap the hitch, the `most` that lasted longest, in the order they came
  static std::vector<const HitchEvent *>
  Near(const std::deque<HitchEvent> &events, const HitchEvent &hitch, size_t most, size_t &omitted) {
    std::vector<const HitchEvent *> overlapping;
    for (auto &event : events)
      if (event.began <= hitch.ended && event.ended > hitch.began &&
          (event.kind == HitchEvent::Wait || !std::strcmp(event.queue, hitch.queue)))
        overlapping.push_back(&event);
    omitted = overlapping.size() > most ? overlapping.size() - most : 0;
    if (omitted) {
      auto order = overlapping;
      std::stable_sort(order.begin(), order.end(),
                       [](auto a, auto b) { return a->ended - a->began > b->ended - b->began; });
      order.resize(most);
      std::erase_if(overlapping, [&](auto event) {
        return std::find(order.begin(), order.end(), event) == order.end();
      });
    }
    return overlapping;
  }

  std::string
  Lines(const HitchEvent &hitch) const {
    size_t chunks_omitted, waits_omitted;
    auto chunks = Near(chunks_, hitch, kChunks, chunks_omitted);
    auto waits = Near(waits_, hitch, kWaits, waits_omitted);
    auto work = [&](CallKind kind) { return str::format(hitch.calls[kind].count, ':', hitch.calls[kind].time); };
    auto lines = Line("hitch", hitch.queue, hitch.number, hitch.began, hitch.ended, hitch.dropped, chunks_omitted,
                      waits_omitted, work(ConvertCall), work(MetalCall), work(CacheCall));
    for (auto chunk : chunks) {
      // on Mullion's clock, and "-" where Metal gave no time
      auto gpu = chunk->gpu_start ? str::format(int64_t(chunk->gpu_start) + hitch.offset, ':',
                                                int64_t(chunk->gpu_end) + hitch.offset)
                                  : "-";
      auto shown = chunk->shown ? str::format(chunk->shown, ':', chunk->shown_at) : "-";
      lines += Line("hitch-chunk", chunk->queue, hitch.number, chunk->number, chunk->began, chunk->committed,
                    chunk->ended, gpu, shown, chunk->passes, chunk->draws, chunk->presents);
    }
    for (auto wait : waits)
      lines += Line("hitch-wait", hitch.queue, hitch.number, wait->what, wait->number, wait->began,
                    wait->ended - wait->began);
    return lines;
  }
};

// what a profile does about once a second, on a thread of its own: it reads the GPU driver's statistics, which takes
// about a third of a millisecond, and writes the hitches found
class Background {
public:
  HitchRing ring;

  // left for the process's end, as its thread may still run then
  static Background &
  Get() {
    static Background *instance = new Background;
    return *instance;
  }

  void
  Watch(WMT::Device device) {
    std::call_once(watched_, [&] {
      NSObject_retain(device.handle);
      device_.store(device.handle, std::memory_order_release);
    });
  }

private:
  std::once_flag watched_;
  std::atomic<obj_handle_t> device_ = NULL_OBJECT_HANDLE;

  Background() {
#ifdef _WIN32
    // the thread runs this module's code, so the module stays when a program unloads it (FreeLibrary)
    HMODULE module;
    static const char here = 0;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&here), &module)) {
      WARN("Mullion profile: no GPU statistics or hitches, as its module cannot be kept loaded: ", GetLastError());
      return;
    }
#endif
    mullion::thread([this] { Run(); }).detach();
  }

  void
  Run() {
    env::setThreadName("mullion-diag");
    for (Hitches hitches;;) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      std::string lines;
      if (WMT::Device device{device_.load(std::memory_order_acquire)}; device)
        lines = Statistics(device);
      lines += hitches.Drain(ring);
      if (!lines.empty())
        Write(lines);
    }
  }
};

// MULLION_DIAG=profile, or Metal's capture: the application's debug events name the passes recorded in them
inline const bool events = profile || env::getEnvVar("MTL_CAPTURE_ENABLED") == "1";
// ends each name in an event path; names never hold it, as EventName makes control characters spaces
constexpr char kEventEnd = '\x1f';

// the name D3D12's BeginEvent gives: a wide (metadata 0) or ANSI (1) string, or a PIX event, whose format string
// is the name (pix3_win.h): 2 is PIXEventsLegacy.h's blob, WINPIX_EVENT_PIX3BLOB_V2 PIXEventsCommon.h's
inline std::string
EventName(UINT metadata, const void *data, UINT size) {
  constexpr UINT pix3blob = 2, pix3blob_v2 = 6345127;
  auto words = static_cast<const uint64_t *>(data);
  size_t count = size / sizeof(uint64_t), at = 1;
  bool ansi = metadata == 1;
  if (metadata == pix3blob || metadata == pix3blob_v2) {
    if (!count)
      return {};
    if (metadata == pix3blob)
      at++; // the color
    else {
      auto flags = words[0] >> 12 & 0xff;
      // PIX_EVENT_METADATA_HAS_COLOR: a color word follows; otherwise an index color is in the flags
      at += (flags & 0xf0) == 0xf0;
      // PIX_EVENT_METADATA_ON_CONTEXT: then the context pointer
      at += flags & 0x1;
    }
    // the string's info word, a zero word for a null string; its bit 54 says ANSI
    if (at >= count || !words[at])
      return {};
    ansi = words[at] >> 54 & 1;
    data = words + ++at;
    size = (count - at) * sizeof(uint64_t);
  } else if (metadata > 1) {
    return {};
  }
  std::string name;
  if (ansi) {
    name.assign(static_cast<const char *>(data), strnlen(static_cast<const char *>(data), size));
  } else {
    auto wide = static_cast<const WCHAR *>(data);
    name = str::fromws(std::basic_string<WCHAR>(wide, std::find(wide, wide + size / sizeof(WCHAR), 0)).c_str());
  }
  std::replace_if(name.begin(), name.end(), [](unsigned char c) { return c < ' '; }, ' ');
  return name;
}

inline void
PushEvent(std::string &path, const std::string &name) {
  path += name + kEventEnd;
}

// an end with no event open is the application's error, which ends nothing
inline void
PopEvent(std::string &path) {
  if (path.empty())
    return;
  path.pop_back();
  path.erase(path.find_last_of(kEventEnd) + 1);
}

// the events open on a command buffer as Metal debug groups, which Xcode's captures show around their passes
struct DebugGroups {
  std::string open;

  // closes the groups the path is not in, and opens its events that are not open; "" closes all
  template <typename CommandBuffer>
  void
  Enter(CommandBuffer &&cmdbuf, std::string_view path) {
    size_t kept = 0;
    for (size_t end; (end = open.find(kEventEnd, kept)) != open.npos; kept = end + 1)
      if (path.compare(kept, end + 1 - kept, open, kept, end + 1 - kept))
        break;
    for (auto i = kept; i < open.size(); i++)
      if (open[i] == kEventEnd)
        cmdbuf.popDebugGroup();
    for (size_t end; (end = path.find(kEventEnd, kept)) != path.npos; kept = end + 1) {
      std::string name(path.substr(kept, end - kept));
      cmdbuf.pushDebugGroup(WMT::String::string(name.c_str(), WMTUTF8StringEncoding));
    }
    open = path;
  }
};

// a wait of a thread for the GPU or Mullion's threads, from `began` until now: tools/mullion-diag follows a frame's
// time through the waits of the thread that presents
inline void
Waited(const char *what, uint64_t began, DWORD thread = GetCurrentThreadId()) {
  HitchEvent event{.kind = HitchEvent::Wait, .number = thread, .began = began, .ended = Now(), .what = what};
  Write(Line("span", "wait", what, thread, began, event.ended - began));
  Background::Get().ring.Push(event);
}

// the frame latency objects the application took, each with when it presented last and on which thread: a release
// that finds an object's count at zero ends a wait the application is taken to have begun at that present
struct LatencyWait {
  uint64_t presented = 0;
  DWORD thread = 0;
};
inline mullion::mutex latency_lock;
inline std::unordered_map<HANDLE, LatencyWait> latency_waits;

inline void
LatencyTaken(HANDLE semaphore) {
  std::lock_guard<mullion::mutex> lock(latency_lock);
  latency_waits.try_emplace(semaphore);
}

inline void
LatencyPresented(HANDLE semaphore) {
  std::lock_guard<mullion::mutex> lock(latency_lock);
  if (auto wait = latency_waits.find(semaphore); wait != latency_waits.end())
    wait->second = {Now(), GetCurrentThreadId()};
}

// before the release
inline void
LatencyReleased(HANDLE semaphore) {
  std::lock_guard<mullion::mutex> lock(latency_lock);
  if (auto wait = latency_waits.find(semaphore);
      wait != latency_waits.end() && wait->second.presented && !WMTDiagSemaphoreCount(semaphore))
    Waited("latency", std::exchange(wait->second.presented, 0), wait->second.thread);
}

inline void
LatencyClosed(HANDLE semaphore) {
  std::lock_guard<mullion::mutex> lock(latency_lock);
  latency_waits.erase(semaphore);
}

template <typename Queue>
void
Frame(WMT::Device device, const Queue &queue, uint64_t number) {
  static mullion::mutex lock;
  std::lock_guard<mullion::mutex> order(lock);
  // with Metal's host clock read beside it: how a Wine's QueryPerformanceCounter maps to it varies
  auto now = Now();
  uint64_t host, gpu;
  device.sampleTimestamps(host, gpu);
  HitchEvent event{.kind = HitchEvent::Frame, .number = number, .ended = now, .offset = int64_t(now - host)};
  Write(Line("frame", queue, number, now, host) + Calls(event.calls));
  auto &background = Background::Get();
  background.Watch(device);
  event.Name(str::format(queue));
  event.dropped = background.ring.Dropped();
  background.ring.Push(event);
}

template <typename Head, typename Name>
std::string
PipelineRuns(Head head, Name name) {
  std::string runs, label;
  uint64_t pipeline = 0, calls = 0, vertices = 0, indices = 0;
  auto run = [&] {
    if (!calls)
      return;
    if (!runs.empty())
      runs += '|';
    runs += str::format(label, '*', calls, '*', vertices, '*', indices);
  };
  auto set = [&](uint64_t next) {
    if (pipeline == next)
      return;
    run();
    pipeline = next;
    label = name(pipeline);
    calls = vertices = indices = 0;
  };
  for (auto cmd = (wmtcmd_base *)head.next.get(); cmd; cmd = (wmtcmd_base *)cmd->next.get()) {
    if constexpr (std::is_same_v<Head, wmtcmd_render_nop>) {
      switch (WMTRenderCommandType(cmd->type)) {
      case WMTRenderCommandSetPSO:
        set(reinterpret_cast<const wmtcmd_render_setpso *>(cmd)->pso);
        break;
      case WMTRenderCommandDraw: {
        auto draw = reinterpret_cast<const wmtcmd_render_draw *>(cmd);
        calls++;
        vertices += draw->vertex_count * draw->instance_count;
        break;
      }
      case WMTRenderCommandDrawIndexed: {
        auto draw = reinterpret_cast<const wmtcmd_render_draw_indexed *>(cmd);
        calls++;
        indices += draw->index_count * draw->instance_count;
        break;
      }
      case WMTRenderCommandDispatchThreadsPerTile:
        if (!runs.empty())
          runs += '|';
        runs += str::format("Tile:", pipeline, "*1*0*0");
        break;
      case WMTRenderCommandDrawIndirect:
      case WMTRenderCommandDrawIndexedIndirect:
      case WMTRenderCommandDrawPatches:
      case WMTRenderCommandDrawMeshThreadgroups:
      case WMTRenderCommandDrawMeshThreadgroupsIndirect:
      case WMTRenderCommandMullionGeometryDraw:
      case WMTRenderCommandMullionMeshDraw:
      case WMTRenderCommandMullionGeometryDrawIndexed:
      case WMTRenderCommandMullionGeometryDrawIndirect:
      case WMTRenderCommandMullionGeometryDrawIndexedIndirect:
      case WMTRenderCommandMullionTessellationMeshDraw:
      case WMTRenderCommandMullionTessellationMeshDrawIndexed:
      case WMTRenderCommandMullionTessellationMeshDrawIndirect:
      case WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect:
      case WMTRenderCommandExecuteCommandsInBuffer:
      // ExecuteIndirect's commands, over the range its resolver writes (d3d12_command_allocator.cpp)
      case WMTRenderCommandExecuteCommandsInBufferIndirect:
        calls++;
        break;
      default:
        break;
      }
    } else {
      switch (WMTComputeCommandType(cmd->type)) {
      case WMTComputeCommandSetPSO:
        set(reinterpret_cast<const wmtcmd_compute_setpso *>(cmd)->pso);
        break;
      case WMTComputeCommandDispatch:
      case WMTComputeCommandDispatchIndirect:
      case WMTComputeCommandDispatchThreads:
      case WMTComputeCommandDispatchPart:
      case WMTComputeCommandExecuteCommandsInBuffer:
      case WMTComputeCommandExecuteCommandsInBufferIndirect:
        calls++;
        break;
      default:
        break;
      }
    }
  }
  run();
  return runs;
}

struct ProfileBuffer {
  struct Samples {
    WMT::Reference<WMT::CounterSampleBuffer> buffer;
    uint32_t used = 0;
  };
  struct Pass {
    uint64_t id, encoding;
    const char *kind;
    std::string runs, targets;
    uint32_t buffer, first, count;
    std::string event;
  };
  uint64_t submitted = 0, committed = 0, cpu_begin = 0, gpu_begin = 0;
  uint32_t presents = 0, timestamps = 0;
  std::vector<Samples> samples;
  std::vector<Pass> passes;
  // of the chunk's last present
  Rc<Presenter> presenter;
};

// the GPU is done with a chunk. `shown` is the number of the frame its presenter showed last, 0 for none, and
// `shown_at` when
inline void
Completed(std::string_view queue, uint64_t number, const ProfileBuffer &buffer, uint64_t completed, uint64_t gpu_start,
          uint64_t gpu_end, uint64_t shown, uint64_t shown_at) {
  HitchEvent event{.kind = HitchEvent::Chunk, .number = number, .began = buffer.submitted, .ended = completed,
                   .committed = buffer.committed, .gpu_start = gpu_start, .gpu_end = gpu_end, .shown = shown,
                   .shown_at = shown_at, .passes = buffer.passes.size(), .presents = buffer.presents};
  event.Name(queue);
  // a run is name*draws*vertices*indices (PipelineRuns)
  for (auto &pass : buffer.passes)
    for (size_t run = 0, end; run < pass.runs.size(); run = end + 1) {
      end = std::min(pass.runs.find('|', run), pass.runs.size());
      if (auto count = pass.runs.find('*', run); count < end && pass.runs.compare(run, 5, "Tile:"))
        event.draws += std::strtoull(pass.runs.c_str() + count + 1, nullptr, 10);
    }
  Background::Get().ring.Push(event);
}
} // namespace mullion::diag

// a record in the flight recorder (WMTFlightRecord), always on: a printf format of 64-bit integers, at most four
#define FLIGHT(format, ...)                                                                                            \
  do {                                                                                                                 \
    static const void *const flight_site = WMTFlightSite(format);                                                      \
    if (false)                                                                                                         \
      ::mullion::diag::FlightFormat(format __VA_OPT__(, ) __VA_ARGS__);                                                \
    ::mullion::diag::Flight(flight_site __VA_OPT__(, ) __VA_ARGS__);                                                   \
  } while (0)

// a flight record that is also a line of the trace log when MULLION_TRACE_<CATEGORY> turns its category on
// (FLIGHT_IN), or makes it heavy (FLIGHT_HEAVY: the records of every submission, command buffer or present)
#define FLIGHT_IN(category, format, ...)                                                                               \
  do {                                                                                                                 \
    FLIGHT(format __VA_OPT__(, ) __VA_ARGS__);                                                                         \
    if (::mullion::trace::On(::mullion::trace::category))                                                             \
      ::mullion::diag::FlightTrace(::mullion::trace::category, format __VA_OPT__(, ) __VA_ARGS__);                     \
  } while (0)

#define FLIGHT_HEAVY(category, format, ...)                                                                            \
  do {                                                                                                                 \
    FLIGHT(format __VA_OPT__(, ) __VA_ARGS__);                                                                         \
    if (::mullion::trace::Heavy(::mullion::trace::category))                                                          \
      ::mullion::diag::FlightTrace(::mullion::trace::category, format __VA_OPT__(, ) __VA_ARGS__);                     \
  } while (0)
