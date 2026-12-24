// MULLION_METAL4: D3D11's Metal 4 queue (mullion_gw2_mtl4.hpp) against a Metal that runs queues of either kind and
// checks what Metal leaves to its user: nothing a command buffer needs goes before the GPU is done with it, an event's
// wait is met by a signal that comes, and what one queue does for the other runs in between.
// g++ -std=c++20 -Wall -Wextra -Wno-unused-parameter -pthread -Isrc/mullion -Isrc/util -Isrc/winemetal
//   -isystem include/native/windows tests/gw2/mtl4_test.cpp -o /tmp/t && /tmp/t
#include "check.hpp"
// as meson.build has it, for Metal.hpp
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "mullion_allocation.cpp"
#include "mullion_gw2_mtl4.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>

using namespace mullion;

namespace {

// what a queue does next: a command buffer's work, a signal or a wait
struct Step {
  enum Kind { Work, Signal, Wait } kind;
  obj_handle_t object;
  uint64_t value = 0;
};

struct Buffer {
  bool metal4 = false;
  obj_handle_t queue = 0, event = 0;
  uint64_t value = 0;
  // a Metal 3 one's own waits and signals, before and after its work
  std::vector<Step> steps;
  std::vector<std::string> work;
  int groups = 0;
  bool committed = false, done = false, fails = false;
};

struct Metal {
  // the test's own threads are the encode and the finish thread
  std::recursive_mutex mutex;
  std::map<obj_handle_t, int> references;
  std::map<obj_handle_t, Buffer> buffers;
  std::map<obj_handle_t, uint64_t> events;
  std::map<obj_handle_t, std::deque<Step>> queues;
  std::map<obj_handle_t, std::string> strings;
  std::set<obj_handle_t> running, sets, set_queues;
  // each buffer's work as it ran, on either queue
  std::vector<std::string> ran;
  // allocators are pooled: one a buffer has until its release, which must find the GPU done with it
  unsigned allocators = 0, allocators_made = 0;
  unsigned submitted = 0;
  obj_handle_t next = 1000;

  // what this Metal lacks
  bool family = true, queue = true, set = true, command_buffers = true;
  int events_left = 100;

  obj_handle_t
  Make() {
    references[++next] = 1;
    return next;
  }

  bool
  Lives(obj_handle_t handle) {
    std::lock_guard lock(mutex);
    return references.contains(handle);
  }

  // one step of one queue; false when each waits or is out of work
  bool
  Advance() {
    std::lock_guard lock(mutex);
    for (auto &[queue, steps] : queues) {
      if (steps.empty())
        continue;
      auto step = steps.front();
      if (step.kind == Step::Wait) {
        CHECK(Lives(step.object));
        if (events[step.object] < step.value)
          continue;
      } else if (step.kind == Step::Signal) {
        // a value that goes back would block what waits for the later one
        CHECK(Lives(step.object) && events[step.object] <= step.value);
        events[step.object] = step.value;
      } else {
        auto &buffer = buffers.at(step.object);
        CHECK(buffer.committed && Lives(step.object));
        if (!buffer.fails)
          ran.insert(ran.end(), buffer.work.begin(), buffer.work.end());
        buffer.done = true;
      }
      steps.pop_front();
      return true;
    }
    return false;
  }

  void
  Run() {
    while (Advance())
      ;
  }

  bool
  Idle() {
    return std::all_of(queues.begin(), queues.end(), [](auto &queue) { return queue.second.empty(); });
  }
} metal;

// until the buffer is done. a GPU with nothing it can do will never be
void
Finish(obj_handle_t handle) {
  for (;;) {
    std::lock_guard lock(metal.mutex);
    if (metal.buffers.at(handle).done)
      return;
    CHECK(metal.buffers.at(handle).committed && metal.Advance());
  }
}

} // namespace

