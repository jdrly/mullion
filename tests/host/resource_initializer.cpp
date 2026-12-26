// contract: every write ResourceInitializer is asked for goes to Metal once, in the command buffer whose number the
// call returns, also where it runs out of room and commits what it has first (mullion_resource_initializer.hpp): a
// texture reused from D3D11TexturePool shows its last contents where one is lost. on Metal 4
// what an upload uses is alive and resident until the GPU is done with it, and its event comes also where it fails or
// its initializer goes. the library's functions run here, the bridge is a fake, and the linker drops what they do not call
#include <windows.h>
// mullion_diag.hpp's, which only a Windows compiler knows
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
DWORD GetCurrentThreadId();
uint64_t GetTickCount64();
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>
#include "mullion_format.hpp"
#include "mullion_heartbeat.hpp"
#include "mullion_resource_initializer.hpp"
#include "util_math.hpp"
// the command heap holds what was there before, never zeros: a command flushed before it is written shows
#define malloc(size) memset(malloc(size), 0xcc, size)
#include "../../src/mullion/mullion_resource_initializer.cpp"
#undef malloc
#include "../../src/mullion/mullion_texture.cpp"

using namespace mullion;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

static obj_handle_t next = 100;
static uint64_t committed = 0;
// the writes of each texture's levels, by the command buffer they are in
static std::map<std::pair<obj_handle_t, unsigned>, std::vector<uint64_t>> writes;
static std::map<obj_handle_t, uint64_t> lengths;
static bool refused = false;
// Metal makes no buffer once, after this many
static int refused_after = -1;
static unsigned fills = 0;

// Metal 4: a queue that runs command buffers and signals in their order, each once Step gets to it. a command buffer
// that runs finds all it uses in the residency set, and whoever releases one has waited for it
struct Commands {
  obj_handle_t queue = 0, event = 0, allocator = 0;
  uint64_t value = 0, number = 0;
  std::vector<std::pair<obj_handle_t, unsigned>> writes;
  std::set<obj_handle_t> uses;
  bool committed = false, fails = false, done = false;
};
struct QueueStep {
  obj_handle_t commands = 0, event = 0;
  uint64_t value = 0;
};
static constexpr obj_handle_t kDevice = 1, kMetal3 = 2, kMetal3Event = 3;
static std::recursive_mutex fake;
static std::condition_variable_any changed;
static bool metal4 = false, makes_queue = true;
// the queue runs a step only as Step is called, not as it is given one
static bool held = false;
// the next command buffer fails, and after it the queue signals nothing for it
static bool fail_next = false, lost_signals = false;
static std::map<obj_handle_t, int> references;
static std::map<obj_handle_t, Commands> buffers;
static std::map<obj_handle_t, uint64_t> events;
static std::deque<QueueStep> steps;
static std::set<obj_handle_t> set_changes, set_members;
static std::vector<obj_handle_t> free_allocators;
static unsigned allocators = 0, sets_on_queue = 0;

static obj_handle_t
Track() {
  std::lock_guard lock(fake);
  references[++next] = 1;
  return next;
}
static bool
Lives(obj_handle_t object) {
  std::lock_guard lock(fake);
  return references.count(object);
}
static bool
Resident(obj_handle_t object) {
  std::lock_guard lock(fake);
  return set_members.count(object);
}

static bool
Step() {
  std::lock_guard lock(fake);
  if (steps.empty())
    return false;
  auto step = steps.front();
  steps.pop_front();
  if (step.commands) {
    auto &commands = buffers.at(step.commands);
    for (auto object : commands.uses)
      EXPECT(Lives(object) && set_members.count(object));
    if (!commands.fails)
      for (auto &write : commands.writes)
        writes[write].push_back(commands.number);
    lost_signals = commands.fails;
    commands.done = true;
  } else if (!lost_signals) {
    EXPECT(Lives(step.event) && events[step.event] < step.value);
    events[step.event] = step.value;
  }
  changed.notify_all();
  return true;
}
static void
Give(QueueStep step) {
  steps.push_back(step);
  if (!held)
    while (Step())
      ;
}

