// contract: a Metal 4 command buffer leaves nothing for the next. one that is never committed ends its commands before
// another takes its allocator (MTL4CommandBuffer beginCommandBufferWithAllocator:); a compute encoder finds no slot of
// its argument table as an earlier one left it, and a buffer replaces a function table in its slot; without a pipeline
// nothing is drawn or dispatched, whichever call that comes in, on Metal 3 as well; and a wait hears of an error whose
// event never comes within milliseconds. the functions are winemetal_unix.c's, as C++ (metal4_parts.py), and Metal's
// objects are fakes that take only what Metal does
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "winemetal_thunks.h"
#include "unix/mullion_metal4_state.h"

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)

// an object, or what a message returns
struct id {
  uint64_t bits;
  id() = default;
  template <typename T> id(T *object) : bits(reinterpret_cast<uintptr_t>(object)) {}
  id(uint64_t bits) : bits(bits) {}
  explicit operator bool() const { return bits; }
  operator uint64_t() const { return bits; }
  template <typename T> operator T *() const { return reinterpret_cast<T *>(uintptr_t(bits)); }
};
static const id nil(uint64_t(0));

using Arguments = std::vector<uint64_t>;
struct Object {
  int references = 1;
  virtual ~Object() = default;
  virtual void dealloc() {}
  virtual id
  Receive(const std::string &message, const Arguments &) {
    std::fprintf(stderr, "failed: an unknown message, %s\n", message.c_str()), std::_Exit(1);
  }
};
static std::vector<Object *> pool;
static void
Release(Object *object) {
  EXPECT(object->references > 0);
  if (--object->references)
    return;
  object->dealloc();
  delete object;
}
static void
DrainPool() {
  for (auto object : std::exchange(pool, {}))
    Release(object);
}
template <typename T>
static T *
New() {
  return new T();
}

using NTSTATUS = int;
using NSUInteger = uint64_t;
using MTLGPUAddress = uint64_t;
using MTLPrimitiveType = int;
using MTLStages = uint64_t;
using MTL4VisibilityOptions = uint64_t;
enum { STATUS_SUCCESS };
enum { MTL4CommandQueueErrorDomain, MTL4CommandQueueErrorOutOfMemory };
enum { MTLStageDispatch = 1, MTLStageBlit = 2, MTLStageAccelerationStructure = 4, MTLStageAll = 7 };
enum { MTL4VisibilityOptionDevice = 1, MTL4VisibilityOptionResourceAlias = 2 };
enum { MTL4TimestampGranularityPrecise };
constexpr uint64_t MTLCounterDontSample = ~0ull;
enum MTLRenderStages { MTLRenderStageVertex, MTLRenderStageFragment, MTLRenderStageObject, MTLRenderStageMesh };
#define YES true
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#ifndef NSEC_PER_SEC
#define NSEC_PER_SEC 1000000000ull
#endif
#ifndef DISPATCH_TIME_FOREVER
#define DISPATCH_TIME_FOREVER (~0ull)
#endif
struct MTLResourceID {
  uint64_t bits;
};
struct MTLSize {
  NSUInteger width, height, depth;
};
static MTLSize
MTLSizeMake(NSUInteger width, NSUInteger height, NSUInteger depth) {
  return {width, height, depth};
}
struct NSError : Object {
  id
  Receive(const std::string &message, const Arguments &) override {
    EXPECT(message == "errorWithDomain:code:userInfo:");
    pool.push_back(this);
    return this;
  }
};
struct MTL4CommitFeedback {
  NSError *error;
  double GPUStartTime, GPUEndTime;
};
static std::function<void(MTL4CommitFeedback)> handler;
struct MTL4CommitOptions : Object {
  id
  Receive(const std::string &message, const Arguments &) override {
    EXPECT(message == "addFeedbackHandler:");
    return nil;
  }
};
struct MTLResidencySetDescriptor : Object {};
struct MTL4RenderPassDescriptor : Object {};
struct MTL4ArgumentTableDescriptor : Object {
  NSUInteger maxBufferBindCount, maxTextureBindCount, maxSamplerStateBindCount;
  bool initializeBindings;
};
struct NSMutableSet : Object {
  std::vector<Object *> objects;
  id
  Receive(const std::string &message, const Arguments &given) override {
    Object *object = given.empty() ? nil : id(given[0]);
    if (message == "addObject:") {
      objects.push_back(object), object->references++;
      return nil;
    }
    if (message == "lastObject")
      return objects.empty() ? nil : id(objects.back());
    EXPECT(message == "removeLastObject" && !objects.empty());
    object = objects.back();
    objects.pop_back();
    Release(object);
    return nil;
  }
  void
  dealloc() override {
    for (auto object : objects)
      Release(object);
  }
};
using NSMutableArray = NSMutableSet;

