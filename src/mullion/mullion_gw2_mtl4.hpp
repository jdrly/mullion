#pragma once

#include "Metal.hpp"
#include "mullion_command_constants.hpp"
#include "mullion_gw2_residency.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// MULLION_METAL4=1: D3D11's work on a Metal 4 command queue, after my DXMT fork's Metal 4 backend. the bridge already
// replays the commands D3D11 records into Metal 4 encoders, as D3D12's queue has it do, and gives each command buffer
// its allocator and argument tables. what is here is what D3D11 needs beside that:
//
// - Mtl4Mode: which of the switches count, and why Metal 4 is not used where it is asked for
// - Mtl4Queue: a D3D11 command queue's Metal 4 queue, and the events that order it with Metal 3's
// - Mtl4Chunk: what a chunk has given the GPU, held until the GPU is done with it
// - Mtl4Encoding: the chunk's open command buffer, with the calls WMT::CommandBuffer has. a Metal 4 command buffer
//   can't signal or wait for an event inside, so those calls commit it, act on the queue, and the next encoder opens
//   another one
// - ShownWaits: MULLION_SHOWN_WAIT=write, and ShownRepair: a present that failed
//
// all but Wait is of the encode thread. the tests (tests/gw2/mtl4_test.cpp) build it against a Metal of their own
namespace mullion::gw2 {

struct Mtl4Switches {
  // MULLION_METAL4=1
  bool metal4 = false;
  // MULLION_MTL4_BLIT_RESIDENT_SKIP=1: a copy does not add to its command buffer's residency set what the device's has
  bool blit_resident_skip = false;
  // MULLION_MTL4_PRESENT=mtl3: the present pass and the present are a Metal 3 command buffer's
  bool mtl3_present = false;
  // MULLION_SHOWN_WAIT=write: with it, the queue waits for a present before the first write to what the present reads,
  // where it else waits right after the present
  bool shown_write = false;
  // MULLION_PRESENT_FENCES=1: with it, the present's fences pass on the Metal 4 queue
  bool present_fences = false;

  // `get` gives a variable's value, empty where it is not set
  template <typename Get>
  static Mtl4Switches
  Read(Get &&get) {
    auto is = [&](const char *name, std::string_view value) { return std::string_view(get(name)) == value; };
    return {
        is("MULLION_METAL4", "1"), is("MULLION_MTL4_BLIT_RESIDENT_SKIP", "1"), is("MULLION_MTL4_PRESENT", "mtl3"),
        is("MULLION_SHOWN_WAIT", "write"), is("MULLION_PRESENT_FENCES", "1")
    };
  }
};

enum class Mtl4Missing { Nothing, Family, Queue, ResidencySet };

inline const char *
MissingText(Mtl4Missing missing) {
  switch (missing) {
  case Mtl4Missing::Nothing:
    break;
  case Mtl4Missing::Family:
    return "the GPU or this macOS has no Metal 4";
  case Mtl4Missing::Queue:
    return "Metal made no Metal 4 command queue, or none of its events";
  case Mtl4Missing::ResidencySet:
    return "Metal made no residency set, or it is another device's";
  }
  return "nothing is missing";
}

struct Mtl4Mode {
  bool blit_resident_skip = false, mtl3_present = false, shown_write = false, present_fences = false;

  // the switches of a queue that is a Metal 4 one: those of the mtl3 present count only with it.
  //
  // a present is an encoder of the fence chain: later ones wait for its fence in place of what it waited for. a Metal 3
  // pass updates no fence of the Metal 4 queue, so they would wait for that fence's update of 256 encoders ago. a wait
  // right after the present orders them anyway. one that comes with the first write does not order those before it, so
  // `write` passes the fences on whether or not MULLION_PRESENT_FENCES asks for it
  static Mtl4Mode
  Of(const Mtl4Switches &on) {
    const bool write = on.mtl3_present && on.shown_write;
    return {on.blit_resident_skip, on.mtl3_present, write, on.mtl3_present && (on.present_fences || write)};
  }

