// contract: a D3D11 chunk's work and its presents run on the Metal 4 queue in the order the application gave them,
// whichever of them fails; a present has a command buffer of its own, and only what comes after it waits for its
// drawable; no command buffer goes before the GPU is done with it (mullion_metal4.hpp). a spatial scaler for that
// queue is a Metal 4 one, or a Metal 3 one that says so where MetalFX makes none, whose work the queue waits for, and
// lives as long as a chunk holds it (mullion_scaler.hpp). the bridge is a fake here: two queues that run command
// buffers, signals and waits one at a time, each only once what it waits for has come
#include "../../src/mullion/mullion_metal4.hpp"
#include "log/log.hpp"
#include "mullion_heartbeat.hpp"
#include "mullion_scaler.hpp"
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>

using namespace mullion;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

struct Step {
  enum Kind { Work, Done, Signal, Wait, Drawable } kind;
  obj_handle_t object;
  uint64_t value = 0;
};

struct Buffer {
  bool metal4 = false;
  obj_handle_t queue = 0, event = 0;
  uint64_t value = 0;
  std::vector<Step> waits, signals;
  std::string work;
  int groups = 0;
  obj_handle_t residency = 0, drawable = 0;
  bool committed = false, done = false, fails = false, refused = false;
};

static constexpr obj_handle_t kDevice = 1, kSet = 2, kMetal3 = 3;
static std::recursive_mutex fake;
static std::map<obj_handle_t, int> references{{kSet, 1}, {kMetal3, 1}};
static std::map<obj_handle_t, Buffer> buffers;
static std::map<obj_handle_t, uint64_t> events;
static std::map<obj_handle_t, std::deque<Step>> queues{{kMetal3, {}}};
static obj_handle_t next = 100;
// the work done, in the order it was
static std::string ran;
// which queue runs where both can
static bool metal4_first = false;
static bool no_drawable_is_free = false;
// an event and the values the GPU gave it
static obj_handle_t watched = 0;
static std::vector<uint64_t> signals;
// what this Metal has
static bool family = true, queue = true, sets_on_queue = false;
static int events_left = 1000, fences_left = 1000;
// what its MetalFX makes: scalers of Metal 3 and of Metal 4
static bool scalers3 = true, scalers4 = true;
static std::string asked;

static obj_handle_t
Make() {
  std::lock_guard lock(fake);
  references[++next] = 1;
  return next;
}
static bool
Lives(obj_handle_t object) {
  return references.count(object);
}

// one step of either queue; false when both wait or have nothing left
static bool
Advance() {
  std::lock_guard lock(fake);
  std::vector<obj_handle_t> order;
  for (auto &queue : queues)
    order.insert(metal4_first ? order.begin() : order.end(), queue.first);
  for (auto handle : order) {
    auto &steps = queues[handle];
    if (steps.empty())
      continue;
    auto step = steps.front();
    EXPECT(Lives(step.object));
    if (step.kind == Step::Wait && events[step.object] < step.value)
      continue;
    if (step.kind == Step::Drawable && no_drawable_is_free)
      continue;
    if (step.kind == Step::Signal) {
      events[step.object] = step.value;
      if (step.object == watched)
        signals.push_back(step.value);
    }
    if (step.kind == Step::Work && !buffers.at(step.object).fails)
      ran += buffers.at(step.object).work;
    if (step.kind == Step::Done)
      buffers.at(step.object).done = true;
    steps.pop_front();
    return true;
  }
  return false;
}

// a GPU that can do nothing more never finishes the buffer
static void
Finish(obj_handle_t handle) {
  for (;;) {
    std::lock_guard lock(fake);
    if (buffers.at(handle).done)
      return;
    EXPECT(buffers.at(handle).committed && Advance());
  }
}