static uint64_t
Bits(MTLResourceID resource) {
  return resource.bits;
}
static uint64_t
Bits(MTLSize size) {
  return size.width;
}
template <typename T>
static uint64_t
Bits(T value) {
  if constexpr (std::is_pointer_v<T>)
    return reinterpret_cast<uintptr_t>(value);
  else if constexpr (std::is_invocable_v<T, MTL4CommitFeedback>)
    return handler = value, 0;
  else
    return uint64_t(value);
}

struct Table : Object {
  std::map<uint64_t, uint64_t> buffers, textures;
  id
  Receive(const std::string &message, const Arguments &given) override {
    bool texture = message == "setTexture:atIndex:";
    EXPECT(texture || message == "setAddress:atIndex:" || message == "setResource:atBufferIndex:");
    auto &slots = texture ? textures : buffers;
    given[0] ? (void)(slots[given[1]] = given[0]) : (void)slots.erase(given[1]);
    return nil;
  }
};
struct Encoder : Object {
  Table *table = nullptr;
  bool open = true;
  uint64_t pipeline = 0;
  int runs = 0;
  id
  Receive(const std::string &message, const Arguments &given) override {
    EXPECT(open);
    if (message == "endEncoding")
      open = false;
    else if (message.starts_with("setArgumentTable:"))
      table = id(given[0]);
    else if (message == "setRenderPipelineState:" || message == "setComputePipelineState:") {
      EXPECT((pipeline = given[0]));
    } else if (message.starts_with("draw") || message.starts_with("dispatch")) {
      EXPECT(pipeline);
      runs++;
    } else {
      EXPECT(message == "updateFence:afterEncoderStages:" || message == "waitForFence:beforeEncoderStages:" ||
             message == "stages" || message == "barrierAfterEncoderStages:beforeEncoderStages:visibilityOptions:");
    }
    return nil;
  }
};
struct Allocator : Object {
  bool begun = false;
  id
  Receive(const std::string &message, const Arguments &) override {
    EXPECT(message == "reset" && !begun);
    return nil;
  }
};
struct CommandBuffer : Object {
  Allocator *allocator = nullptr;
  Encoder *encoder = nullptr;
  int ended = 0;
  id
  Receive(const std::string &message, const Arguments &given) override {
    if (message == "beginCommandBufferWithAllocator:") {
      allocator = id(given[0]);
      EXPECT(!allocator->begun);
      allocator->begun = true;
    } else if (message == "endCommandBuffer") {
      EXPECT(allocator->begun && !ended++ && !(encoder && encoder->open));
      allocator->begun = false;
    } else if (message == "renderCommandEncoderWithDescriptor:" || message == "computeCommandEncoder") {
      EXPECT(allocator->begun && !(encoder && encoder->open));
      pool.push_back(encoder = new Encoder);
      return encoder;
    } else {
      EXPECT(message == "useResidencySet:");
    }
    return nil;
  }
};
struct ResidencySet : Object {
  std::set<uint64_t> active;
  int add_batches = 0, remove_batches = 0, remove_alls = 0, commits = 0;
  id
  Receive(const std::string &message, const Arguments &given) override {
    if (message == "addAllocations:count:") {
      id *items = id(given[0]);
      NSUInteger count = given[1];
      EXPECT(count > 0);
      add_batches++;
      for (NSUInteger i = 0; i < count; i++)
        active.insert(items[i].bits);
    } else if (message == "removeAllocations:count:") {
      id *items = id(given[0]);
      NSUInteger count = given[1];
      EXPECT(count > 0);
      remove_batches++;
      for (NSUInteger i = 0; i < count; i++)
        active.erase(items[i].bits);
    } else if (message == "removeAllAllocations") {
      remove_alls++;
      active.clear();
    } else {
      EXPECT(message == "commit");
      commits++;
    }
    return nil;
  }
};
struct Resource : Object {
  bool is_texture = false;
  bool has_iosurface = false;
  int iosurface_checks = 0;
  int responds_checks = 0;
  int retains = 0;
  int releases = 0;
  id
  Receive(const std::string &message, const Arguments &) override {
    if (message == "respondsToSelector:") {
      responds_checks++;
      return uint64_t(is_texture);
    }
    if (message == "iosurface") {
      EXPECT(is_texture);
      iosurface_checks++;
      return uint64_t(has_iosurface);
    }
    std::fprintf(stderr, "failed: unexpected resource message %s\n", message.c_str()), std::_Exit(1);
  }
};
struct Drawable : Object {
  int presents = 0;
  id
  Receive(const std::string &message, const Arguments &) override {
    EXPECT(message == "present" || message == "presentAfterMinimumDuration:");
    presents++;
    return nil;
  }
};
static bool no_buffer;
struct Device : Object {
  int allocators = 0;
  id
  Receive(const std::string &message, const Arguments &) override {
    if (message == "newCommandBuffer")
      return no_buffer ? nil : id(new CommandBuffer);
    if (message == "newCommandAllocator")
      return allocators++, new Allocator;
    if (message == "newArgumentTableWithDescriptor:error:")
      return new Table;
    EXPECT(message == "newResidencySetWithDescriptor:error:");
    return new ResidencySet;
  }
};
// time passes only while somebody waits
static uint64_t now, signals_at, error_at;
static NSError *given_error;
struct Event : Object {
  id
  Receive(const std::string &message, const Arguments &given) override {
    EXPECT(message == "waitUntilSignaledValue:timeoutMS:");
    uint64_t end = now + given[1];
    EXPECT(end < 10000);
    if (handler && error_at <= end)
      std::exchange(handler, {})({given_error, 0, 0});
    now = std::min(end, std::max(now, signals_at));
    return uint64_t(signals_at <= end);
  }
};
// what is kept with an object, by its key
static std::map<std::pair<uint64_t, const void *>, uint64_t> associated;
enum { OBJC_ASSOCIATION_RETAIN_NONATOMIC };
static void ReleaseAssociated(Object *owner);