  std::string
  Text() const {
    return std::string("present=") + (mtl3_present ? "mtl3" : "mtl4") + " shown=" +
           (!mtl3_present ? "-" : shown_write ? "write" : "next") + " fences=" +
           (!mtl3_present || present_fences ? "passed" : "events") + " blitskip=" + (blit_resident_skip ? "on" : "off");
  }
};

// which presents the Metal 4 queue still has to wait for, by the texture each read (MULLION_SHOWN_WAIT=write). the
// Metal 3 present waits for its drawable on the GPU, so a queue that waits right after it starts the next frame only
// when a drawable is free. here a frame's work runs until it first writes a texture that a present may still read.
//
// a swap chain of several buffers presents another allocation each time, so each has a slot. Presented and Written are
// asked as a chunk's encoders are recorded, and give the encoders what Flushed and WaitBefore take as they are encoded,
// in the same order. a present signals its value after those of all presents before it, so one wait covers them too
class ShownWaits {
public:
  static constexpr unsigned kSlots = 8;
  // the slots of the textures an encoder writes
  using Mask = uint8_t;

  struct Present {
    uint8_t slot = 0;
    // it took the slot of another texture, whose writes no longer say so: the queue waits right after it
    bool now = false;
  };

  Present
  Presented(const void *allocation) {
    for (uint8_t slot = 0; slot < kSlots; slot++)
      if (sources_[slot] == allocation)
        return {slot, false};
    Present present{next_, sources_[next_] != nullptr};
    sources_[next_] = allocation;
    next_ = (next_ + 1) % kSlots;
    any_ = true;
    return present;
  }

  bool
  Any() const {
    return any_;
  }

  Mask
  Written(const void *allocation) const {
    Mask mask = 0;
    for (unsigned slot = 0; slot < kSlots; slot++)
      mask |= Mask(allocation && sources_[slot] == allocation) << slot;
    return mask;
  }

  // the present signals `value`, and the queue waits for it already if `now`
  void
  Flushed(const Present &present, uint64_t value, bool now) {
    values_[present.slot] = value;
    if (now)
      waited_ = std::max(waited_, value);
  }