void
NSObject_retain(obj_handle_t object) {
  std::lock_guard lock(fake);
  EXPECT(Lives(object));
  references[object]++;
}
void
NSObject_release(obj_handle_t object) {
  std::lock_guard lock(fake);
  EXPECT(Lives(object));
  if (--references[object])
    return;
  if (auto buffer = buffers.find(object); buffer != buffers.end() && buffer->second.metal4)
    EXPECT(buffer->second.done && !buffer->second.groups);
  references.erase(object);
}
obj_handle_t
NSObject_description(obj_handle_t) {
  return 0;
}
uint64_t
NSString_lengthOfBytesUsingEncoding(obj_handle_t, enum WMTStringEncoding) {
  return 0;
}
uint32_t
NSString_getCString(obj_handle_t, char *buffer, uint64_t, enum WMTStringEncoding) {
  *buffer = 0;
  return true;
}
bool
MTLDevice_supportsFamily(obj_handle_t, enum WMTGPUFamily asked) {
  return family && asked == WMTGPUFamilyMetal4;
}
obj_handle_t
MTLDevice_newMTL4CommandQueue(obj_handle_t) {
  if (!queue)
    return 0;
  auto made = Make();
  queues[made];
  return made;
}
obj_handle_t
MTLDevice_newSharedEvent(obj_handle_t) {
  return events_left-- > 0 ? Make() : 0;
}
obj_handle_t
MTLDevice_newFence(obj_handle_t) {
  return fences_left-- > 0 ? Make() : 0;
}
bool
MTLDevice_supportsFXSpatialScaler(obj_handle_t) {
  return scalers3;
}
obj_handle_t
MTLDevice_newSpatialScaler(
    obj_handle_t, const struct WMTFXSpatialScalerInfo *, struct WMTFXSpatialScalerUsage *usage
) {
  asked += '3';
  *usage = {WMTTextureUsageShaderRead, WMTTextureUsageShaderWrite};
  return scalers3 ? Make() : 0;
}
obj_handle_t
MTLDevice_newSpatialScaler4(
    obj_handle_t, const struct WMTFXSpatialScalerInfo *, struct WMTFXSpatialScalerUsage *usage
) {
  asked += '4';
  *usage = {WMTTextureUsageShaderRead, WMTTextureUsageRenderTarget};
  return scalers4 ? Make() : 0;
}
void
MTL4CommandBuffer_encodeSpatialScale(
    obj_handle_t handle, obj_handle_t scaler, obj_handle_t, obj_handle_t, obj_handle_t fence
) {
  std::lock_guard lock(fake);
  EXPECT(Lives(scaler) && Lives(fence) && !buffers.at(handle).committed);
  buffers.at(handle).work += "x";
}
uint64_t
MTLDevice_queryTimestampFrequency(obj_handle_t) {
  return 24'000'000;
}
obj_handle_t
MTLDevice_newResidencySet(obj_handle_t, uint64_t, obj_handle_t *) {
  NSObject_retain(kSet);
  return kSet;
}
void
MTLCommandQueue_addResidencySet(obj_handle_t, obj_handle_t set) {
  EXPECT(set == kSet);
  sets_on_queue = true;
}
void
MTLResidencySet_addAllocations(obj_handle_t, const obj_handle_t *, uint64_t) {}
void
MTLResidencySet_removeAllocations(obj_handle_t, const obj_handle_t *, uint64_t) {}
void
MTLResidencySet_commit(obj_handle_t) {}
void
MTLResidencySet_requestResidency(obj_handle_t) {}