struct Queue : Object {
  Device *device;
  NSMutableArray allocators;
  id
  Receive(const std::string &message, const Arguments &) override {
    if (message == "device")
      return device;
    EXPECT(message == "commit:count:options:" || message == "signalEvent:value:" || message == "waitForDrawable:" ||
           message == "signalDrawable:");
    return nil;
  }
  void
  dealloc() override {
    allocators.dealloc();
    ReleaseAssociated(this);
  }
};

template <typename... Args>
static id
Send(id to, const char *text, Args... args) {
  std::string message = text;
  Arguments given{Bits(args)...};
  // small synthetic handles represent dummy textures, pipelines and function tables in encoder tests
  if (!to || message == "init" || message == "gpuResourceID")
    return to;
  if (to.bits < 0x10000)
    return (message == "iosurface" || message == "respondsToSelector:") ? nil : to;
  Object *object = to;
  if (message == "retain") {
    object->references++;
    if (auto *res = dynamic_cast<Resource *>(object))
      res->retains++;
  } else if (message == "release") {
    if (auto *res = dynamic_cast<Resource *>(object))
      res->releases++;
    Release(object);
  } else if (message == "autorelease") {
    pool.push_back(object);
  } else {
    return object->Receive(message, given);
  }
  return to;
}
struct Synchronized {
  explicit Synchronized(Object *) {}
};
using Dispatch_group_t = int *;
static Dispatch_group_t Dispatch_group_create() { return new int(0); }
static void Dispatch_release(Dispatch_group_t group) { delete group; }
static void Dispatch_group_enter(Dispatch_group_t group) { ++*group; }
static void Dispatch_group_leave(Dispatch_group_t group) { --*group; }
static void
Dispatch_group_wait(Dispatch_group_t group, uint64_t) {
  if (handler)
    std::exchange(handler, {})({given_error, 0, 0});
  EXPECT(!*group);
}