  // what the queue waits for before an encoder that writes these, 0 for nothing
  uint64_t
  WaitBefore(Mask mask) {
    uint64_t value = 0;
    for (unsigned slot = 0; slot < kSlots; slot++)
      if (mask >> slot & 1)
        value = std::max(value, values_[slot]);
    if (value <= waited_)
      return 0;
    return waited_ = value;
  }

private:
  std::array<const void *, kSlots> sources_{};
  std::array<uint64_t, kSlots> values_{};
  uint64_t waited_ = 0;
  uint8_t next_ = 0;
  bool any_ = false;
};

// signals `shown` for a Metal 3 command buffer that failed, or the Metal 4 queue would wait for it for good. setting an
// event assigns its value, so a present that the GPU signals between the read and the set can be taken back: once the
// CPU has set it, each later one is looked at too. they are asked in the order of their values, by one thread at a time
class ShownRepair {
public:
  // true when it set the value
  template <typename Event>
  bool
  Completed(Event &shown, uint64_t value, bool failed) {
    if ((!failed && !repaired_) || shown.signaledValue() >= value)
      return false;
    shown.signalValue(value);
    return repaired_ = true;
  }

private:
  bool repaired_ = false;
};

// a Metal 4 counter heap counts in ticks, D3D11 in ns (its disjoint query says 1 GHz). 32-bit builds have no 128-bit
// integer. an error's value stays what it is
inline uint64_t
TimestampNanoseconds(uint64_t ticks, uint64_t frequency) {
  constexpr uint64_t second = 1'000'000'000;
  if (ticks == UINT64_MAX || !frequency || frequency == second)
    return ticks;
  return ticks / frequency * second + ticks % frequency * second / frequency;
}

// the GPU time of a chunk's command buffers, from the first one's start to the last one's end. one that had nothing to
// run has no times (0), and takes no part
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

// says in each copy, for WMTMetal4BlitHeld, which of its operands `held(handle)` finds in the device's residency set.
// the recorded commands leave the word unset, so every command gets one
template <typename Held>
void
MarkHeldOperands(const wmtcmd_blit_nop *head, Held &&held) {
  auto mark = [&](auto *body) {
    return uint16_t((held(body->src) ? WMTBlitHeldSource : 0) | (held(body->dst) ? WMTBlitHeldDestination : 0));
  };
  for (auto cmd = (wmtcmd_base *)head; cmd; cmd = (wmtcmd_base *)cmd->next.get()) {
    uint16_t operands = 0;
    switch (WMTBlitCommandType(cmd->type)) {
    case WMTBlitCommandCopyFromBufferToBuffer:
      operands = mark((wmtcmd_blit_copy_from_buffer_to_buffer *)cmd);
      break;
    case WMTBlitCommandCopyFromBufferToTexture:
      operands = mark((wmtcmd_blit_copy_from_buffer_to_texture *)cmd);
      break;
    case WMTBlitCommandCopyFromBufferToTextureWithBlitOption:
      operands = mark((wmtcmd_blit_copy_from_buffer_to_texture_withblitoption *)cmd);
      break;
    case WMTBlitCommandCopyFromTextureToBuffer:
      operands = mark((wmtcmd_blit_copy_from_texture_to_buffer *)cmd);
      break;
    case WMTBlitCommandCopyFromTextureToBufferWithBlitOption:
      operands = mark((wmtcmd_blit_copy_from_texture_to_buffer_withblitoption *)cmd);
      break;
    case WMTBlitCommandCopyFromTextureToTexture:
      operands = mark((wmtcmd_blit_copy_from_texture_to_texture *)cmd);
      break;
    case WMTBlitCommandCopyTexture:
      operands = mark((wmtcmd_blit_copy_texture *)cmd);
      break;
    default:
      break;
    }
    cmd->reserved[0] = operands;
  }
}

// what a chunk has given the GPU. a Metal 4 command buffer's release resets its allocator and gives it to the queue's
// next one (winemetal_unix.c), so nothing here goes before the GPU is done with it: Mtl4Queue::Wait, then Reset. as the
// process ends no thread waits any more, and CommandQueue::Shutdown moves it out to be left alone
struct Mtl4Chunk {
  std::vector<WMT::Reference<WMT::Metal4CommandBuffer>> buffers;
  // the last of `buffers` takes more encoders
  bool open = false;
  // the queue waits for an event of the application's since the last commit
  bool waits = false;
  // work of a Metal 3 command buffer between the Metal 4 ones, and the value it signals `shown` with
  struct Handoff {
    WMT::Reference<WMT::CommandBuffer> cmdbuf;
    uint64_t value;
  };
  std::vector<Handoff> handoffs;
  // a Metal 4 command buffer or queue keeps nothing it uses alive
  std::vector<WMT::Reference<WMT::Object>> kept;
  // the debug groups that are open, which each command buffer has for itself
  std::vector<WMT::String> groups;

  void
  Keep(WMT::Object object) {
    if (object)
      kept.emplace_back(object);
  }

  void
  Reset() {
    buffers.clear();
    handoffs.clear();
    kept.clear();
    groups.clear();
    open = waits = false;
  }

  bool
  Empty() const {
    return buffers.empty() && handoffs.empty() && kept.empty();
  }