obj_handle_t
MTL4CommandBuffer_new(
    obj_handle_t queue, obj_handle_t, obj_handle_t event, uint64_t value, obj_handle_t residency,
    struct WMTMetal4BindingCounts bindings
) {
  EXPECT(bindings.buffers <= 31 && bindings.textures <= 128 && bindings.samplers <= 16);
  std::lock_guard lock(fake);
  auto made = Make();
  buffers[made] = {.metal4 = true, .queue = queue, .event = event, .value = value, .residency = residency};
  return made;
}
// an encoder is its command buffer here
obj_handle_t
MTL4CommandBuffer_encoder(
    obj_handle_t buffer, enum WMTMetal4Stream, const struct WMTRenderPassInfo *, struct WMTSampleBufferAttachmentInfo *
) {
  std::lock_guard lock(fake);
  EXPECT(!buffers.at(buffer).committed);
  return buffer;
}
void
MTL4CommandBuffer_commit(obj_handle_t handle) {
  std::lock_guard lock(fake);
  auto &buffer = buffers.at(handle);
  EXPECT(!buffer.committed && !buffer.groups);
  buffer.committed = true;
  // one that couldn't be encoded never reaches the queue, nor does its drawable
  if (buffer.refused) {
    buffer.done = true;
    return;
  }
  if (buffer.drawable)
    queues.at(buffer.queue).push_back({Step::Drawable, handle});
  for (auto step : {Step{Step::Work, handle}, {Step::Done, handle}, {Step::Signal, buffer.event, buffer.value}})
    queues.at(buffer.queue).push_back(step);
}
void
MTL4CommandBuffer_present(obj_handle_t handle, obj_handle_t drawable, double) {
  std::lock_guard lock(fake);
  auto &buffer = buffers.at(handle);
  EXPECT(!buffer.committed && !buffer.drawable && drawable);
  buffer.drawable = drawable;
}
void
MTL4CommandBuffer_waitUntilCompleted(obj_handle_t handle) {
  Finish(handle);
}
struct WMTMetal4Feedback
MTL4CommandBuffer_feedback(obj_handle_t handle) {
  std::lock_guard lock(fake);
  auto &buffer = buffers.at(handle);
  return {.status = uint32_t(
              !buffer.done                      ? WMTCommandBufferStatusCommitted
              : buffer.fails || buffer.refused ? WMTCommandBufferStatusError
                                               : WMTCommandBufferStatusCompleted
          )};
}
void
MTL4CommandQueue_event(obj_handle_t queue, obj_handle_t event, uint64_t value, bool wait) {
  std::lock_guard lock(fake);
  queues.at(queue).push_back({wait ? Step::Wait : Step::Signal, event, value});
}
obj_handle_t
MTLCommandQueue_commandBuffer(obj_handle_t queue) {
  std::lock_guard lock(fake);
  auto made = Make();
  buffers[made] = {.queue = queue};
  return made;
}
void
MTLCommandBuffer_encodeWaitForEvent(obj_handle_t handle, obj_handle_t event, uint64_t value) {
  std::lock_guard lock(fake);
  buffers.at(handle).waits.push_back({Step::Wait, event, value});
}
void
MTLCommandBuffer_encodeSignalEvent(obj_handle_t handle, obj_handle_t event, uint64_t value) {
  std::lock_guard lock(fake);
  buffers.at(handle).signals.push_back({Step::Signal, event, value});
}
void
MTLCommandBuffer_commit(obj_handle_t handle) {
  std::lock_guard lock(fake);
  auto &buffer = buffers.at(handle);
  auto &steps = queues.at(buffer.queue);
  buffer.committed = true;
  steps.insert(steps.end(), buffer.waits.begin(), buffer.waits.end());
  steps.push_back({Step::Work, handle});
  // a command buffer that failed signals nothing
  if (!buffer.fails)
    steps.insert(steps.end(), buffer.signals.begin(), buffer.signals.end());
  steps.push_back({Step::Done, handle});
}
void
MTLCommandBuffer_waitUntilCompleted(obj_handle_t handle) {
  Finish(handle);
}
enum WMTCommandBufferStatus
MTLCommandBuffer_status(obj_handle_t handle) {
  return WMTCommandBufferStatus(MTL4CommandBuffer_feedback(handle).status);
}
void
MTLCommandBuffer_pushDebugGroup(obj_handle_t handle, obj_handle_t) {
  std::lock_guard lock(fake);
  EXPECT(!buffers.at(handle).committed);
  buffers.at(handle).groups++;
}
void
MTLCommandBuffer_popDebugGroup(obj_handle_t handle) {
  std::lock_guard lock(fake);
  EXPECT(!buffers.at(handle).committed && buffers.at(handle).groups-- > 0);
}
uint64_t
MTLSharedEvent_signaledValue(obj_handle_t event) {
  std::lock_guard lock(fake);
  return events[event];
}
void
MTLSharedEvent_signalValue(obj_handle_t event, uint64_t value) {
  std::lock_guard lock(fake);
  events[event] = value;
}
// times out once the GPU can do nothing more
bool
MTLSharedEvent_waitUntilSignaledValue(obj_handle_t event, uint64_t value, uint64_t) {
  while (MTLSharedEvent_signaledValue(event) < value)
    if (!Advance())
      return false;
  return true;
}
void
mullion::heartbeat::Submitted() {}
void
mullion::Logger::err(const std::string &) {}
static unsigned warnings;
void
mullion::Logger::warn(const std::string &) {
  warnings++;
}

// a D3D11 queue: chunks that are encoded and waited for in order
struct Queue {
  std::unique_ptr<Metal4Queue> metal4 = Metal4Queue::Create(WMT::Device{kDevice}, DeviceResidency::Create({kDevice}));
  WMT::Reference<WMT::SharedEvent> event{Make()};
  uint64_t value = 0;