static id
objc_getAssociatedObject(id object, const void *key) {
  auto found = associated.find({object.bits, key});
  return found == associated.end() ? nil : id(found->second);
}
static void
objc_setAssociatedObject(id object, const void *key, id value, int) {
  EXPECT(object);
  auto it = associated.find({object.bits, key});
  if (value.bits >= 0x10000)
    static_cast<Object *>(value)->references++;
  if (it != associated.end() && it->second >= 0x10000)
    Release(static_cast<Object *>(id(it->second)));
  associated[{object.bits, key}] = value.bits;
}
static void
ReleaseAssociated(Object *owner) {
  uint64_t bits = id(owner).bits;
  for (auto it = associated.begin(); it != associated.end();) {
    if (it->first.first == bits) {
      uint64_t val = it->second;
      it = associated.erase(it);
      if (val >= 0x10000)
        Release(static_cast<Object *>(id(val)));
    } else {
      ++it;
    }
  }
}

struct MullionMetal4Buffer;
template <typename... Args> static id Send(MullionMetal4Buffer *to, const char *message, Args... args);
static NSMutableArray *metal4_allocators(Queue *queue) { return &queue->allocators; }
static MTLGPUAddress metal4_address(MullionMetal4Buffer *, obj_handle_t buffer) { return buffer; }
struct MullionMetal4Encoder;
static void metal4_begin_samples(MullionMetal4Encoder *, const void *) {}
static void metal4_stamp_after_blits(MullionMetal4Encoder *) {}
static bool SamplesVertexStage(const WMTSampleBufferAttachmentInfo *) { return false; }
#include "metal4_parts.hpp"

// a message to one of these, which has methods of its own
template <typename... Args>
static id
Send(MullionMetal4Buffer *to, const char *message, Args... args) {
  if (std::string(message) == "closeCompute")
    return to->closeCompute(), nil;
  if constexpr (sizeof...(args))
    return to->fail(id(args...)), nil;
  return Send(id(to), message);
}

struct Rig {
  Device device;
  Queue queue;
  Event event;
  Object fence;

  Rig() {
    queue.device = &device;
    now = 0, signals_at = 0, error_at = ~0ull, given_error = nullptr, handler = {};
  }
  // nothing holds what the test owns
  ~Rig() {
    EXPECT(queue.references == 1 && event.references == 1 && fence.references == 1);
    DrainPool();
    queue.dealloc();
  }

  MullionMetal4Buffer *
  Buffer(id residency = nil) {
    unixcall_metal4_new made{};
    made.queue = id(&queue), made.fence = id(&fence), made.event = id(&event);
    made.value = 1;
    made.residency = residency;
    made.bindings = {31, 128, 16};
    _MTL4CommandBuffer_new(&made);
    return id(made.ret);
  }
  MullionMetal4Encoder *
  Encode(MullionMetal4Buffer *buffer, bool render) {
    unixcall_metal4_encoder made{};
    made.buffer = id(buffer), made.kind = render ? WMTMetal4Render : WMTMetal4Compute;
    _MTL4CommandBuffer_encoder(&made);
    return id(made.ret);
  }
};
static Encoder &
Metal(MullionMetal4Encoder *state) {
  return *static_cast<Encoder *>(state->encoder);
}
static void
End(MullionMetal4Encoder *state) {
  unixcall_generic_obj_uint64_noret ended{};
  ended.handle = id(state);
  _MTL4CommandEncoder_endEncoding(&ended);
}
static void
Commit(MullionMetal4Buffer *buffer) {
  obj_handle_t handle = id(buffer);
  _MTL4CommandBuffer_commit(&handle);
}