void
NSObject_retain(obj_handle_t object) {
  std::lock_guard lock(fake);
  if (auto found = references.find(object); found != references.end())
    found->second++;
}
void
NSObject_release(obj_handle_t object) {
  std::lock_guard lock(fake);
  auto found = references.find(object);
  if (found == references.end() || --found->second)
    return;
  references.erase(found);
  EXPECT(!set_members.count(object));
  if (auto commands = buffers.find(object); commands != buffers.end()) {
    EXPECT(commands->second.done);
    free_allocators.push_back(commands->second.allocator);
    auto uses = std::move(commands->second.uses);
    buffers.erase(commands);
    for (auto used : uses)
      NSObject_release(used);
  }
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
obj_handle_t
NSAutoreleasePool_alloc_init() {
  return 0;
}
bool
MTLDevice_supportsFamily(obj_handle_t, enum WMTGPUFamily asked) {
  return metal4 && asked == WMTGPUFamilyMetal4;
}
obj_handle_t
MTLDevice_newCommandQueue(obj_handle_t, uint64_t) {
  EXPECT(!metal4 || !makes_queue);
  return kMetal3;
}
obj_handle_t
MTLDevice_newMTL4CommandQueue(obj_handle_t) {
  return makes_queue ? Track() : 0;
}
obj_handle_t
MTLDevice_newSharedEvent(obj_handle_t) {
  return metal4 && makes_queue ? Track() : kMetal3Event;
}
obj_handle_t
MTLDevice_newFence(obj_handle_t) {
  return Track();
}
uint64_t
MTLDevice_queryTimestampFrequency(obj_handle_t) {
  return 1;
}
uint64_t
MTLSharedEvent_signaledValue(obj_handle_t event) {
  std::lock_guard lock(fake);
  return event == kMetal3Event ? committed : events[event];
}
void
MTLSharedEvent_signalValue(obj_handle_t event, uint64_t value) {
  std::lock_guard lock(fake);
  events[event] = value;
  changed.notify_all();
}
bool
MTLSharedEvent_waitUntilSignaledValue(obj_handle_t event, uint64_t value, uint64_t timeout) {
  std::unique_lock lock(fake);
  auto reached = [&] { return MTLSharedEvent_signaledValue(event) >= value; };
  if (event == kMetal3Event) {
    EXPECT(reached());
    return true;
  }
  return changed.wait_for(lock, std::chrono::milliseconds(timeout), reached);
}
obj_handle_t
MTLCommandQueue_commandBuffer(obj_handle_t queue) {
  EXPECT(queue == kMetal3);
  return 4;
}
void
MTLCommandBuffer_encodeSignalEvent(obj_handle_t, obj_handle_t, uint64_t value) {
  EXPECT(value == committed + 1);
}
void
MTLCommandBuffer_commit(obj_handle_t) {
  committed++;
}
obj_handle_t
MTLCommandBuffer_blitCommandEncoder(obj_handle_t) {
  return 5;
}
obj_handle_t
MTLCommandBuffer_renderCommandEncoder(obj_handle_t, WMTRenderPassInfo *info) {
  writes[{info->colors[0].texture, info->colors[0].level}].push_back(committed + 1);
  return 6;
}
void
MTLCommandEncoder_endEncoding(obj_handle_t) {}

template <typename Use, typename Write>
static void
Read(const wmtcmd_base *head, Use &&use, Write &&write) {
  auto copies = [&](auto *copy) {
    EXPECT(copy->src_offset + uint64_t(copy->bytes_per_row) * copy->size.height <= lengths[copy->src]);
    use(copy->src);
    use(copy->dst);
    write(copy->dst, copy->level);
  };
  for (auto cmd = head; cmd; cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr))
    switch (WMTBlitCommandType(cmd->type)) {
    case WMTBlitCommandNop:
      break;
    case WMTBlitCommandCopyFromBufferToTexture:
      copies(reinterpret_cast<const wmtcmd_blit_copy_from_buffer_to_texture *>(cmd));
      break;
    case WMTBlitCommandCopyFromBufferToTextureWithBlitOption:
      copies(reinterpret_cast<const wmtcmd_blit_copy_from_buffer_to_texture_withblitoption *>(cmd));
      break;
    case WMTBlitCommandFillBuffer: {
      auto fill = reinterpret_cast<const wmtcmd_blit_fillbuffer *>(cmd);
      EXPECT(fill->buffer && fill->offset + fill->length <= lengths[fill->buffer]);
      use(fill->buffer);
      fills++;
      break;
    }
    default:
      EXPECT(!"a command nothing wrote");
    }
}
void
MTLBlitCommandEncoder_encodeCommands(obj_handle_t, const wmtcmd_base *head) {
  Read(head, [](obj_handle_t) {}, [](obj_handle_t texture, unsigned level) {
    writes[{texture, level}].push_back(committed + 1);
  });
}