  void
  Finish(Metal4Encoding &encoding) {
    encoding.Finish(event, ++value);
  }
  void
  Wait(Submissions &chunk, uint64_t value) {
    metal4->Wait(chunk, event, value);
    EXPECT(event.signaledValue() >= value);
    for (auto &submission : chunk.cmdbufs)
      EXPECT(submission.status() >= WMTCommandBufferStatusCompleted);
    chunk.clear();
  }
};

static void
Encode(Metal4Encoding &encoding, const char *work, bool fails = false) {
  auto encoder = encoding.blitCommandEncoder();
  std::lock_guard lock(fake);
  buffers.at(encoder.handle).work += work;
  buffers.at(encoder.handle).fails |= fails;
}

enum class Shows { Frame, NoDrawable, GpuError, Refused };

// as flushCommands presents
static void
Present(Metal4Encoding &encoding, Submissions &chunk, const char *work, Shows shows = Shows::Frame) {
  auto cmdbuf = encoding.BeginPresent();
  std::lock_guard lock(fake);
  // what came before is on its way, however long the drawable takes
  for (size_t i = 0; i + 1 < chunk.cmdbufs.size(); i++)
    EXPECT(buffers.at(chunk.cmdbufs[i].visit([](auto &cmdbuf) { return cmdbuf.handle; })).committed);
  auto &buffer = buffers.at(cmdbuf.blitCommandEncoder().handle);
  // the presenter's own textures are in no set the queue has
  EXPECT(!buffer.committed && buffer.work.empty() && buffer.residency == kSet);
  buffer.work = work;
  buffer.fails = shows == Shows::GpuError;
  buffer.refused = shows == Shows::Refused;
  if (shows != Shows::NoDrawable)
    cmdbuf.presentDrawableAfterMinimumDuration({77}, 1. / 60);
  encoding.CommitPresent();
  EXPECT(buffer.committed);
}

// as flushCommands hands a scaler that only Metal 3 has to Metal 3
static void
Upscale(Metal4Encoding &encoding, const char *work, bool fails = false) {
  Encode(encoding, "");
  auto cmdbuf = WMT::CommandQueue{kMetal3}.commandBuffer();
  encoding.BeginMetal3(cmdbuf);
  {
    std::lock_guard lock(fake);
    buffers.at(cmdbuf.handle).work = work;
    buffers.at(cmdbuf.handle).fails = fails;
  }
  encoding.CommitMetal3(cmdbuf);
}

static void
Times() {
  GpuSpan span;
  span.Add(0, 0);
  EXPECT(!span.start && !span.end);
  // one that ran nothing has no start
  span.Add(0, 50);
  EXPECT(!span.start && !span.end);
  span.Add(200, 300);
  span.Add(0, 0);
  span.Add(100, 250);
  EXPECT(span.start == 100 && span.end == 300);

  constexpr uint64_t none = ~uint64_t(0), second = 1'000'000'000;
  EXPECT(TimestampNanoseconds(24'000'000, 24'000'000) == second);
  EXPECT(TimestampNanoseconds(3, 24'000'000) == 125);
  EXPECT(TimestampNanoseconds(12345, second) == 12345);
  // a year of ticks
  EXPECT(TimestampNanoseconds(24'000'000ull * 31'536'000 + 12, 24'000'000) == 31'536'000 * second + 500);
  EXPECT(TimestampNanoseconds(0, 24'000'000) == none && TimestampNanoseconds(none, 24'000'000) == none);
  EXPECT(TimestampNanoseconds(7, 0) == 7);
}

static void
FallsBack() {
  auto none = [] { return !Metal4Queue::Create(WMT::Device{kDevice}, DeviceResidency::Create({kDevice})); };
  family = false;
  EXPECT(none() && warnings == 1);
  family = true, queue = false;
  EXPECT(none() && warnings == 2);
  queue = true;
  for (int left = 0; left < 3; left++) {
    events_left = left;
    EXPECT(none());
  }
  EXPECT(warnings == 5 && !sets_on_queue);
  events_left = 1000;
  EXPECT(!none() && warnings == 5 && sets_on_queue);
}