// each command in a call of its own, as Presenter::encodeCommands makes them
template <typename Command>
static void
Render(MullionMetal4Encoder *state, WMTRenderCommandType type, Command command) {
  command.type = type;
  metal4_render(state, reinterpret_cast<const wmtcmd_base *>(&command));
}
template <typename Command>
static void
Compute(MullionMetal4Encoder *state, WMTComputeCommandType type, Command command) {
  command.type = type;
  metal4_compute(state, reinterpret_cast<const wmtcmd_base *>(&command));
}
static void
SetPipeline(MullionMetal4Encoder *state, obj_handle_t pipeline) {
  if (state->render) {
    wmtcmd_render_setpso command{};
    command.pso = pipeline;
    Render(state, WMTRenderCommandSetPSO, command);
  } else {
    wmtcmd_compute_setpso command{};
    command.pso = pipeline;
    command.threadgroup_size = {8, 8, 1};
    Compute(state, WMTComputeCommandSetPSO, command);
  }
}
static void
Run(MullionMetal4Encoder *state) {
  if (state->render) {
    Render(state, WMTRenderCommandDraw, wmtcmd_render_draw{});
    return;
  }
  wmtcmd_compute_dispatch command{};
  command.size = {1, 1, 1};
  Compute(state, WMTComputeCommandDispatch, command);
  Compute(state, WMTComputeCommandDispatchThreads, command);
}
static void
SetBuffer(MullionMetal4Encoder *state, obj_handle_t buffer, uint8_t index) {
  wmtcmd_compute_setbuffer command{};
  command.buffer = buffer, command.index = index;
  Compute(state, WMTComputeCommandSetBuffer, command);
}

// a command buffer released before its commit, with or without an encoder open, or failed while it was encoded
static void
Dropped() {
  Rig rig;
  for (int round = 0; round < 10; round++) {
    auto buffer = rig.Buffer();
    // a render encoder left open, alone or after a compute encoder and one that ended
    if (round > 5) {
      if (round % 2) {
        Run(rig.Encode(buffer, false));
        End(rig.Encode(buffer, true));
      }
      auto render = rig.Encode(buffer, true);
      SetPipeline(render, 0x100);
      Run(render);
    } else if (round % 2) {
      auto compute = rig.Encode(buffer, false);
      SetPipeline(compute, 0x100);
      SetBuffer(compute, 0x1000, 1);
      Run(compute);
    }
    if (round == 4 || round == 5 || round > 7) {
      buffer->fail(nullptr);
      Commit(buffer);
      EXPECT(buffer->feedback.status == WMTCommandBufferStatusError);
    }
    CommandBuffer *metal = buffer->buffer;
    metal->references++;
    Release(buffer);
    EXPECT(metal->ended == 1);
    Release(metal);
    DrainPool();
  }
  // one that is committed ends once, and all of them had one allocator in turn
  auto buffer = rig.Buffer();
  Commit(buffer);
  handler({});
  handler = {};
  CommandBuffer *metal = buffer->buffer;
  metal->references++;
  Release(buffer);
  EXPECT(metal->ended == 1 && rig.device.allocators == 1);
  Release(metal);
  DrainPool();

  // one that Metal didn't give never began, and has nothing to end
  no_buffer = true;
  buffer = rig.Buffer();
  no_buffer = false;
  EXPECT(buffer->feedback.error);
  Release(buffer);
  DrainPool();
}

// a wait ends soon after the error, and otherwise only with the event
static void
Waits() {
  for (auto wait : {_MTL4CommandBuffer_waitForGPU, _MTL4CommandBuffer_waitUntilCompleted}) {
    Rig rig;
    auto buffer = rig.Buffer();
    obj_handle_t handle = id(buffer);
    Commit(buffer);
    signals_at = 2345;
    wait(&handle);
    EXPECT(now == 2345);
    // its feedback may still be to come
    if (handler)
      std::exchange(handler, {})({});
    Release(buffer);

    now = 0, signals_at = ~0ull, error_at = 48;
    given_error = new NSError;
    handle = id(buffer = rig.Buffer());
    Commit(buffer);
    wait(&handle);
    EXPECT(now >= 48 && now <= 70 && buffer->feedback.status == WMTCommandBufferStatusError);
    Release(buffer);
    Release(given_error);
  }
}

static void
NoPipeline() {
  Rig rig;
  for (bool render : {true, false}) {
    auto buffer = rig.Buffer();
    auto state = rig.Encode(buffer, render);
    const int runs = render ? 1 : 2;
    // none that could be built, then one, then none again, and one after it
    SetPipeline(state, 0);
    Run(state);
    EXPECT(Metal(state).runs == 0);
    SetPipeline(state, 0x100);
    Run(state), Run(state);
    EXPECT(Metal(state).runs == 2 * runs);
    SetPipeline(state, 0);
    Run(state);
    EXPECT(Metal(state).runs == 2 * runs);
    SetPipeline(state, 0x200);
    Run(state);
    EXPECT(Metal(state).runs == 3 * runs);
    if (render)
      End(state);
    Release(buffer);
  }
}