  bool
  Failed() {
    for (auto &buffer : buffers)
      if (buffer.status() == WMTCommandBufferStatusError)
        return true;
    return false;
  }
};

class Mtl4Queue {
public:
  // null where something is missing, which `missing` then says. the queue has the device's residency set, through
  // `residency`, last: a set is not taken off a queue. `submitted` is called after each commit
  static std::unique_ptr<Mtl4Queue>
  Make(
      WMT::Device device, const Mtl4Switches &switches, DeviceResidency &set, QueueResidency &residency,
      void (*submitted)(), Mtl4Missing &missing
  ) {
    missing = Mtl4Missing::Family;
    if (!device.supportsFamily(WMTGPUFamilyMetal4))
      return nullptr;
    missing = Mtl4Missing::Queue;
    std::unique_ptr<Mtl4Queue> made(new Mtl4Queue(Mtl4Mode::Of(switches), submitted));
    made->queue_ = device.newMTL4CommandQueue();
    if (!made->queue_)
      return nullptr;
    made->done_ = device.newSharedEvent();
    made->frame_ = device.newSharedEvent();
    made->shown_ = device.newSharedEvent();
    made->fence_ = device.newFence();
    if (!made->done_ || !made->frame_ || !made->shown_ || !made->fence_)
      return nullptr;
    missing = Mtl4Missing::ResidencySet;
    if (!residency.Attach(set, device, WMT::MTL4CommandQueue(made->queue_)))
      return nullptr;
    made->residency_ = &set;
    made->timestamp_frequency_ = MTLDevice_queryTimestampFrequency(device);
    missing = Mtl4Missing::Nothing;
    return made;
  }

  const Mtl4Mode &
  mode() const {
    return mode_;
  }

  uint64_t
  timestampFrequency() const {
    return timestamp_frequency_;
  }

  DeviceResidency &
  residency() {
    return *residency_;
  }

  // of the finish thread, or once there is none: until the GPU is done with the chunk. the Metal 3 work first, as a
  // later Metal 4 command buffer may wait for the `shown` that a failed one leaves unsignalled
  void
  Wait(Mtl4Chunk &chunk) {
    for (auto &handoff : chunk.handoffs) {
      handoff.cmdbuf.waitUntilCompleted();
      repair_.Completed(shown_, handoff.value, handoff.cmdbuf.status() == WMTCommandBufferStatusError);
    }
    for (auto &buffer : chunk.buffers)
      buffer.waitUntilCompleted();
  }

private:
  friend class Mtl4Encoding;

  Mtl4Queue(const Mtl4Mode &mode, void (*submitted)()) : mode_(mode), submitted_(submitted) {}

  const Mtl4Mode mode_;
  void (*const submitted_)();
  WMT::Reference<WMT::MTL4CommandQueue> queue_;
  // each command buffer signals the next value of `done_`. a Metal 3 one waits for `frame_`, which the queue signals
  // after the work before it, and signals `shown_`, which the queue waits for before the work after it
  WMT::Reference<WMT::SharedEvent> done_, frame_, shown_;
  uint64_t done_value_ = 0, handoff_value_ = 0;
  // a command buffer's compute encoders wait for it, and a pass that updates no fence of D3D11's updates it
  WMT::Reference<WMT::Fence> fence_;
  DeviceResidency *residency_ = nullptr;
  uint64_t timestamp_frequency_ = 0;
  ShownRepair repair_;
};

class Mtl4Encoding {
public:
  Mtl4Encoding(Mtl4Queue &queue, Mtl4Chunk &chunk) : queue_(&queue), chunk_(&chunk) {}

  Mtl4Queue &
  queue() {
    return *queue_;
  }

  Mtl4Chunk &
  chunk() {
    return *chunk_;
  }

  WMT::Fence
  fence() {
    return queue_->fence_;
  }

  WMT::Metal4CommandBuffer
  Open() {
    if (!chunk_->open) {
      chunk_->buffers.emplace_back(MTL4CommandBuffer_new(
          queue_->queue_, queue_->fence_, queue_->done_, ++queue_->done_value_, queue_->residency_->Set(),
          // the most Metal's argument tables have of textures and samplers
          {kCustomBufferArgumentIndex0 + 1, 128, 16}
      ));
      chunk_->open = true;
      for (auto name : chunk_->groups)
        chunk_->buffers.back().pushDebugGroup(name);
    }
    return chunk_->buffers.back();
  }