// as the bridge does, a command buffer keeps what it names, and its release gives its allocator to the next one
static void
Use(Commands &commands, obj_handle_t object) {
  EXPECT(Lives(object));
  if (commands.uses.insert(object).second)
    NSObject_retain(object);
}
obj_handle_t
MTL4CommandBuffer_new(
    obj_handle_t queue, obj_handle_t, obj_handle_t event, uint64_t value, obj_handle_t residency,
    struct WMTMetal4BindingCounts
) {
  std::lock_guard lock(fake);
  EXPECT(!residency && Lives(queue));
  if (free_allocators.empty())
    free_allocators.push_back(++allocators);
  auto made = Track();
  buffers[made] = {.queue = queue, .event = event, .allocator = free_allocators.back(), .value = value};
  free_allocators.pop_back();
  return made;
}
// an encoder is its command buffer here
obj_handle_t
MTL4CommandBuffer_encoder(
    obj_handle_t buffer, enum WMTMetal4Stream kind, const struct WMTRenderPassInfo *info,
    struct WMTSampleBufferAttachmentInfo *
) {
  std::lock_guard lock(fake);
  auto &commands = buffers.at(buffer);
  EXPECT(!commands.committed);
  if (kind == WMTMetal4Render) {
    Use(commands, info->colors[0].texture);
    commands.writes.push_back({info->colors[0].texture, info->colors[0].level});
  }
  return buffer;
}
void
MTL4CommandEncoder_encodeCommands(obj_handle_t encoder, enum WMTMetal4Stream kind, const struct wmtcmd_base *head) {
  std::lock_guard lock(fake);
  EXPECT(kind == WMTMetal4Blit);
  auto &commands = buffers.at(encoder);
  Read(head, [&](obj_handle_t object) { Use(commands, object); }, [&](obj_handle_t texture, unsigned level) {
    commands.writes.push_back({texture, level});
  });
}
void
MTL4CommandEncoder_endEncoding(obj_handle_t, bool) {}
void
MTL4CommandBuffer_commit(obj_handle_t handle) {
  std::lock_guard lock(fake);
  auto &commands = buffers.at(handle);
  EXPECT(!commands.committed);
  commands.committed = true;
  commands.fails = std::exchange(fail_next, false);
  commands.number = ++committed;
  Give({.commands = handle});
  Give({.event = commands.event, .value = commands.value});
}
void
MTL4CommandBuffer_waitUntilCompleted(obj_handle_t handle) {
  std::unique_lock lock(fake);
  changed.wait(lock, [&] { return buffers.at(handle).done; });
}
struct WMTMetal4Feedback
MTL4CommandBuffer_feedback(obj_handle_t handle) {
  std::lock_guard lock(fake);
  auto &commands = buffers.at(handle);
  return {.status = uint32_t(
              !commands.done   ? WMTCommandBufferStatusCommitted
              : commands.fails ? WMTCommandBufferStatusError
                               : WMTCommandBufferStatusCompleted
          )};
}
void
MTL4CommandQueue_event(obj_handle_t, obj_handle_t event, uint64_t value, bool wait) {
  std::lock_guard lock(fake);
  EXPECT(!wait);
  Give({.event = event, .value = value});
}
// no upload is a Metal 3 command buffer among Metal 4 ones
void
MTLCommandBuffer_waitUntilCompleted(obj_handle_t) {
  std::abort();
}
enum WMTCommandBufferStatus
MTLCommandBuffer_status(obj_handle_t) {
  std::abort();
}
void
MTLCommandBuffer_pushDebugGroup(obj_handle_t, obj_handle_t) {
  std::abort();
}
void
MTLCommandBuffer_popDebugGroup(obj_handle_t) {
  std::abort();
}
void
mullion::heartbeat::Submitted() {}

obj_handle_t
MTLDevice_newResidencySet(obj_handle_t, uint64_t, obj_handle_t *) {
  return Track();
}
void
MTLCommandQueue_addResidencySet(obj_handle_t, obj_handle_t) {
  sets_on_queue++;
}
void
MTLResidencySet_addAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  std::lock_guard lock(fake);
  set_changes.insert(allocations, allocations + count);
}
void
MTLResidencySet_removeAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  std::lock_guard lock(fake);
  for (uint64_t i = 0; i < count; i++)
    set_changes.erase(allocations[i]);
}
void
MTLResidencySet_commit(obj_handle_t) {
  std::lock_guard lock(fake);
  set_members = set_changes;
}
void
MTLResidencySet_requestResidency(obj_handle_t) {}
obj_handle_t
MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo *info) {
  std::lock_guard lock(fake);
  if (refused || (refused_after >= 0 && !refused_after--))
    return 0;
  auto made = Track();
  lengths[made] = info->length;
  return made;
}
void
MTLBuffer_updateContents(obj_handle_t buffer, uint64_t offset, WMTConstMemoryPointer, uint64_t length) {
  std::lock_guard lock(fake);
  EXPECT(offset + length <= lengths[buffer]);
}
obj_handle_t
MTLDevice_newTexture(obj_handle_t, WMTTextureInfo *) {
  return Track();
}
bool
mullion::memory::Lossy(WMT::Device, const WMTTextureInfo &) {
  return false;
}