extern "C" {
void
NSObject_retain(obj_handle_t handle) {
  std::lock_guard lock(metal.mutex);
  CHECK(!handle || metal.references.contains(handle));
  if (handle)
    metal.references[handle]++;
}
void
NSObject_release(obj_handle_t handle) {
  std::lock_guard lock(metal.mutex);
  CHECK(!handle || metal.references.contains(handle));
  if (!handle || --metal.references[handle])
    return;
  if (auto buffer = metal.buffers.find(handle); buffer != metal.buffers.end() && buffer->second.metal4) {
    // the release resets its allocator, whose memory the GPU reads while it runs
    CHECK(!buffer->second.committed || buffer->second.done);
    CHECK(!buffer->second.groups);
    metal.allocators++;
  }
  metal.references.erase(handle);
}
bool
MTLDevice_supportsFamily(obj_handle_t, WMTGPUFamily family) {
  CHECK(family == WMTGPUFamilyMetal4);
  return metal.family;
}
obj_handle_t
MTLDevice_newMTL4CommandQueue(obj_handle_t) {
  if (!metal.queue)
    return 0;
  auto queue = metal.Make();
  metal.queues[queue];
  return queue;
}
obj_handle_t
MTLDevice_newSharedEvent(obj_handle_t) {
  return metal.events_left-- > 0 ? metal.Make() : 0;
}
obj_handle_t
MTLDevice_newFence(obj_handle_t) {
  return metal.Make();
}
uint64_t
MTLDevice_queryTimestampFrequency(obj_handle_t) {
  return 24'000'000;
}
obj_handle_t
MTLDevice_newResidencySet(obj_handle_t, uint64_t, obj_handle_t *) {
  if (!metal.set)
    return 0;
  auto set = metal.Make();
  metal.sets.insert(set);
  return set;
}
void
MTLCommandQueue_addResidencySet(obj_handle_t queue, obj_handle_t set) {
  CHECK(metal.sets.contains(set));
  metal.set_queues.insert(queue);
}
void
MTLResidencySet_addAllocations(obj_handle_t, const obj_handle_t *, uint64_t) {}
void
MTLResidencySet_removeAllocations(obj_handle_t, const obj_handle_t *, uint64_t) {}
void
MTLResidencySet_commit(obj_handle_t) {}

obj_handle_t
MTL4CommandBuffer_new(
    obj_handle_t queue, obj_handle_t fence, obj_handle_t event, uint64_t value, obj_handle_t residency,
    WMTMetal4BindingCounts bindings
) {
  std::lock_guard lock(metal.mutex);
  CHECK(metal.Lives(queue) && metal.Lives(fence) && metal.Lives(event) && metal.sets.contains(residency));
  CHECK(bindings.buffers && bindings.buffers <= 31 && bindings.textures == 128 && bindings.samplers == 16);
  if (metal.allocators)
    metal.allocators--;
  else
    metal.allocators_made++;
  auto handle = metal.Make();
  metal.buffers[handle] = {.metal4 = true, .queue = queue, .event = event, .value = value};
  return handle;
}
void
MTL4CommandBuffer_commit(obj_handle_t handle) {
  std::lock_guard lock(metal.mutex);
  auto &buffer = metal.buffers.at(handle);
  CHECK(!buffer.committed && !buffer.groups);
  buffer.committed = true;
  auto &queue = metal.queues.at(buffer.queue);
  queue.push_back({Step::Work, handle});
  queue.push_back({Step::Signal, buffer.event, buffer.value});
}
void
MTL4CommandBuffer_waitUntilCompleted(obj_handle_t handle) {
  Finish(handle);
}
WMTMetal4Feedback
MTL4CommandBuffer_feedback(obj_handle_t handle) {
  std::lock_guard lock(metal.mutex);
  auto &buffer = metal.buffers.at(handle);
  return {
      .status = uint32_t(
          !buffer.committed ? WMTCommandBufferStatusNotEnqueued
          : !buffer.done    ? WMTCommandBufferStatusCommitted
          : buffer.fails    ? WMTCommandBufferStatusError
                            : WMTCommandBufferStatusCompleted
      )
  };
}
void
MTL4CommandBuffer_present(obj_handle_t handle, obj_handle_t, double after) {
  auto &buffer = metal.buffers.at(handle);
  buffer.work.push_back(after > 0 ? "present after" : after < 0 ? "present at" : "present");
}
void
MTL4CommandQueue_event(obj_handle_t queue, obj_handle_t event, uint64_t value, bool wait) {
  std::lock_guard lock(metal.mutex);
  metal.queues.at(queue).push_back({wait ? Step::Wait : Step::Signal, event, value});
}

obj_handle_t
MTLCommandQueue_commandBuffer(obj_handle_t queue) {
  std::lock_guard lock(metal.mutex);
  if (!metal.command_buffers)
    return 0;
  // autoreleased: the pool's reference stays until the test ends
  auto handle = metal.Make();
  metal.buffers[handle] = {.queue = queue};
  return handle;
}
void
MTLCommandBuffer_encodeWaitForEvent(obj_handle_t handle, obj_handle_t event, uint64_t value) {
  metal.buffers.at(handle).steps.push_back({Step::Wait, event, value});
}
void
MTLCommandBuffer_encodeSignalEvent(obj_handle_t handle, obj_handle_t event, uint64_t value) {
  metal.buffers.at(handle).steps.push_back({Step::Signal, event, value});
}
void
MTLCommandBuffer_commit(obj_handle_t handle) {
  std::lock_guard lock(metal.mutex);
  auto &buffer = metal.buffers.at(handle);
  CHECK(!buffer.committed);
  buffer.committed = true;
  auto &queue = metal.queues[buffer.queue];
  for (auto &step : buffer.steps)
    if (step.kind == Step::Wait)
      queue.push_back(step);
  queue.push_back({Step::Work, handle});
  // Metal signals nothing for a command buffer that failed
  for (auto &step : buffer.steps)
    if (step.kind == Step::Signal && !buffer.fails)
      queue.push_back(step);
}
void
MTLCommandBuffer_waitUntilCompleted(obj_handle_t handle) {
  Finish(handle);
}
WMTCommandBufferStatus
MTLCommandBuffer_status(obj_handle_t handle) {
  return WMTCommandBufferStatus(MTL4CommandBuffer_feedback(handle).status);
}
void
MTLCommandBuffer_pushDebugGroup(obj_handle_t handle, obj_handle_t name) {
  auto &buffer = metal.buffers.at(handle);
  CHECK(!buffer.committed);
  buffer.groups++;
  buffer.work.push_back("+" + metal.strings.at(name));
}
void
MTLCommandBuffer_popDebugGroup(obj_handle_t handle) {
  auto &buffer = metal.buffers.at(handle);
  CHECK(!buffer.committed && buffer.groups-- > 0);
}
uint64_t
MTLSharedEvent_signaledValue(obj_handle_t event) {
  std::lock_guard lock(metal.mutex);
  return metal.events[event];
}
void
MTLSharedEvent_signalValue(obj_handle_t event, uint64_t value) {
  std::lock_guard lock(metal.mutex);
  metal.events[event] = value;
}
}