// Metal 3's decoder has no state of its own between calls, so the encoder keeps it
static void
NoPipelineMetal3() {
  Encoder encoder, other;
  auto call = [](Encoder &encoder, WMTRenderCommandType type, auto command) {
    command.type = type;
    unixcall_generic_obj_cmd_noret call{};
    call.encoder = id(&encoder), call.cmd_head.set(&command);
    _MTLRenderCommandEncoder_encodeCommands(&call);
  };
  auto pipeline = [&](Encoder &encoder, obj_handle_t pipeline) {
    wmtcmd_render_setpso command{};
    command.pso = pipeline;
    call(encoder, WMTRenderCommandSetPSO, command);
  };
  auto draw = [&](Encoder &encoder) { call(encoder, WMTRenderCommandDraw, wmtcmd_render_draw{}); };
  // the presenter's calls with a pipeline that could not be built, and draws that go on after it
  pipeline(encoder, 0);
  draw(encoder), draw(encoder);
  EXPECT(encoder.runs == 0);
  // another encoder's draws are not left out
  pipeline(other, 1);
  draw(other);
  EXPECT(other.runs == 1);
  pipeline(encoder, 1);
  draw(encoder), draw(encoder);
  EXPECT(encoder.runs == 2);
  pipeline(encoder, 0);
  draw(encoder);
  EXPECT(encoder.runs == 2);
  // in one call as well, and what that leaves for the next
  wmtcmd_render_setpso set{}, none{};
  wmtcmd_render_draw drawn{};
  set.pso = 2, set.next.set(&drawn);
  drawn.type = WMTRenderCommandDraw, drawn.next.set(&none);
  none.type = WMTRenderCommandSetPSO;
  call(encoder, WMTRenderCommandSetPSO, set);
  EXPECT(encoder.runs == 3);
  draw(encoder);
  EXPECT(encoder.runs == 3);
  associated.clear();
}

static void
StaleSlots() {
  Rig rig;
  auto buffer = rig.Buffer();
  auto first = rig.Encode(buffer, false);
  SetPipeline(first, 0x100);
  SetBuffer(first, 0x1000, 0);
  SetBuffer(first, 0x2000, 1);
  SetBuffer(first, 0x3000, 30);
  wmtcmd_compute_setvisiblefunctiontable functions{};
  functions.table = 0x4000, functions.index = 3;
  Compute(first, WMTComputeCommandSetVisibleFunctionTable, functions);
  wmtcmd_compute_settexture texture{};
  texture.texture = 0x5000, texture.index = 2;
  Compute(first, WMTComputeCommandSetTexture, texture);
  auto &table = *Metal(first).table;
  EXPECT(table.buffers.size() == 4 && table.textures.size() == 1);

  // the same encoder goes on with what it has
  EXPECT(rig.Encode(buffer, false) == first && table.buffers.size() == 4);
  buffer->closeCompute();

  // the next has the same table, and takes a slot it is told nothing of for empty, as well as one set to nothing
  auto second = rig.Encode(buffer, false);
  EXPECT(second != first);
  SetPipeline(second, 0x100);
  SetBuffer(second, 0x6000, 0);
  SetBuffer(second, 0, 1);
  SetBuffer(second, 0, 3);
  EXPECT(Metal(second).table == &table);
  EXPECT(table.buffers == (std::map<uint64_t, uint64_t>{{0, 0x6000}}) && table.textures.empty());
  Release(buffer);

  // and so does the next command buffer, which gets the table with the parts of this one
  buffer = rig.Buffer();
  EXPECT(id(buffer->tables[Metal4ComputeBinding]).bits == id(&table).bits && table.buffers.empty());
  Release(buffer);
}

