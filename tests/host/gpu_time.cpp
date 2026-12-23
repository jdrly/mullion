// contract: HITCH's gpuMs has the GPU time of every command buffer Metal completes, once: read by the completion thread
// when the status has come by then, else when SettleFeedback reads it, on Metal 3 and 4. one the GPU failed adds
// nothing, and `unsettled` says how many are still to come. the queue's own code, copied out by gpu_time.sh
#include "../../src/mullion/mullion_hitch.hpp"
#include <cstdio>
#include <mutex>
#include <vector>

using namespace mullion;

const bool mullion::stats::on = true;

static unsigned failures = 0;

static void
check(bool ok, const std::string &what) {
  if (!ok)
    failures++, std::printf("failed: %s\n", what.c_str());
}

enum WMTCommandBufferStatus {
  WMTCommandBufferStatusCommitted = 2,
  WMTCommandBufferStatusScheduled,
  WMTCommandBufferStatusCompleted,
  WMTCommandBufferStatusError,
};
enum class RemovalCause { GPUError };
constexpr bool SUCCEEDED(int hr) { return hr >= 0; }

// a command buffer, whose times Metal gives once it has completed
struct Work {
  WMTCommandBufferStatus status = WMTCommandBufferStatusScheduled;
  uint64_t start = 0, end = 0;
};
struct CommandBuffer {
  struct Feedback {
    uint64_t gpu_start, gpu_end;
  };
  Work *work;
  WMTCommandBufferStatus status() { return work->status; }
  void waitUntilCompleted() { work->status = WMTCommandBufferStatusCompleted; }
  uint64_t gpuStartTime() { return given() ? work->start : 0; }
  uint64_t gpuEndTime() { return given() ? work->end : 0; }
  Feedback feedback() { return {gpuStartTime(), gpuEndTime()}; }
  bool given() { return work->status == WMTCommandBufferStatusCompleted; }
};

struct Device {
  unsigned lost = 0;
  int RemovedReason() { return 0; }
  void LoseDevice(RemovalCause) { lost++; }
};

template <bool Metal4> struct Queue {
  using MetalCommandBuffer = CommandBuffer;
  Device device, *device_ = &device;
  std::mutex feedback_mutex_;
  std::vector<std::pair<MetalCommandBuffer, uint64_t>> unsettled_;

  void ReportGPUError(uint64_t, MetalCommandBuffer &, bool) {}

#include "count.inc"
#include "settle.inc"

  // the completion thread, once the queue's event says the work of `work` is done
  void
  Complete(Work &work, uint64_t internal_seq) {
    struct {
      MetalCommandBuffer cmdbuf;
    } inflight{{&work}};
    const auto status = inflight.cmdbuf.status();
#include "completed.inc"
#include "unsettled.inc"
    SettleFeedback(false);
  }
};

constexpr uint64_t kMs = 1'000'000;

template <bool Metal4>
static void
Run(const std::string &api) {
  auto &counters = hitch::counters;
  counters.gpu_ns = 0, counters.unsettled = 0;
  hitch::Frames frames;
  uint64_t now = 0;
  auto line = [&] {
    check(frames.End(now += 60 * kMs, {}, {}, hitch::Read(), hitch::kDefaultMs), "a 60 ms frame has a line");
    return frames.HitchLine({});
  };
  frames.End(now, {}, {}, hitch::Read(), hitch::kDefaultMs);
  Queue<Metal4> queue;

  Work early{WMTCommandBufferStatusCompleted, 100 * kMs, 103 * kMs};
  queue.Complete(early, 1);
  check(counters.gpu_ns == 3 * kMs, api + ": a buffer completed by then counts at once");

  Work late{WMTCommandBufferStatusScheduled, 103 * kMs, 110 * kMs};
  queue.Complete(late, 2);
  check(counters.gpu_ns == 3 * kMs && counters.unsettled == 1, api + ": a late buffer is unsettled");
  auto before = line();
  check(before.find(" gpuMs=3.0 ") != std::string::npos && before.find(" unsettled=1 | at=") != std::string::npos,
        api + ": the line says a time is to come: " + before);

  late.status = WMTCommandBufferStatusCompleted;
  Work next{WMTCommandBufferStatusCompleted, 110 * kMs, 112 * kMs};
  queue.Complete(next, 3);
  check(counters.gpu_ns == 12 * kMs, api + ": the late buffer's 7 ms are counted");
  check(counters.unsettled == 0 && queue.unsettled_.empty(), api + ": nothing is left unsettled");
  auto after = line();
  check(after.find(" gpuMs=9.0 ") != std::string::npos && after.find("unsettled") == std::string::npos,
        api + ": the late time is in the frame it came in: " + after);
  queue.SettleFeedback(true);
  check(counters.gpu_ns == 12 * kMs, api + ": and is counted once");

  Work failed{WMTCommandBufferStatusScheduled, 112 * kMs, 120 * kMs};
  queue.Complete(failed, 4);
  failed.status = WMTCommandBufferStatusError;
  queue.SettleFeedback(false);
  check(counters.gpu_ns == 12 * kMs && counters.unsettled == 0 && queue.device.lost == 1,
        api + ": a late buffer the GPU failed counts nothing and loses the device");
}

int
main() {
  Run<false>("Metal 3");
  Run<true>("Metal 4");
  std::printf(failures ? "%u failed\n" : "passed\n", failures);
  return failures ? 1 : 0;
}