static void
Orders() {
  Queue queue;
  Submissions chunks[4];
  ran.clear();
  {
    Metal4Encoding encoding(*queue.metal4, chunks[0]);
    Encode(encoding, "a");
    Upscale(encoding, "[u]");
    Encode(encoding, "b");
    Present(encoding, chunks[0], "[1]");
    Encode(encoding, "c");
    auto before = chunks[0].cmdbufs.size();
    Encode(encoding, "d");
    EXPECT(chunks[0].cmdbufs.size() == before && before == 5);
    queue.Finish(encoding);
  }
  {
    // two presents with nothing between them, the second at the chunk's end
    Metal4Encoding encoding(*queue.metal4, chunks[1]);
    Present(encoding, chunks[1], "[2]");
    Present(encoding, chunks[1], "[3]");
    queue.Finish(encoding);
    EXPECT(chunks[1].cmdbufs.size() == 2);
  }
  // no encoder, then a wait at the end, with events only the chunk keeps
  for (int i : {2, 3}) {
    WMT::Reference<WMT::SharedEvent> signalled(Make()), waited(Make());
    waited.signalValue(1);
    Metal4Encoding encoding(*queue.metal4, chunks[i]);
    if (i == 3)
      Encode(encoding, "f");
    encoding.encodeSignalEvent(signalled, 1);
    encoding.encodeWaitForEvent(waited, 1);
    queue.Finish(encoding);
    EXPECT(chunks[i].cmdbufs.size() == size_t(i - 1));
  }
  for (uint64_t i = 0; i < 4; i++)
    queue.Wait(chunks[i], i + 1);
  EXPECT(ran == "a[u]b[1]cd[2][3]f");
}

// a frame is one command buffer for its work and one for its present, and only a present's has a set beside the
// queue's. one that has to wait for its drawable holds up neither the frame's work nor the encoding of the next frame
static void
Frames() {
  Queue queue;
  Submissions chunks[3];
  signals.clear();
  watched = queue.event;
  ran.clear();
  no_drawable_is_free = true;
  for (int i = 0; i < 3; i++) {
    Metal4Encoding encoding(*queue.metal4, chunks[i]);
    Encode(encoding, "s");
    // the second frame is dropped
    Present(encoding, chunks[i], "p", i == 1 ? Shows::NoDrawable : Shows::Frame);
    if (i == 2)
      Encode(encoding, "after");
    queue.Finish(encoding);
    EXPECT(chunks[i].cmdbufs.size() == (i == 2 ? 3 : 2));
    for (size_t k = 0; k < chunks[i].cmdbufs.size(); k++) {
      auto &buffer = buffers.at(chunks[i].cmdbufs[k].visit([](auto &cmdbuf) { return cmdbuf.handle; }));
      EXPECT(buffer.metal4 && buffer.residency == (k == 1 ? kSet : 0) && !buffer.drawable == (k != 1 || i == 1));
    }
  }
  while (Advance())
    ;
  EXPECT(ran == "s" && signals.empty());
  no_drawable_is_free = false;
  for (uint64_t i = 0; i < 3; i++)
    queue.Wait(chunks[i], i + 1);
  EXPECT(ran == "spspspafter");
  EXPECT((signals == std::vector<uint64_t>{1, 2, 3}));
  watched = 0;
}

static void
Groups() {
  Queue queue;
  Submissions chunk;
  Metal4Encoding encoding(*queue.metal4, chunk);
  encoding.pushDebugGroup({});
  encoding.pushDebugGroup({});
  Encode(encoding, "");
  encoding.encodeSignalEvent(queue.event, 0);
  // closed while no buffer is open, then in one that opened them again
  encoding.popDebugGroup();
  Encode(encoding, "");
  EXPECT(buffers.at(encoding.blitCommandEncoder().handle).groups == 1);
  encoding.popDebugGroup();
  queue.Finish(encoding);
  EXPECT(chunk.cmdbufs.size() == 2);
  queue.Wait(chunk, 1);
}

// a present, the frame's work or its upscale fails, and the work after it still runs
static void
Failures() {
  enum { Refused, GpuError, Work, Scaler };
  for (auto fails : {Refused, GpuError, Work, Scaler}) {
    Queue queue;
    Submissions chunks[4];
    ran.clear();
    for (int i = 0; i < 4; i++) {
      bool now = i == 1 || i == 2;
      Metal4Encoding encoding(*queue.metal4, chunks[i]);
      Encode(encoding, "w", now && fails == Work);
      Upscale(encoding, "u", now && fails == Scaler);
      Present(encoding, chunks[i], "p",
              !now || fails > GpuError ? Shows::Frame : fails == Refused ? Shows::Refused : Shows::GpuError);
      queue.Finish(encoding);
    }
    for (int i = 0; i < 4; i++)
      queue.Wait(chunks[i], i + 1);
    EXPECT(ran == (fails == Work ? "wupupupwup" : fails == Scaler ? "wupwpwpwup" : "wupwuwuwup"));
  }
}