// a buffer in a function table's slot replaces it within one encoder, also the buffer the slot had before and none, and
// a slot past the mask's 64 is emptied with the others
static void
FunctionTableSlots() {
  Rig rig;
  auto buffer = rig.Buffer();
  auto state = rig.Encode(buffer, false);
  auto functions = [&](uint8_t index) {
    wmtcmd_compute_setvisiblefunctiontable command{};
    command.table = 0x4000, command.index = index;
    Compute(state, WMTComputeCommandSetVisibleFunctionTable, command);
  };
  SetBuffer(state, 0x1000, 3);
  auto &slots = Metal(state).table->buffers;
  functions(3);
  EXPECT(slots.at(3) == 0x4000);
  SetBuffer(state, 0x1000, 3);
  EXPECT(slots.at(3) == 0x1000);
  functions(3);
  SetBuffer(state, 0, 3);
  EXPECT(!slots.count(3));
  functions(63), functions(64), functions(70);
  EXPECT(slots.size() == 3 && buffer->buffers_mask[Metal4ComputeBinding] == (1ull << 63 | 1ull << 3));
  buffer->closeCompute();
  EXPECT(slots.empty());
  Release(buffer);
}

static void
Present(MullionMetal4Buffer *buffer, Drawable *drawable) {
  unixcall_generic_obj_obj_double_noret call{};
  call.handle = id(buffer);
  call.arg0 = id(drawable);
  _MTL4CommandBuffer_present(&call);
}

static void
FinishAndRelease(MullionMetal4Buffer *buffer) {
  Commit(buffer);
  EXPECT(handler);
  std::exchange(handler, {})({});
  Release(buffer);
  DrainPool();
}

// real metal4_resident_flags, commit batching, carried transfer, transient eviction, and uncommitted/error cleanup
static void
ResidencyLifecycle() {
  Rig rig;
  ResidencySet global_set;
  Resource buf_a, buf_b, tex_plain, tex_drawable, scratch;
  tex_plain.is_texture = true;
  tex_drawable.is_texture = true;
  tex_drawable.has_iosurface = true;

  // normal committed + finished buffer: batched addAllocations:count:, typed iosurface checks, transient eviction
  auto b1 = rig.Buffer(id(&global_set));
  auto *rset = static_cast<ResidencySet *>(b1->residency);
  EXPECT(metal4_resident_flags(b1, id(&buf_a), 0));
  EXPECT(metal4_resident_flags(b1, id(&buf_a), 0));
  EXPECT(metal4_resident_flags(b1, id(&buf_b), 0));
  EXPECT(metal4_resident_flags(b1, id(&tex_plain), Metal4ResidentTexture));
  EXPECT(metal4_resident_flags(b1, id(&tex_drawable), Metal4ResidentTexture));
  EXPECT(metal4_resident_flags(b1, id(&scratch), Metal4ResidentTransient));
  // non-textures never query respondsToSelector: or iosurface; nothing added to Metal residency before commit
  EXPECT(buf_a.responds_checks == 0 && buf_a.iosurface_checks == 0);
  EXPECT(tex_plain.responds_checks == 0 && tex_plain.iosurface_checks == 1);
  EXPECT(tex_drawable.responds_checks == 0 && tex_drawable.iosurface_checks == 1);
  EXPECT(rset->add_batches == 0 && rset->active.empty());
  EXPECT(buf_a.references == 2 && buf_b.references == 2 && tex_plain.references == 2 &&
         tex_drawable.references == 2 && scratch.references == 2);

  FinishAndRelease(b1);
  // one batched add at commit; dealloc removed both transients from residency and released them
  EXPECT(rset->add_batches == 1 && rset->remove_batches == 1);
  EXPECT(tex_drawable.references == 1 && scratch.references == 1);
  EXPECT(!rset->active.count(id(&tex_drawable).bits) && !rset->active.count(id(&scratch).bits));
  EXPECT(rset->active.count(id(&buf_a).bits) && rset->active.count(id(&buf_b).bits) &&
         rset->active.count(id(&tex_plain).bits));
  EXPECT(buf_a.references == 2 && buf_b.references == 2 && tex_plain.references == 2);

  // next buffer reuses buf_a from carried with zero extra retain/release and removes unused buf_b & tex_plain
  int buf_a_retains = buf_a.retains, buf_a_releases = buf_a.releases;
  auto b2 = rig.Buffer(id(&global_set));
  EXPECT(static_cast<ResidencySet *>(b2->residency) == rset);
  EXPECT(metal4_resident_flags(b2, id(&buf_a), 0));
  EXPECT(buf_a.retains == buf_a_retains && buf_a.releases == buf_a_releases);
  FinishAndRelease(b2);
  EXPECT(rset->add_batches == 1 && rset->remove_batches == 2);
  EXPECT(buf_a.references == 2 && buf_b.references == 1 && tex_plain.references == 1);
  EXPECT(rset->active.size() == 1 && rset->active.count(id(&buf_a).bits));

  // uncommitted (dropped) buffer empties residency and releases both carried and pending-add resources
  auto b3 = rig.Buffer(id(&global_set));
  EXPECT(metal4_resident_flags(b3, id(&buf_b), 0));
  EXPECT(metal4_resident_flags(b3, id(&scratch), Metal4ResidentTransient));
  EXPECT(buf_a.references == 2 && buf_b.references == 2 && scratch.references == 2);
  Release(b3);
  DrainPool();
  EXPECT(rset->remove_alls == 1 && rset->active.empty());
  EXPECT(buf_a.references == 1 && buf_b.references == 1 && scratch.references == 1);

  // errored buffer before commit releases all resources without leaking
  auto b4 = rig.Buffer(id(&global_set));
  EXPECT(metal4_resident_flags(b4, id(&buf_a), 0));
  EXPECT(metal4_resident_flags(b4, id(&tex_drawable), Metal4ResidentMaybeTexture));
  EXPECT(tex_drawable.responds_checks == 1);
  b4->fail(nullptr);
  Commit(b4);
  Release(b4);
  DrainPool();
  EXPECT(buf_a.references == 1 && tex_drawable.references == 1 && rset->active.empty());

  // committed but never-finished buffer does not recycle and releases all resources cleanly
  auto b5 = rig.Buffer(id(&global_set));
  EXPECT(metal4_resident_flags(b5, id(&buf_a), 0));
  Commit(b5);
  handler = {};
  Release(b5);
  DrainPool();
  EXPECT(buf_a.references == 1);

  // queue-resident (D3D11) path deduplicates repeated binds in objects ptr_set
  auto b6 = rig.Buffer();
  EXPECT(b6->queue_resident);
  for (int i = 0; i < 10; i++)
    EXPECT(metal4_application_flags(b6, id(&buf_a), 0));
  EXPECT(buf_a.references == 2 && b6->allocations.count == 0);
  Release(b6);
  DrainPool();
  EXPECT(buf_a.references == 1);
}

