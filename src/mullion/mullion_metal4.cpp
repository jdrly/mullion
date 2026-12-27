#include "mullion_metal4.hpp"
#include "log/log.hpp"
#include "mullion_command_constants.hpp"
#include "mullion_heartbeat.hpp"

namespace mullion {

// after the last work before a signal has run, or failed. setting an event assigns its value, which can take back a
// later one the GPU signals just then: so each value is looked at as its own work is done, whether it failed or not
static void
Signalled(WMT::SharedEvent event, uint64_t value, bool failed) {
  if (!event.waitUntilSignaledValue(value, failed ? 100 : 1000) && event.signaledValue() < value)
    event.signalValue(value);
}

std::unique_ptr<Metal4Queue>
Metal4Queue::Create(WMT::Device device, std::shared_ptr<DeviceResidency> residency) {
  if (!device.supportsFamily(WMTGPUFamilyMetal4)) {
    WARN("D3D11 uses a Metal 3 command queue: the GPU or this macOS has no Metal 4");
    return nullptr;
  }
  std::unique_ptr<Metal4Queue> made(new Metal4Queue());
  made->queue_ = device.newMTL4CommandQueue();
  made->done_ = device.newSharedEvent();
  made->handed_ = device.newSharedEvent();
  made->returned_ = device.newSharedEvent();
  made->fence_ = device.newFence();
  if (!made->queue_ || !made->done_ || !made->handed_ || !made->returned_ || !made->fence_) {
    WARN("D3D11 uses a Metal 3 command queue: Metal made no Metal 4 command queue, or none of its events");
    return nullptr;
  }
  made->queue_.addResidencySet(residency->set());
  made->residency_ = std::move(residency);
  made->timestamp_frequency_ = MTLDevice_queryTimestampFrequency(device);
  return made;
}

void
Metal4Queue::Wait(Submissions &submissions, WMT::SharedEvent event, uint64_t value) {
  bool failed = false;
  for (auto &submission : submissions.cmdbufs) {
    if (submission.handoff)
      Signalled(handed_, submission.handoff, failed);
    submission.visit([](auto &cmdbuf) { cmdbuf.waitUntilCompleted(); });
    failed |= submission.status() == WMTCommandBufferStatusError;
    if (submission.handoff)
      Signalled(returned_, submission.handoff, failed);
  }
  // the queue's last act for the chunk: it is done with the chunk's events too
  Signalled(event, value, failed);
}

WMT::Metal4CommandBuffer
Metal4Encoding::Open(WMT::ResidencySet resident) {
  if (!open_) {
    WMT::Reference<WMT::Metal4CommandBuffer> cmdbuf(MTL4CommandBuffer_new(
        queue_.queue_, queue_.fence_, queue_.done_, ++queue_.done_value_, resident,
        // the most Metal's argument tables have of textures and samplers
        {kCustomBufferArgumentIndex0 + 1, 128, 16}
    ));
    open_ = cmdbuf;
    submissions_.cmdbufs.push_back({std::move(cmdbuf)});
    for (auto name : groups_)
      open_.pushDebugGroup(name);
  }
  return open_;
}

void
Metal4Encoding::Commit() {
  if (!open_)
    return;
  for (size_t i = 0; i < groups_.size(); i++)
    open_.popDebugGroup();
  // after the encoding, which makes allocations too
  queue_.residency_->Commit();
  open_.commit();
  open_ = {};
  waits_ = false;
  heartbeat::Submitted();
}

void
Metal4Encoding::Finish(WMT::Event event, uint64_t value) {
  // the finish thread waits for command buffers, so a chunk that is empty or ends in a wait has one more
  if (waits_ || submissions_.cmdbufs.empty())
    Open();
  Commit();
  queue_.queue_.signalEvent(event, value);
}

void
Metal4Encoding::BeginMetal3(WMT::CommandBuffer cmdbuf) {
  Commit();
  queue_.queue_.signalEvent(queue_.handed_, ++queue_.handoff_value_);
  cmdbuf.encodeWaitForEvent(queue_.handed_, queue_.handoff_value_);
}

void
Metal4Encoding::CommitMetal3(WMT::CommandBuffer cmdbuf) {
  auto value = queue_.handoff_value_;
  cmdbuf.encodeSignalEvent(queue_.returned_, value);
  submissions_.cmdbufs.push_back({WMT::Reference<WMT::CommandBuffer>(cmdbuf), value});
  cmdbuf.commit();
  heartbeat::Submitted();
  queue_.queue_.waitForEvent(queue_.returned_, value);
  waits_ = true;
}

WMT::Metal4CommandBuffer
Metal4Encoding::BeginPresent() {
  Commit();
  // the presenter's gamma ramp, and its texture and buffer for a window without a layer, are in no set
  return Open(queue_.residency_->set());
}

void
Metal4Encoding::CommitPresent() {
  Commit();
}

void
Metal4Encoding::encodeSignalEvent(WMT::Event event, uint64_t value) {
  Commit();
  submissions_.events.emplace_back(event);
  queue_.queue_.signalEvent(event, value);
}

void
Metal4Encoding::encodeWaitForEvent(WMT::Event event, uint64_t value) {
  Commit();
  submissions_.events.emplace_back(event);
  queue_.queue_.waitForEvent(event, value);
  waits_ = true;
}

void
Metal4Encoding::pushDebugGroup(WMT::String name) {
  Open().pushDebugGroup(name);
  groups_.push_back(name);
}

void
Metal4Encoding::popDebugGroup() {
  groups_.pop_back();
  if (open_)
    open_.popDebugGroup();
}

} // namespace mullion