// what the functions the linker keeps name, which no texture here comes to
obj_handle_t
MTLDevice_newSharedTexture(obj_handle_t, WMTTextureInfo *) {
  std::abort();
}
obj_handle_t
MTLBuffer_newTexture(obj_handle_t, WMTTextureInfo *, uint64_t, uint64_t) {
  std::abort();
}
void
mullion::Buffer::decRef() {
  std::abort();
}
bool
mullion::memory::Short(WMT::Device) {
  std::abort();
}
uint64_t
GetTickCount64() {
  std::abort();
}
void
mullion::Logger::warn(const std::string &) {}
void
mullion::Logger::err(const std::string &) {}
void
WMTDiagTimeCalls() {}
std::string
mullion::env::getEnvVar(const char *) {
  return {};
}
const trace::Mask &
mullion::trace::Get() {
  static const Mask none;
  return none;
}

// the device's, which its queue and its textures share
static std::shared_ptr<DeviceResidency> residency;

static Rc<Texture>
Make(uint32_t width, unsigned levels = 1, bool target = false, WMTPixelFormat format = WMTPixelFormatRGBA8Unorm) {
  WMT::Device device;
  device.handle = kDevice;
  WMTTextureInfo info{};
  info.pixel_format = format;
  info.width = info.height = width;
  info.depth = info.array_length = info.sample_count = 1;
  info.mipmap_level_count = levels;
  info.type = WMTTextureType2D;
  info.usage = WMTTextureUsageShaderRead;
  if (target)
    info.usage = WMTTextureUsage(info.usage | WMTTextureUsageRenderTarget);
  Rc<Texture> texture = new Texture(info, device, residency);
  texture->rename(texture->allocate(TextureAllocationFlag::GpuPrivate));
  return texture;
}

struct Asked {
  Rc<Texture> texture;
  unsigned level;
  uint64_t upload;
};
static void
ExpectWritten(ResourceInitializer &initializer, const std::vector<Asked> &asked, size_t planes = 1) {
  initializer.flushToWait();
  for (auto &[texture, level, upload] : asked) {
    auto &found = writes[{texture->current()->texture().handle, level}];
    EXPECT(found == std::vector<uint64_t>(planes, upload));
  }
}