// a burst of command buffers cannot pin released resources in idle parts forever, with or without drawables
static void
IdlePartsExpire() {
  // D3D12 path: drawable present advances active -> reserve -> expired within 2 frames
  {
    Rig rig;
    ResidencySet global_set;
    Drawable drawable;
    Resource res[8];
    MullionMetal4Buffer *burst[8];
    for (int i = 0; i < 8; i++) {
      burst[i] = rig.Buffer(id(&global_set));
      EXPECT(metal4_resident_flags(burst[i], id(&res[i]), 0));
    }
    for (int i = 0; i < 8; i++)
      FinishAndRelease(burst[i]);
    for (int frame = 0; frame < 3; frame++) {
      auto b = rig.Buffer(id(&global_set));
      Present(b, &drawable);
      FinishAndRelease(b);
    }
    int still_held = 0;
    for (int i = 0; i < 8; i++)
      still_held += res[i].references > 1;
    EXPECT(still_held == 0 && drawable.references == 1);
  }

  // D3D11 / headless path: no drawable is ever set, yet cold burst parts expire after steady single-buffer traffic
  {
    Rig rig;
    ResidencySet global_set;
    Resource res[8];
    MullionMetal4Buffer *burst[8];
    for (int i = 0; i < 8; i++) {
      burst[i] = rig.Buffer(id(&global_set));
      EXPECT(metal4_resident_flags(burst[i], id(&res[i]), 0));
    }
    for (int i = 0; i < 8; i++)
      FinishAndRelease(burst[i]);
    for (unsigned i = 0; i < kMetal4PartsAdvanceCount * 2 + 2; i++) {
      auto b = rig.Buffer(id(&global_set));
      FinishAndRelease(b);
    }
    int still_held = 0;
    for (int i = 0; i < 8; i++)
      still_held += res[i].references > 1;
    EXPECT(still_held == 0);
  }
}

int
main() {
  Dropped();
  Waits();
  NoPipeline();
  NoPipelineMetal3();
  StaleSlots();
  FunctionTableSlots();
  ResidencyLifecycle();
  IdlePartsExpire();
  std::puts("passed");
}