// the encode and the finish thread, with some upscales and presents that fail
static void
Threads() {
  Queue queue;
  std::mutex mutex;
  std::condition_variable changed;
  std::deque<Submissions> committed;
  constexpr uint64_t kChunks = 2000;
  std::thread finish([&] {
    for (uint64_t i = 1; i <= kChunks; i++) {
      std::unique_lock lock(mutex);
      changed.wait(lock, [&] { return !committed.empty(); });
      auto chunk = std::move(committed.front());
      committed.pop_front();
      lock.unlock();
      changed.notify_all();
      queue.Wait(chunk, i);
    }
  });
  for (uint64_t i = 0; i < kChunks; i++) {
    Submissions chunk;
    {
      Metal4Encoding encoding(*queue.metal4, chunk);
      Encode(encoding, "");
      if (i % 3 == 0)
        Upscale(encoding, "", i % 11 == 0);
      if (i % 5)
        Present(encoding, chunk, "", i % 7 == 0 ? Shows::GpuError : i % 7 == 1 ? Shows::Refused : Shows::Frame);
      queue.Finish(encoding);
    }
    std::unique_lock lock(mutex);
    changed.wait(lock, [&] { return committed.size() < 32; });
    committed.push_back(std::move(chunk));
    lock.unlock();
    changed.notify_all();
  }
  finish.join();
}

static void
Scalers() {
  auto make = [](bool metal4) { return asked.clear(), SpatialScaler::Create({kDevice}, {}, metal4); };
  auto live = references.size();
  {
    auto native = make(true);
    EXPECT(native && native->metal4() && native->scaler() && native->fence() && asked == "4");
    EXPECT(native->colorUsage() == WMTTextureUsageShaderRead && native->outputUsage() == WMTTextureUsageRenderTarget);
    // a Metal 3 queue never gets a Metal 4 one
    auto legacy = make(false);
    EXPECT(legacy && !legacy->metal4() && asked == "3" && legacy->outputUsage() == WMTTextureUsageShaderWrite);
    // Metal 3's scalers aren't asked about where Metal 4 has one
    scalers3 = false;
    EXPECT(make(true)->metal4() && asked == "4");
    EXPECT(!make(false) && asked.empty());
    scalers3 = true, scalers4 = false;
    auto fallback = make(true);
    EXPECT(fallback && !fallback->metal4() && asked == "43" && fallback->outputUsage() == WMTTextureUsageShaderWrite);
    scalers3 = false;
    EXPECT(!make(true) && asked == "4");
    scalers3 = scalers4 = true;
    // a scaler without its fence is none
    fences_left = 0;
    EXPECT(!make(false) && !make(true) && asked == "43");
    fences_left = 1000;
  }
  EXPECT(references.size() == live);

  // the cache drops a scaler that a chunk still holds, as its commands do until the GPU is done with it
  Queue queue;
  Submissions chunk;
  auto cached = make(true);
  auto held = cached;
  auto scaler = held->scaler().handle, fence = held->fence().handle;
  ran.clear();
  {
    Metal4Encoding encoding(*queue.metal4, chunk);
    Encode(encoding, "a");
    encoding.encodeSpatialScale(held->scaler(), {}, {}, held->fence());
    Encode(encoding, "b");
    cached = nullptr;
    queue.Finish(encoding);
  }
  EXPECT(chunk.cmdbufs.size() == 1 && !chunk.cmdbufs[0].handoff && Lives(scaler) && Lives(fence));
  queue.Wait(chunk, 1);
  EXPECT(ran == "axb");
  held = nullptr;
  EXPECT(!Lives(scaler) && !Lives(fence));
}

int
main() {
  Times();
  FallsBack();
  Scalers();
  Groups();
  for (bool first : {false, true}) {
    metal4_first = first;
    Orders();
    Frames();
    Failures();
  }
  Threads();
  std::puts("ok");
}