// on either queue
static void
Writes() {
  WMT::Device device;
  device.handle = kDevice;
  {
    committed = 0;
    // the zeros copied grow with the textures, those of one command buffer and those of the next
    ResourceInitializer initializer(device, residency);
    std::vector<Asked> asked;
    for (uint32_t width : {16, 64, 64, 256, 32, 1024})
      for (unsigned level : {0, 1, 2}) {
        auto texture = Make(width, 3);
        asked.push_back({texture, level, initializer.initWithZero(texture.ptr(), texture->current(), 0, level)});
      }
    ExpectWritten(initializer, asked);
  }
  // more commands than one command buffer has room for
  std::vector<uint32_t> data(16 * 16 * 2);
  for (int kind = 0; kind < 4; kind++) {
    committed = 0;
    ResourceInitializer initializer(device, residency);
    std::vector<Asked> asked;
    for (int i = 0; i < 20000; i++) {
      auto format = kind == 3 ? WMTPixelFormatDepth32Float_Stencil8 : WMTPixelFormatRGBA8Unorm;
      auto texture = Make(16, 1, kind == 1, format);
      auto allocation = texture->current();
      auto upload = kind >= 2 ? initializer.initWithData(texture.ptr(), allocation, 0, 0, data.data(),
                                                       kind == 3 ? 128 : 64, 0, 0)
                              : initializer.initWithZero(texture.ptr(), allocation, 0, 0);
      asked.push_back({texture, 0, upload});
    }
    EXPECT(committed);
    ExpectWritten(initializer, asked, kind == 3 ? 2 : 1);
  }
  // Metal makes a buffer for an upload only once what came before it is committed. each is too large to share the
  // block of another
  for (auto [format, texel, planes] : {std::tuple(WMTPixelFormatRGBA8Unorm, 4, 1),
                                       std::tuple(WMTPixelFormatDepth32Float_Stencil8, 8, 2)}) {
    constexpr uint32_t kWidth = 3072;
    std::vector<uint8_t> large(size_t(kWidth) * kWidth * texel);
    for (int made = 0; made < planes; made++) {
      committed = 0;
      ResourceInitializer initializer(device, residency);
      std::vector<Asked> before, asked;
      auto small = Make(16, 1, true), texture = Make(kWidth, 1, false, format);
      before.push_back({small, 0, initializer.initWithZero(small.ptr(), small->current(), 0, 0)});
      refused_after = made;
      asked.push_back({texture, 0,
                       initializer.initWithData(texture.ptr(), texture->current(), 0, 0, large.data(),
                                                kWidth * texel, 0, 0)});
      EXPECT(refused_after == -1 && committed == 1);
      ExpectWritten(initializer, before);
      ExpectWritten(initializer, asked, planes);
    }
  }
  {
    // Metal makes no buffer: the calls return all the same, and write nothing
    committed = 0;
    ResourceInitializer initializer(device, residency);
    refused = true;
    fills = 0;
    auto texture = Make(16), data_texture = Make(16);
    initializer.initWithZero(texture.ptr(), texture->current(), 0, 0);
    initializer.initWithData(data_texture.ptr(), data_texture->current(), 0, 0, data.data(), 64, 0, 0);
    initializer.flushToWait();
    EXPECT(!fills);
    for (auto &empty : {texture, data_texture})
      EXPECT((writes[{empty->current()->texture().handle, 0}].empty()));
    // the zeros are made once it does, and a small upload finds room
    refused = false;
    texture = Make(16);
    ExpectWritten(initializer, {{texture, 0, initializer.initWithZero(texture.ptr(), texture->current(), 0, 0)}});
    EXPECT(fills == 1);
    data_texture = Make(16);
    ExpectWritten(initializer, {{data_texture, 0,
                                 initializer.initWithData(data_texture.ptr(), data_texture->current(), 0, 0,
                                                          data.data(), 64, 0, 0)}});
  }
}

static uint64_t
Zero(ResourceInitializer &initializer, const Rc<Texture> &texture) {
  return initializer.initWithZero(texture.ptr(), texture->current(), 0, 0);
}
static size_t
InFlight() {
  std::lock_guard lock(fake);
  return buffers.size();
}

// what an upload uses stays alive and resident until the GPU is done with it, and no longer
static void
Keeps() {
  static const std::vector<uint8_t> data(64 * 64 * 4);
  committed = 0;
  held = true;
  ResourceInitializer initializer({kDevice}, residency);
  std::vector<obj_handle_t> gone;
  auto add = [&](uint32_t width, bool target) {
    auto texture = Make(width, 1, target);
    gone.push_back(texture->current()->texture().handle);
    return texture;
  };
  Zero(initializer, add(16, false));
  Zero(initializer, add(16, true));
  {
    auto texture = add(64, false);
    initializer.initWithData(texture.ptr(), texture->current(), 0, 0, data.data(), 256, 0, 0);
  }
  // larger zeros take the place of the first, which the first upload still reads
  Zero(initializer, add(512, false));
  EXPECT(committed == 1);
  // nothing waits for the GPU, and each upload has its own number to wait for
  EXPECT(initializer.flushToWait() == 2 && initializer.flushToWait() == 2 && committed == 2 && InFlight() == 2);
  EXPECT(!WMT::SharedEvent{initializer.event().handle}.signaledValue());
  residency->Commit();
  for (auto texture : gone)
    EXPECT(Lives(texture) && Resident(texture));
  // the first upload's work and its two signals, whose textures go while the second runs
  for (int i = 0; i < 3; i++)
    EXPECT(Step());
  initializer.complete(1);
  EXPECT(InFlight() == 1);
  residency->Commit();
  for (size_t i = 0; i < 4; i++)
    EXPECT(Lives(gone[i]) == (i == 3));
  // the GPU finishes, and the next look retires the upload without anyone waiting for it
  while (Step())
    ;
  EXPECT(!initializer.flushToWait() && !InFlight());
  residency->Commit();
  EXPECT(!Lives(gone[3]));
  held = false;
}