  void
  CommitOpen() {
    if (!std::exchange(chunk_->open, false))
      return;
    auto &buffer = chunk_->buffers.back();
    // a debug group ends in the command buffer it began in
    for (size_t i = 0; i < chunk_->groups.size(); i++)
      buffer.popDebugGroup();
    queue_->residency_->Commit();
    buffer.commit();
    chunk_->waits = false;
    queue_->submitted_();
  }

  // the chunk's end: `event` is at `value` once all of it has run. the finish thread waits for command buffers, so a
  // chunk whose last act, or only one, is to wait for an event has one after it
  void
  Finish(WMT::Event event, uint64_t value) {
    if (chunk_->waits || (chunk_->buffers.empty() && chunk_->handoffs.empty()))
      Open();
    CommitOpen();
    queue_->queue_.signalEvent(event, value);
  }

  // a Metal 3 command buffer of `metal3` that runs after all the queue has so far, for work that Metal 4 can't do or is
  // not to do; null where Metal gives none, and then nothing has happened. `before` encodes the last of the queue's
  // work before it. nothing else is encoded before CommitMetal3
  template <typename Before>
  WMT::CommandBuffer
  BeginMetal3(WMT::CommandQueue metal3, Before &&before) {
    auto cmdbuf = metal3.commandBuffer();
    if (!cmdbuf)
      return cmdbuf;
    before();
    CommitOpen();
    queue_->queue_.signalEvent(queue_->frame_, ++queue_->handoff_value_);
    cmdbuf.encodeWaitForEvent(queue_->frame_, queue_->handoff_value_);
    return cmdbuf;
  }

  // gives the value it signals `shown` with. the queue's work after it runs after it, if `wait`, and else once
  // WaitShown has that value
  uint64_t
  CommitMetal3(WMT::CommandBuffer cmdbuf, bool wait) {
    const auto value = queue_->handoff_value_;
    cmdbuf.encodeSignalEvent(queue_->shown_, value);
    chunk_->handoffs.push_back({WMT::Reference<WMT::CommandBuffer>(cmdbuf), value});
    cmdbuf.commit();
    queue_->submitted_();
    if (wait)
      WaitShown(value);
    return value;
  }

  void
  WaitShown(uint64_t value) {
    CommitOpen();
    queue_->queue_.waitForEvent(queue_->shown_, value);
  }

  // WMT::CommandBuffer's

  void
  encodeSignalEvent(WMT::Event event, uint64_t value) {
    CommitOpen();
    chunk_->Keep(event);
    queue_->queue_.signalEvent(event, value);
  }

  void
  encodeWaitForEvent(WMT::Event event, uint64_t value) {
    CommitOpen();
    chunk_->Keep(event);
    queue_->queue_.waitForEvent(event, value);
    chunk_->waits = true;
  }

  void
  pushDebugGroup(WMT::String name) {
    Open().pushDebugGroup(name);
    chunk_->groups.push_back(name);
  }

  void
  popDebugGroup() {
    chunk_->groups.pop_back();
    if (chunk_->open)
      chunk_->buffers.back().popDebugGroup();
  }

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

  void
  encodeSpatialScale(WMT::FXSpatialScaler scaler, WMT::Texture color, WMT::Texture output, WMT::Fence fence) {
    chunk_->Keep(scaler);
    chunk_->Keep(fence);
    Open().encodeSpatialScale(scaler, color, output, fence);
  }

  // a Metal 4 command buffer has one drawable, which the queue shows once all of the buffer has run: a present ends it

  void
  presentDrawable(WMT::MetalDrawable drawable) {
    Open().presentDrawable(drawable);
    CommitOpen();
  }

  void
  presentDrawableAfterMinimumDuration(WMT::MetalDrawable drawable, double after) {
    Open().presentDrawableAfterMinimumDuration(drawable, after);
    CommitOpen();
  }

  void
  presentDrawableWithDeadline(WMT::MetalDrawable drawable, double deadline) {
    Open().presentDrawableWithDeadline(drawable, deadline);
    CommitOpen();
  }

private:
  Mtl4Queue *queue_;
  Mtl4Chunk *chunk_;
};

} // namespace mullion::gw2
