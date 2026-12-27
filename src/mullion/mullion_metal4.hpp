#pragma once

#include "Metal.hpp"
#include "mullion_residency.hpp"
#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

// D3D11's work and its presents on a Metal 4 command queue (CommandQueue). a MetalFX scaler that only Metal 3 has runs
// on a Metal 3 queue, and shared events order the two queues' work
namespace mullion {

// the GPU time of a chunk's command buffers, from the first one's start to the last one's end. one that had nothing to
// run has no times (0) and takes no part
struct GpuSpan {
  uint64_t start = 0, end = 0;

  void
  Add(uint64_t from, uint64_t to) {
    if (!from)
      return;
    start = start ? std::min(start, from) : from;
    end = std::max(end, to);
  }
};

// a Metal 4 counter heap has ticks where Metal 3 samples nanoseconds, and 0 where nothing was written, which Metal 3
// has ~0 for. in parts, as 32-bit builds have no 128-bit integer
inline uint64_t
TimestampNanoseconds(uint64_t ticks, uint64_t frequency) {
  constexpr uint64_t second = 1'000'000'000;
  if (!ticks || !~ticks)
    return ~uint64_t(0);
  if (!frequency)
    return ticks;
  return ticks / frequency * second + ticks % frequency * second / frequency;
}

// a command buffer a chunk has committed, to either queue
struct Submission {
  std::variant<WMT::Reference<WMT::CommandBuffer>, WMT::Reference<WMT::Metal4CommandBuffer>> cmdbuf;
  // of a Metal 3 one between Metal 4 ones: it waits for `handed` and signals `returned` with this value
  uint64_t handoff = 0;

  template <typename F>
  decltype(auto)
  visit(F &&f) {
    return std::visit(std::forward<F>(f), cmdbuf);
  }

  WMTCommandBufferStatus
  status() {
    return visit([](auto &cmdbuf) { return cmdbuf.status(); });
  }
};

// what the GPU has of a chunk until it is done with it. a Metal 4 command buffer's release resets its allocator and
// gives it to the queue's next one (winemetal_unix.c)
struct Submissions {
  std::vector<Submission> cmdbufs;
  // the application's events a Metal 4 queue signals or waits for, which it doesn't keep alive
  std::vector<WMT::Reference<WMT::Event>> events;

  void
  clear() {
    cmdbufs.clear();
    events.clear();
  }
};

class Metal4Queue {
public:
  // null, with the reason logged, where the GPU or macOS has no Metal 4 or Metal makes no queue
  static std::unique_ptr<Metal4Queue> Create(WMT::Device device, std::shared_ptr<DeviceResidency> residency);

  // until the GPU is done with a chunk, whose end signals `event` with `value`. chunks are waited for in order. what
  // the GPU leaves unsignalled after an error is signalled here, as the work after it waits for it
  void Wait(Submissions &submissions, WMT::SharedEvent event, uint64_t value);

  // of the timestamps its work writes
  uint64_t
  timestampFrequency() const {
    return timestamp_frequency_;
  }

private:
  friend class Metal4Encoding;
  Metal4Queue() = default;

  std::shared_ptr<DeviceResidency> residency_;
  WMT::Reference<WMT::MTL4CommandQueue> queue_;
  // each command buffer signals the next value of `done_`. a Metal 3 one waits for `handed_`, which the queue signals
  // after the work before it, and signals `returned_`, which the queue waits for before the work after it
  WMT::Reference<WMT::SharedEvent> done_, handed_, returned_;
  uint64_t done_value_ = 0, handoff_value_ = 0;
  // orders a command buffer's compute encoders (MTL4CommandBuffer_new)
  WMT::Reference<WMT::Fence> fence_;
  uint64_t timestamp_frequency_ = 0;
};

// a chunk being encoded for a Metal 4 queue, with the calls WMT::CommandBuffer has. a Metal 4 command buffer can't
// signal or wait for an event inside, so those calls commit it and act on the queue, and the next encoder opens another
class Metal4Encoding {
public:
  Metal4Encoding(Metal4Queue &queue, Submissions &submissions) : queue_(queue), submissions_(submissions) {}
  Metal4Encoding(const Metal4Encoding &) = delete;

  // the chunk's end: `event` is at `value` once all its Metal 4 work has run
  void Finish(WMT::Event event, uint64_t value);

  // `cmdbuf`, of a Metal 3 queue, runs after all the chunk has so far. the caller has encoded something since the
  // chunk's last wait, and encodes nothing more here before CommitMetal3
  void BeginMetal3(WMT::CommandBuffer cmdbuf);
  // the chunk's work after it waits for it
  void CommitMetal3(WMT::CommandBuffer cmdbuf);

  // a command buffer for one present, which may wait for its drawable: the work before it is committed first, so that
  // it doesn't wait too. nothing else is encoded here before CommitPresent, as a command buffer has one drawable
  WMT::Metal4CommandBuffer BeginPresent();
  void CommitPresent();

  void encodeSignalEvent(WMT::Event event, uint64_t value);
  void encodeWaitForEvent(WMT::Event event, uint64_t value);
  void pushDebugGroup(WMT::String name);
  void popDebugGroup();

  auto
  renderCommandEncoder(WMTRenderPassInfo &info) {
    return Open().renderCommandEncoder(info);
  }

  auto
  renderCommandEncoder(WMTRenderPassInfo &info, WMTSampleBufferAttachmentInfo &samples) {
    return Open().renderCommandEncoder(info, samples);
  }

  auto
  computeCommandEncoder(bool concurrent) {
    return Open().computeCommandEncoder(concurrent);
  }

  auto
  computeCommandEncoder(WMTSampleBufferAttachmentInfo &samples, bool concurrent) {
    return Open().computeCommandEncoder(samples, concurrent);
  }

  auto
  blitCommandEncoder() {
    return Open().blitCommandEncoder();
  }

  auto
  blitCommandEncoderWithSampleBuffers(WMTSampleBufferAttachmentInfo *samples, uint64_t count) {
    return Open().blitCommandEncoderWithSampleBuffers(samples, count);
  }

  // `scaler` is a Metal 4 one, which waits for `fence` and updates it
  void
  encodeSpatialScale(WMT::FXSpatialScaler scaler, WMT::Texture color, WMT::Texture output, WMT::Fence fence) {
    Open().encodeSpatialScale(scaler, color, output, fence);
  }

private:
  // `resident` is the queue's own set again, for a command buffer that also uses what isn't in it: the command buffer
  // then adds all it uses to a set of its own
  WMT::Metal4CommandBuffer Open(WMT::ResidencySet resident = {});
  void Commit();

  Metal4Queue &queue_;
  Submissions &submissions_;
  // the one that takes encoders, which is the last of the submissions; null for none
  WMT::Metal4CommandBuffer open_;
  // the queue waits for an event since the last commit
  bool waits_ = false;
  // the debug groups that are open. each command buffer has them for itself
  std::vector<WMT::String> groups_;
};

} // namespace mullion