namespace {

using Strings = std::vector<std::string>;

const WMT::Device kDevice{7};
constexpr obj_handle_t kMetal3 = 3;

void
Reset() {
  metal.~Metal();
  new (&metal) Metal;
}

gw2::Mtl4Switches
Switches(std::map<std::string, std::string> set) {
  return gw2::Mtl4Switches::Read([&](const char *name) { return set[name]; });
}

// a D3D11 command queue's part of it, in CommandQueue's order
struct Queue {
  gw2::DeviceResidency set;
  gw2::QueueResidency residency;
  gw2::Mtl4Missing missing = gw2::Mtl4Missing::Nothing;
  std::unique_ptr<gw2::Mtl4Queue> mtl4;

  explicit Queue(const gw2::Mtl4Switches &switches = {.metal4 = true}) {
    mtl4 = gw2::Mtl4Queue::Make(kDevice, switches, set, residency, [] { metal.submitted++; }, missing);
  }
};

// an encoder's work
void
Encode(gw2::Mtl4Encoding &encoding, std::string work) {
  metal.buffers.at(encoding.Open().handle).work.push_back(std::move(work));
}

// CommandQueue's shared event, and what it signals as a chunk ends
struct ChunkEvent {
  WMT::Reference<WMT::SharedEvent> event{metal.Make()};
  uint64_t value = 0;