// a command buffer's allocator serves the next one once the GPU is done with it, and not before
static void
ReusesAllocators() {
  committed = 0;
  free_allocators.clear();
  allocators = 0;
  ResourceInitializer initializer({kDevice}, residency);
  auto upload = [&] {
    Zero(initializer, Make(16));
    initializer.flushToWait();
  };
  for (int i = 0; i < 50; i++)
    upload();
  EXPECT(allocators == 1);
  held = true;
  for (int i = 0; i < 3; i++)
    upload();
  EXPECT(InFlight() == 3 && allocators == 3);
  while (Step())
    ;
  held = false;
  EXPECT(!initializer.flushToWait());
  for (int i = 0; i < 50; i++)
    upload();
  EXPECT(allocators == 3 && InFlight() <= 1);
}

// an upload that fails signals nothing, and whoever waits for it or for one after it still goes on
static void
Fails() {
  committed = 0;
  ResourceInitializer initializer({kDevice}, residency);
  WMT::SharedEvent event{initializer.event().handle};
  Zero(initializer, Make(16));
  fail_next = true;
  EXPECT(initializer.flushToWait() == 1 && !event.signaledValue());
  auto texture = Make(16);
  EXPECT(Zero(initializer, texture) == 2);
  held = true;
  EXPECT(initializer.flushToWait() == 2);
  initializer.complete(1);
  EXPECT(event.signaledValue() == 1 && InFlight() == 1);
  while (Step())
    ;
  initializer.wait(2);
  EXPECT(event.signaledValue() == 2 && !InFlight());
  EXPECT((writes[{texture->current()->texture().handle, 0}] == std::vector<uint64_t>{2}));
  held = false;
}

// the last upload's end is waited for, and one not committed is dropped
static void
TearsDown() {
  committed = 0;
  held = true;
  std::vector<obj_handle_t> gone;
  std::thread gpu;
  for (bool fails : {false, true}) {
    {
      ResourceInitializer initializer({kDevice}, residency);
      for (int i = 0; i < 3; i++) {
        auto texture = Make(16);
        gone.push_back(texture->current()->texture().handle);
        Zero(initializer, texture);
        fail_next = fails && i == 1;
        if (i < 2)
          initializer.flushToWait();
      }
      fail_next = false;
      EXPECT(InFlight() == 2);
      gpu = std::thread([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        while (Step())
          ;
      });
    }
    EXPECT(!InFlight());
    gpu.join();
  }
  residency->Commit();
  for (auto texture : gone)
    EXPECT(!Lives(texture));
  EXPECT(set_members.empty());
  held = false;
}

// threads that create and wait for resources, the thread that finishes chunks, and the GPU
static void
Threads() {
  committed = 0;
  held = true;
  std::atomic_bool stop = false;
  std::thread gpu([&] {
    while (!stop)
      if (!Step())
        std::this_thread::yield();
  });
  {
    ResourceInitializer initializer({kDevice}, residency);
    std::vector<std::thread> threads;
    std::atomic_uint64_t chunk = 0;
    std::atomic_int creating = 3;
    for (int id = 0; id < 3; id++)
      threads.emplace_back([&, id] {
        for (int i = 0; i < 100; i++) {
          auto texture = Make(16 << (i % 3), 1, id == 1);
          auto handle = texture->current()->texture().handle;
          auto upload = Zero(initializer, texture);
          auto flushed = initializer.flushToWait();
          EXPECT(!flushed || flushed >= upload);
          chunk = std::max(chunk.load(), flushed);
          if (i % 8)
            continue;
          initializer.wait(upload);
          std::lock_guard lock(fake);
          EXPECT(writes[std::pair(handle, 0u)] == std::vector<uint64_t>{upload});
        }
        creating--;
      });
    threads.emplace_back([&] {
      while (creating)
        initializer.complete(chunk);
    });
    for (auto &thread : threads)
      thread.join();
    initializer.complete(initializer.flushToWait());
    EXPECT(!InFlight());
  }
  stop = true;
  gpu.join();
  held = false;
}

int
main() {
  residency = DeviceResidency::Create({kDevice});
  Writes();
  // without a Metal 4 queue Metal 3 takes the uploads
  metal4 = true, makes_queue = false;
  Writes();
  EXPECT(!sets_on_queue && buffers.empty());
  makes_queue = true;
  Writes();
  EXPECT(sets_on_queue);
  Keeps();
  ReusesAllocators();
  Fails();
  TearsDown();
  Threads();
  residency = nullptr;
  std::puts("passed");
}