  void
  Finish(gw2::Mtl4Encoding &encoding) {
    encoding.Finish(event, ++value);
  }
};

// a present as ArgumentEncodingContext::presentMetal4 has it on Metal 3
void
Present(gw2::Mtl4Encoding &encoding, gw2::ShownWaits &waits, const gw2::ShownWaits::Present &present, std::string work,
        bool fails = false) {
  auto &mode = encoding.queue().mode();
  auto metal3 = encoding.BeginMetal3(WMT::CommandQueue{kMetal3}, [&] {
    if (mode.present_fences)
      Encode(encoding, "fences");
  });
  CHECK(metal3);
  metal.buffers.at(metal3.handle).work.push_back(std::move(work));
  metal.buffers.at(metal3.handle).fails = fails;
  const bool now = !mode.shown_write || present.now;
  auto value = encoding.CommitMetal3(metal3, now);
  if (mode.shown_write)
    waits.Flushed(present, value, now);
}

void
SwitchesAreOff() {
  auto off = Switches({});
  CHECK(!off.metal4 && !off.blit_resident_skip && !off.mtl3_present && !off.shown_write && !off.present_fences);
  for (auto value : {"", "0", "2", "yes", "mtl4", "next", "MTL3"}) {
    auto other = Switches({{"MULLION_METAL4", value}, {"MULLION_MTL4_BLIT_RESIDENT_SKIP", value},
                           {"MULLION_MTL4_PRESENT", value}, {"MULLION_SHOWN_WAIT", value},
                           {"MULLION_PRESENT_FENCES", value}});
    CHECK(!other.metal4 && !other.blit_resident_skip && !other.mtl3_present && !other.shown_write &&
          !other.present_fences);
  }
  auto on = Switches({{"MULLION_METAL4", "1"}, {"MULLION_MTL4_BLIT_RESIDENT_SKIP", "1"},
                      {"MULLION_MTL4_PRESENT", "mtl3"}, {"MULLION_SHOWN_WAIT", "write"},
                      {"MULLION_PRESENT_FENCES", "1"}});
  CHECK(on.metal4 && on.blit_resident_skip && on.mtl3_present && on.shown_write && on.present_fences);

  CHECK(gw2::Mtl4Mode::Of({.metal4 = true}).Text() == "present=mtl4 shown=- fences=passed blitskip=off");
  // those of the mtl3 present are nothing without it
  auto alone = gw2::Mtl4Mode::Of({.metal4 = true, .shown_write = true, .present_fences = true});
  CHECK(!alone.shown_write && !alone.present_fences);
  CHECK(gw2::Mtl4Mode::Of({.mtl3_present = true}).Text() == "present=mtl3 shown=next fences=events blitskip=off");
  CHECK(gw2::Mtl4Mode::Of({.mtl3_present = true, .present_fences = true}).Text() ==
        "present=mtl3 shown=next fences=passed blitskip=off");
  // a wait that comes later orders nothing before it
  CHECK(gw2::Mtl4Mode::Of({.blit_resident_skip = true, .mtl3_present = true, .shown_write = true}).Text() ==
        "present=mtl3 shown=write fences=passed blitskip=on");
}

void
FallsBack() {
  auto lacks = [](auto &&without, gw2::Mtl4Missing missing) {
    Reset();
    without();
    {
      Queue queue;
      CHECK(!queue.mtl4 && queue.missing == missing);
      // Metal 3 can still have the set, where there is one
      CHECK(!queue.residency && metal.set_queues.empty());
      if (metal.set)
        CHECK(queue.residency.Attach(queue.set, kDevice, WMT::CommandQueue{kMetal3}));
    }
    CHECK(metal.references.empty() && !metal.submitted);
  };
  lacks([] { metal.family = false; }, gw2::Mtl4Missing::Family);
  lacks([] { metal.queue = false; }, gw2::Mtl4Missing::Queue);
  for (int events = 0; events < 3; events++)
    lacks([&] { metal.events_left = events; }, gw2::Mtl4Missing::Queue);
  lacks([] { metal.set = false; }, gw2::Mtl4Missing::ResidencySet);
  for (auto missing : {gw2::Mtl4Missing::Family, gw2::Mtl4Missing::Queue, gw2::Mtl4Missing::ResidencySet})
    CHECK(std::string(gw2::MissingText(missing)) != gw2::MissingText(gw2::Mtl4Missing::Nothing));

  Reset();
  {
    Queue queue;
    CHECK(queue.mtl4 && queue.missing == gw2::Mtl4Missing::Nothing && queue.residency);
    CHECK(metal.set_queues.size() == 1 && queue.mtl4->timestampFrequency() == 24'000'000);
    CHECK(&queue.mtl4->residency() == &queue.set);
  }
  CHECK(metal.references.empty());
}

// allocators go to later chunks once the GPU is done with them, and only then
void
AllocatorsAreReused() {
  Reset();
  {
    Queue queue;
    ChunkEvent end;
    std::array<gw2::Mtl4Chunk, 4> chunks;
    for (unsigned at = 0; at < 200; at++) {
      auto &chunk = chunks[at % chunks.size()];
      // the finish thread, before the encode thread gets the chunk again
      if (at >= chunks.size()) {
        queue.mtl4->Wait(chunk);
        CHECK(!chunk.Failed());
        chunk.Reset();
      }
      CHECK(chunk.Empty() && !chunk.open);
      gw2::Mtl4Encoding encoding(*queue.mtl4, chunk);
      Encode(encoding, "a");
      Encode(encoding, "b");
      // one buffer takes all encoders up to the next event
      CHECK(chunk.buffers.size() == 1 && chunk.open);
      encoding.CommitOpen();
      encoding.CommitOpen();
      CHECK(chunk.buffers.size() == 1 && !chunk.open);
      Encode(encoding, "c");
      end.Finish(encoding);
      CHECK(chunk.buffers.size() == 2 && metal.submitted == 2 * (at + 1));
    }
    CHECK(metal.allocators_made == 2 * chunks.size());
    metal.Run();
    CHECK(metal.events[end.event.handle] == 200 && metal.ran.size() == 600);
    for (auto &chunk : chunks) {
      queue.mtl4->Wait(chunk);
      chunk.Reset();
    }

    // one that was never committed goes at any time: the queue was drained
    gw2::Mtl4Encoding cancelled(*queue.mtl4, chunks[0]);
    Encode(cancelled, "never");
    chunks[0].Reset();
    CHECK(metal.allocators == metal.allocators_made && metal.ran.size() == 600);

    // an error of any buffer is the chunk's
    gw2::Mtl4Encoding failing(*queue.mtl4, chunks[1]);
    Encode(failing, "fails");
    metal.buffers.at(chunks[1].buffers.back().handle).fails = true;
    failing.CommitOpen();
    Encode(failing, "runs");
    end.Finish(failing);
    queue.mtl4->Wait(chunks[1]);
    CHECK(chunks[1].Failed());
    chunks[1].Reset();
    metal.Run();
  }
  CHECK(metal.references.empty() && metal.Idle());
}

// an event splits the command buffer, and nothing the queue still needs goes with the application's reference
void
EventsSplitBuffers() {
  Reset();
  {
    Queue queue;
    ChunkEvent end;
    gw2::Mtl4Chunk chunk;
    gw2::Mtl4Encoding encoding(*queue.mtl4, chunk);
    WMT::Reference<WMT::SharedEvent> theirs(metal.Make());
    const obj_handle_t handle = theirs;

    Encode(encoding, "before");
    encoding.encodeWaitForEvent(theirs, 5);
    Encode(encoding, "after");
    encoding.encodeSignalEvent(theirs, 6);
    encoding.encodeWaitForEvent(theirs, 7);
    // the finish thread waits for command buffers, so there is one after the last wait
    end.Finish(encoding);
    CHECK(chunk.buffers.size() == 3);
    theirs = nullptr;
    CHECK(metal.Lives(handle));

    metal.Run();
    CHECK((metal.ran == Strings{"before"}) && !metal.events[end.event.handle]);
    MTLSharedEvent_signalValue(handle, 5);
    metal.Run();
    CHECK((metal.ran == Strings{"before", "after"}) && metal.events[handle] == 6 && !metal.events[end.event.handle]);
    CHECK(chunk.buffers.back().status() == WMTCommandBufferStatusCommitted);
    MTLSharedEvent_signalValue(handle, 7);
    queue.mtl4->Wait(chunk);
    metal.Run();
    CHECK(metal.events[end.event.handle] == 1);
    chunk.Reset();
    CHECK(!metal.Lives(handle));

    // a chunk without work has a command buffer too, for its completion and its times
    end.Finish(encoding);
    CHECK(chunk.buffers.size() == 1);
    queue.mtl4->Wait(chunk);
    metal.Run();
    CHECK(metal.events[end.event.handle] == 2);
    chunk.Reset();
  }
  CHECK(metal.references.empty() && metal.Idle());
}

void
DebugGroupsEndInTheirBuffer() {
  Reset();
  {
    Queue queue;
    ChunkEvent end, other;
    gw2::Mtl4Chunk chunk;
    gw2::Mtl4Encoding encoding(*queue.mtl4, chunk);
    WMT::String frame{metal.Make()}, sky{metal.Make()};
    metal.strings = {{frame.handle, "frame"}, {sky.handle, "sky"}};
    encoding.pushDebugGroup(frame);
    encoding.pushDebugGroup(sky);
    Encode(encoding, "a");
    encoding.encodeSignalEvent(other.event, 1);
    // no buffer is open: the group ends for the next one alone
    encoding.popDebugGroup();
    Encode(encoding, "b");
    encoding.popDebugGroup();
    end.Finish(encoding);
    queue.mtl4->Wait(chunk);
    CHECK((metal.ran == Strings{"+frame", "+sky", "a", "+frame", "b"}));
    metal.Run();
    chunk.Reset();
    NSObject_release(frame.handle);
    NSObject_release(sky.handle);
  }
  CHECK(metal.references.empty());
}

// each present on Metal 4 has a buffer to itself, of the kind it asks for
void
Metal4Presents() {
  Reset();
  Queue queue;
  ChunkEvent end;
  gw2::Mtl4Chunk chunk;
  gw2::Mtl4Encoding encoding(*queue.mtl4, chunk);
  WMT::MetalDrawable drawable{};
  Encode(encoding, "frame");
  encoding.CommitOpen();
  Encode(encoding, "pass");
  encoding.presentDrawable(drawable);
  encoding.presentDrawableAfterMinimumDuration(drawable, 0.01);
  encoding.presentDrawableWithDeadline(drawable, 0.01);
  CHECK(!chunk.open && chunk.buffers.size() == 4);
  end.Finish(encoding);
  CHECK(chunk.buffers.size() == 4);
  queue.mtl4->Wait(chunk);
  CHECK((metal.ran == Strings{"frame", "pass", "present", "present after", "present at"}));
  metal.Run();
}

// the present runs between the frame's work and the next frame's, whichever queue is asked first
void
PresentsOnMetal3() {
  for (bool fences : {false, true}) {
    Reset();
    {
      Queue queue({.metal4 = true, .mtl3_present = true, .present_fences = fences});
      ChunkEvent end;
      gw2::ShownWaits waits;
      gw2::Mtl4Chunk chunk;
      gw2::Mtl4Encoding encoding(*queue.mtl4, chunk);
      Strings expected;
      for (unsigned frame = 0; frame < 5; frame++) {
        auto name = std::to_string(frame);
        Encode(encoding, "draw" + name);
        Present(encoding, waits, {}, "present" + name);
        expected.push_back("draw" + name);
        if (fences)
          expected.push_back("fences");
        expected.push_back("present" + name);
      }
      Encode(encoding, "last");
      expected.push_back("last");
      end.Finish(encoding);
      CHECK(chunk.handoffs.size() == 5 && chunk.buffers.size() == 6 && metal.submitted == 11);
      queue.mtl4->Wait(chunk);
      CHECK(metal.ran == expected);
      metal.Run();
      chunk.Reset();
      // a chunk that ends with its present needs no buffer after it
      Encode(encoding, "draw");
      Present(encoding, waits, {}, "present");
      end.Finish(encoding);
      CHECK(chunk.buffers.size() == 1 && chunk.handoffs.size() == 1);
      queue.mtl4->Wait(chunk);
      metal.Run();
      CHECK(metal.events[end.event.handle] == 2);
      chunk.Reset();

      // nothing is committed, signalled or passed on where Metal gives no command buffer: the Metal 4 present that
      // takes its place updates the fences, and a relay before it would update them too early
      metal.command_buffers = false;
      Encode(encoding, "draw");
      bool passed = false;
      const auto submitted = metal.submitted;
      CHECK(!encoding.BeginMetal3(WMT::CommandQueue{kMetal3}, [&] { passed = true; }) && !passed);
      CHECK(chunk.open && chunk.buffers.size() == 1 && metal.submitted == submitted);
      metal.command_buffers = true;
      end.Finish(encoding);
      queue.mtl4->Wait(chunk);
      metal.Run();
      chunk.Reset();
    }
    CHECK(metal.Idle());
  }
}

// the state machine alone: which writes wait, and for what
void
ShownWaitsForWrites() {
  using gw2::ShownWaits;
  int back[ShownWaits::kSlots + 2], other;
  {
    ShownWaits waits;
    CHECK(!waits.Any() && !waits.Written(&back[0]) && !waits.Written(nullptr) && !waits.WaitBefore(0xff));
    auto present = waits.Presented(&back[0]);
    CHECK(waits.Any() && !present.now);
    // a texture that no present reads, or none
    CHECK(!waits.Written(&other) && !waits.Written(nullptr));
    auto mask = waits.Written(&back[0]);
    CHECK(mask && !waits.WaitBefore(mask));
    waits.Flushed(present, 1, false);
    CHECK(!waits.WaitBefore(0));
    CHECK(waits.WaitBefore(mask) == 1 && !waits.WaitBefore(mask));
    // the same texture again keeps its slot
    CHECK(waits.Presented(&back[0]).slot == present.slot);
    waits.Flushed(present, 2, true);
    CHECK(!waits.WaitBefore(mask));
  }
  {
    // three buffers in turn: a write waits for its own texture's present, two frames back, and not for the last
    ShownWaits waits;
    for (uint64_t frame = 1; frame <= 30; frame++) {
      auto &texture = back[frame % 3];
      auto value = waits.WaitBefore(waits.Written(&texture));
      CHECK(value == (frame > 3 ? frame - 3 : 0));
      auto present = waits.Presented(&texture);
      CHECK(!present.now);
      waits.Flushed(present, frame, false);
    }
    // a wait for a later present is one for those before it
    CHECK(waits.WaitBefore(waits.Written(&back[0])) == 30 && !waits.WaitBefore(waits.Written(&back[1])));
  }
  {
    // more textures than slots: whoever takes a slot has the queue wait at once, which covers the one it took it from
    ShownWaits waits;
    uint64_t value = 0;
    for (auto &texture : back) {
      auto present = waits.Presented(&texture);
      CHECK(present.now == (value >= ShownWaits::kSlots));
      waits.Flushed(present, ++value, present.now);
    }
    CHECK(!waits.Written(&back[0]) && !waits.Written(&back[1]));
    CHECK(waits.Written(&back[2]) && !waits.WaitBefore(0xff));
  }
}

// random frames against random back buffers: no texture is written while a present may still read it, the queue doesn't
// deadlock, and it waits less than once a frame
void
ShownWaitsOnTheQueue() {
  for (unsigned seed = 0; seed < 40; seed++) {
    Reset();
    std::mt19937 rng(seed);
    const unsigned textures = 1 + rng() % 12;
    std::vector<int> back(textures);
    Queue queue({.metal4 = true, .mtl3_present = true, .shown_write = true});
    CHECK(queue.mtl4->mode().present_fences);
    ChunkEvent end;
    gw2::ShownWaits waits;
    std::array<gw2::Mtl4Chunk, 3> chunks;
    for (unsigned frame = 0; frame < 60; frame++) {
      auto &chunk = chunks[frame % chunks.size()];
      queue.mtl4->Wait(chunk);
      chunk.Reset();
      gw2::Mtl4Encoding encoding(*queue.mtl4, chunk);
      const unsigned at = frame % textures;
      // as it is recorded: the present after the write to what it reads
      auto written = waits.Written(&back[at]);
      auto present = waits.Presented(&back[at]);
      Encode(encoding, "offscreen");
      if (auto value = waits.WaitBefore(written))
        encoding.WaitShown(value);
      Encode(encoding, "write" + std::to_string(at));
      Present(encoding, waits, present, "present" + std::to_string(at));
      end.Finish(encoding);
      for (unsigned steps = rng() % 12; steps; steps--)
        metal.Advance();
    }
    for (auto &chunk : chunks) {
      queue.mtl4->Wait(chunk);
      chunk.Reset();
    }
    metal.Run();
    CHECK(metal.Idle() && metal.events[end.event.handle] == 60);
    // each texture's writes and presents take turns
    std::map<std::string, char> last;
    unsigned presents = 0;
    for (auto &work : metal.ran) {
      const bool write = work.starts_with("write");
      if (!write && !work.starts_with("present"))
        continue;
      auto &before = last[work.substr(write ? 5 : 7)];
      CHECK(before != (write ? 'w' : 'p') && (write || before == 'w'));
      before = write ? 'w' : 'p';
      presents += !write;
    }
    CHECK(presents == 60);
  }
}

// a frame's work up to its first write to a presented texture does not wait for the drawable
void
WritesWaitLate() {
  for (bool write : {false, true}) {
    Reset();
    Queue queue({.metal4 = true, .mtl3_present = true, .shown_write = write});
    ChunkEvent end, drawable;
    gw2::ShownWaits waits;
    gw2::Mtl4Chunk chunk;
    gw2::Mtl4Encoding encoding(*queue.mtl4, chunk);
    int back;
    auto present = write ? waits.Presented(&back) : gw2::ShownWaits::Present{};
    // the display holds the drawable, as a Metal 3 command buffer before the present
    auto held = WMT::CommandQueue{kMetal3}.commandBuffer();
    held.encodeWaitForEvent(drawable.event, 1);
    held.commit();
    Encode(encoding, "frame");
    Present(encoding, waits, present, "present");
    Encode(encoding, "offscreen");
    if (auto value = waits.WaitBefore(waits.Written(&back)))
      encoding.WaitShown(value);
    Encode(encoding, "write");
    end.Finish(encoding);
    metal.Run();
    CHECK((metal.ran == (write ? Strings{"frame", "fences", "offscreen"} : Strings{"frame"})));
    MTLSharedEvent_signalValue(drawable.event, 1);
    metal.Run();
    CHECK((metal.ran == (write ? Strings{"frame", "fences", "offscreen", "present", "write"}
                               : Strings{"frame", "present", "offscreen", "write"})));
    queue.mtl4->Wait(chunk);
  }
}

// a present that failed signals nothing: the finish thread does, and the frames after it run
void
FailedPresents() {
  Reset();
  {
    Queue queue({.metal4 = true, .mtl3_present = true});
    ChunkEvent end;
    gw2::ShownWaits waits;
    std::array<gw2::Mtl4Chunk, 6> chunks;
    for (unsigned at = 0; at < chunks.size(); at++) {
      gw2::Mtl4Encoding encoding(*queue.mtl4, chunks[at]);
      Encode(encoding, "draw");
      Present(encoding, waits, {}, "present", at == 1 || at == 2 || at == 4);
      Encode(encoding, "after");
      end.Finish(encoding);
    }
    metal.Run();
    CHECK(metal.events[end.event.handle] == 1);
    for (auto &chunk : chunks) {
      queue.mtl4->Wait(chunk);
      CHECK(!chunk.Failed());
      chunk.Reset();
    }
    metal.Run();
    CHECK(metal.events[end.event.handle] == 6 && metal.Idle());
  }

  struct Event {
    uint64_t value;
    uint64_t signaledValue() const { return value; }
    void signalValue(uint64_t to) { value = to; }
  };
  gw2::ShownRepair repair;
  Event shown{3};
  CHECK(!repair.Completed(shown, 4, false) && shown.value == 3);
  // the GPU got past it
  shown.value = 5;
  CHECK(!repair.Completed(shown, 5, true) && shown.value == 5);
  CHECK(repair.Completed(shown, 6, true) && shown.value == 6);
  // a GPU signal of 7 fell between the CPU's read and its set: the next one, which did not fail, is looked at too
  CHECK(repair.Completed(shown, 7, false) && shown.value == 7);
  shown.value = 9;
  CHECK(!repair.Completed(shown, 8, false) && shown.value == 9);
}

// the process ends with work on the GPU and no other thread (CommandQueue::Shutdown): nothing is released, waited for
// or reset. a queue that goes the other way has waited, and leaves nothing
void
DetachLeavesTheGPUAlone() {
  Reset();
  // the process's, as the leak checker sees it
  static std::array<gw2::Mtl4Chunk *, 2> abandoned;
  static gw2::Mtl4Queue *left;
  static gw2::DeviceResidency *set;
  std::map<obj_handle_t, int> references;
  {
    struct {
      std::array<gw2::Mtl4Chunk, 2> chunks;
      gw2::QueueResidency residency;
      std::unique_ptr<gw2::Mtl4Queue> mtl4;
    } queue;
    set = new gw2::DeviceResidency;
    gw2::Mtl4Missing missing;
    queue.mtl4 = gw2::Mtl4Queue::Make(
        kDevice, {.metal4 = true, .mtl3_present = true, .shown_write = true}, *set, queue.residency, [] {}, missing
    );
    CHECK(queue.mtl4);
    ChunkEvent end;
    gw2::ShownWaits waits;
    int back;
    {
      gw2::Mtl4Encoding encoding(*queue.mtl4, queue.chunks[0]);
      Encode(encoding, "draw");
      Present(encoding, waits, waits.Presented(&back), "present");
      encoding.encodeSignalEvent(end.event, 1);
      Encode(encoding, "after");
      end.value = 1;
      end.Finish(encoding);
      // the encode thread ended in the middle of this one
      gw2::Mtl4Encoding unfinished(*queue.mtl4, queue.chunks[1]);
      Encode(unfinished, "half");
    }
    NSObject_retain(end.event);
    references = metal.references;
    for (unsigned at = 0; at < abandoned.size(); at++) {
      abandoned[at] = new gw2::Mtl4Chunk(std::move(queue.chunks[at]));
      CHECK(queue.chunks[at].Empty());
    }
    left = queue.mtl4.release();
  }
  // all but ChunkEvent's own
  CHECK(metal.references.size() == references.size() && !metal.allocators);
  CHECK(abandoned[0]->buffers.size() == 2 && abandoned[0]->handoffs.size() == 1 && abandoned[1]->open && left && set);
  // the GPU goes on as long as it is let
  metal.Run();
  CHECK((metal.ran == Strings{"draw", "fences", "present", "after"}));
}

void
MarksHeldOperands() {
  constexpr obj_handle_t held = 11, other = 12;
  std::vector<std::unique_ptr<char[]>> storage;
  wmtcmd_blit_nop head{};
  head.type = WMTBlitCommandNop;
  auto tail = reinterpret_cast<wmtcmd_base *>(&head);
  std::vector<std::pair<const wmtcmd_base *, uint16_t>> expected;
  auto add = [&]<typename Command>(Command, WMTBlitCommandType type) {
    auto command = new (storage.emplace_back(new char[sizeof(Command)]()).get()) Command{};
    command->type = type;
    // what a recorded command has there is anything
    command->reserved[0] = 0xffff;
    auto base = reinterpret_cast<wmtcmd_base *>(command);
    tail->next.set(base);
    tail = base;
    return command;
  };
  auto copies = [&]<typename Command>(Command of, WMTBlitCommandType type) {
    for (unsigned which = 0; which < 4; which++) {
      auto command = add(of, type);
      command->src = which & 1 ? held : other;
      command->dst = which & 2 ? held : other;
      expected.push_back({reinterpret_cast<wmtcmd_base *>(command), uint16_t(which)});
    }
  };
  copies(wmtcmd_blit_copy_from_buffer_to_buffer{}, WMTBlitCommandCopyFromBufferToBuffer);
  copies(wmtcmd_blit_copy_from_buffer_to_texture{}, WMTBlitCommandCopyFromBufferToTexture);
  copies(wmtcmd_blit_copy_from_buffer_to_texture_withblitoption{},
         WMTBlitCommandCopyFromBufferToTextureWithBlitOption);
  copies(wmtcmd_blit_copy_from_texture_to_buffer{}, WMTBlitCommandCopyFromTextureToBuffer);
  copies(wmtcmd_blit_copy_from_texture_to_buffer_withblitoption{},
         WMTBlitCommandCopyFromTextureToBufferWithBlitOption);
  copies(wmtcmd_blit_copy_from_texture_to_texture{}, WMTBlitCommandCopyFromTextureToTexture);
  copies(wmtcmd_blit_copy_texture{}, WMTBlitCommandCopyTexture);
  auto fill = add(wmtcmd_blit_fillbuffer{}, WMTBlitCommandFillBuffer);
  fill->buffer = held;
  expected.push_back({reinterpret_cast<wmtcmd_base *>(fill), 0});

  static_assert(WMTBlitHeldSource == 1 && WMTBlitHeldDestination == 2);
  gw2::MarkHeldOperands(&head, [&](obj_handle_t handle) { return handle == held; });
  for (auto &[command, operands] : expected)
    CHECK(command->reserved[0] == operands);
}

void
Timestamps() {
  using gw2::TimestampNanoseconds;
  CHECK(TimestampNanoseconds(24, 24'000'000) == 1000);
  CHECK(TimestampNanoseconds(0, 24'000'000) == 0);
  CHECK(TimestampNanoseconds(123, 1'000'000'000) == 123);
  CHECK(TimestampNanoseconds(123, 0) == 123);
  // an error's value, and a machine that has been on for years
  CHECK(TimestampNanoseconds(UINT64_MAX, 24'000'000) == UINT64_MAX);
  constexpr uint64_t years = 24'000'000ull * 3600 * 24 * 365 * 10;
  CHECK(TimestampNanoseconds(years + 12, 24'000'000) == years / 24 * 1000 + 500);
}

void
GpuSpans() {
  gw2::GpuSpan span;
  CHECK(!span.start && !span.end);
  // a chunk with nothing to run has no times
  span.Add(0, 0);
  CHECK(!span.start && !span.end);
  // the handoffs come after the Metal 4 command buffers, whenever they ran
  span.Add(200, 300);
  span.Add(0, 0);
  span.Add(100, 150);
  span.Add(250, 400);
  span.Add(0, 0);
  CHECK(span.start == 100 && span.end == 400);
}

// the encode and the finish thread, as CommandQueue has them, for the thread sanitizer
void
TwoThreads() {
  Reset();
  {
    Queue queue({.metal4 = true, .mtl3_present = true, .shown_write = true});
    ChunkEvent end;
    constexpr unsigned kFrames = 500;
    std::array<gw2::Mtl4Chunk, 4> chunks;
    std::atomic<unsigned> encoded{0}, finished{0};
    std::thread finish([&] {
      for (unsigned at = 0; at < kFrames; at++) {
        while (encoded.load(std::memory_order_acquire) <= at)
          std::this_thread::yield();
        auto &chunk = chunks[at % chunks.size()];
        queue.mtl4->Wait(chunk);
        CHECK(!chunk.Failed());
        chunk.Reset();
        finished.store(at + 1, std::memory_order_release);
      }
    });
    gw2::ShownWaits waits;
    int back[2];
    for (unsigned at = 0; at < kFrames; at++) {
      while (at - finished.load(std::memory_order_acquire) >= chunks.size())
        std::this_thread::yield();
      std::unique_lock lock(metal.mutex);
      gw2::Mtl4Encoding encoding(*queue.mtl4, chunks[at % chunks.size()]);
      auto written = waits.Written(&back[at % 2]);
      auto present = waits.Presented(&back[at % 2]);
      if (auto value = waits.WaitBefore(written))
        encoding.WaitShown(value);
      Encode(encoding, "write");
      Present(encoding, waits, present, "present", at % 50 == 49);
      end.Finish(encoding);
      lock.unlock();
      encoded.store(at + 1, std::memory_order_release);
    }
    finish.join();
    metal.Run();
    CHECK(metal.events[end.event.handle] == kFrames && metal.Idle());
  }
}

} // namespace

int
main() {
  SwitchesAreOff();
  FallsBack();
  AllocatorsAreReused();
  EventsSplitBuffers();
  DebugGroupsEndInTheirBuffer();
  Metal4Presents();
  PresentsOnMetal3();
  ShownWaitsForWrites();
  ShownWaitsOnTheQueue();
  WritesWaitLate();
  FailedPresents();
  DetachLeavesTheGPUAlone();
  MarksHeldOperands();
  Timestamps();
  GpuSpans();
  TwoThreads();
}
