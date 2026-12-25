// the Metal bridge as mullion_texture.cpp calls it, faked for the tests that include it: objects are counted, one is
// freed only once it has left the residency set at a commit, and nothing touches one that is gone
#pragma once
#include <windows.h>
#include "log/log.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <thread>

// what mullion_diag.hpp calls only while profiling
inline BOOL
QueryPerformanceFrequency(LARGE_INTEGER *frequency) {
  frequency->QuadPart = 1;
  return true;
}
inline BOOL
QueryPerformanceCounter(LARGE_INTEGER *ticks) {
  ticks->QuadPart = 0;
  return true;
}
inline DWORD
GetCurrentThreadId() {
  return 0;
}
static std::atomic<uint64_t> ticks{1000};
inline uint64_t
GetTickCount64() {
  return ticks;
}

#include "../../src/mullion/mullion_texture.cpp"

using namespace mullion;
using Flag = TextureAllocationFlag;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

struct Object {
  int references = 1;
  obj_handle_t parent = 0; // a view's texture, which it retains
};
static constexpr obj_handle_t kDevice = 1, kSet = 2, kUploads = 3;
static std::mutex fake;
static std::map<obj_handle_t, Object> objects;
static std::set<obj_handle_t> pending, members;
static obj_handle_t next = 100;
static unsigned made, changed, commits, asked;
static std::atomic<uint64_t> uploaded, limit, allocated;
static std::atomic<int64_t> pooled;
static std::atomic<bool> pressed, refused, gone; // gone: the device

static obj_handle_t
Make(Object object = {}) {
  objects[++next] = object;
  return next;
}
static bool
Exists(obj_handle_t object) {
  std::lock_guard lock(fake);
  return objects.count(object);
}
static bool
Member(obj_handle_t object) {
  std::lock_guard lock(fake);
  return members.count(object);
}

void
NSObject_retain(obj_handle_t object) {
  std::lock_guard lock(fake);
  EXPECT(objects.count(object));
  objects[object].references++;
}
static void
Release(obj_handle_t object) {
  EXPECT(objects.count(object));
  if (--objects[object].references)
    return;
  EXPECT(!members.count(object));
  auto parent = objects[object].parent;
  objects.erase(object);
  if (parent)
    Release(parent);
}
void
NSObject_release(obj_handle_t object) {
  std::lock_guard lock(fake);
  Release(object);
}
obj_handle_t
MTLDevice_newTexture(obj_handle_t, WMTTextureInfo *info) {
  if (refused)
    return 0;
  std::lock_guard lock(fake);
  made++;
  info->gpu_resource_id = next + 1;
  return Make();
}
obj_handle_t
MTLTexture_newTextureView(
    obj_handle_t texture, WMTPixelFormat, WMTTextureType, uint16_t, uint16_t, uint16_t, uint16_t,
    WMTTextureSwizzleChannels, uint64_t *id
) {
  std::lock_guard lock(fake);
  EXPECT(objects.count(texture));
  objects[texture].references++;
  *id = next + 1;
  return Make({.parent = texture});
}
// 4 bytes a texel of the first level
WMTSizeAndAlign
MTLDevice_heapTextureSizeAndAlign(obj_handle_t, WMTTextureInfo *info) {
  WMTSizeAndAlign size{};
  size.size = info->width * info->height * info->array_length * 4;
  return size;
}
uint64_t
MTLSharedEvent_signaledValue(obj_handle_t event) {
  EXPECT(event == kUploads);
  asked++;
  return uploaded;
}
obj_handle_t
MTLDevice_newResidencySet(obj_handle_t, uint64_t, obj_handle_t *) {
  std::lock_guard lock(fake);
  objects[kSet];
  return kSet;
}
void
MTLResidencySet_addAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  std::lock_guard lock(fake);
  for (uint64_t i = 0; i < count; i++) {
    EXPECT(objects.count(allocations[i]) && pending.insert(allocations[i]).second);
    changed++;
  }
}
void
MTLResidencySet_removeAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  std::lock_guard lock(fake);
  for (uint64_t i = 0; i < count; i++) {
    EXPECT(objects.count(allocations[i]) && pending.erase(allocations[i]));
    changed++;
  }
}
void
MTLResidencySet_commit(obj_handle_t) {
  std::lock_guard lock(fake);
  commits++;
  members = pending;
}
void
MTLResidencySet_requestResidency(obj_handle_t) {}
obj_handle_t
NSObject_description(obj_handle_t) {
  return 0;
}
uint64_t
NSString_lengthOfBytesUsingEncoding(obj_handle_t, WMTStringEncoding) {
  return 0;
}
uint32_t
NSString_getCString(obj_handle_t, char *, uint64_t, WMTStringEncoding) {
  return false;
}
// what mullion_texture.cpp calls for buffers, heaps, shared textures and format views, which the tests have none of
obj_handle_t
MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo *) {
  std::abort();
}
obj_handle_t
MTLBuffer_newTexture(obj_handle_t, WMTTextureInfo *, uint64_t, uint64_t) {
  std::abort();
}
obj_handle_t
MTLHeap_newTexture(obj_handle_t, WMTTextureInfo *, uint64_t) {
  std::abort();
}
obj_handle_t
MTLDevice_newSharedTexture(obj_handle_t, WMTTextureInfo *) {
  std::abort();
}
uint64_t
MTLDevice_currentAllocatedSize(obj_handle_t) {
  return allocated;
}
void
mullion::Buffer::decRef() {
  std::abort();
}
bool
mullion::memory::OverLimitPanics() {
  return false;
}
bool
mullion::workaround::Enabled(Id) {
  std::abort();
}
void
mullion::workaround::Acted(Id, const char *) {
  std::abort();
}
WMTPixelFormat
mullion::Forget_sRGB(WMTPixelFormat format) {
  return format;
}
void
mullion::Logger::err(const std::string &) {}
uint64_t
mullion::memory::Limit(WMT::Device) {
  return limit * 16;
}
bool
mullion::memory::Short(WMT::Device) {
  EXPECT(!gone);
  return pressed;
}
bool
mullion::memory::Lossy(WMT::Device, const WMTTextureInfo &) {
  return false;
}

// a device's residency set and texture pool, which leave nothing behind
struct Fixture {
  std::shared_ptr<DeviceResidency> residency;
  std::shared_ptr<D3D11TexturePool> pool;

  Fixture(uint64_t bytes = 1 << 20) {
    made = changed = commits = asked = 0;
    uploaded = 0, limit = bytes, pressed = refused = gone = false;
    residency = DeviceResidency::Create(Device());
    WMT::Event uploads;
    uploads.handle = kUploads;
    pool = std::make_shared<D3D11TexturePool>(Device(), uploads, [](int64_t delta) { pooled += delta; });
  }
  ~Fixture() {
    if (pool)
      pool->close();
    pool.reset();
    residency.reset();
    // nothing leaks, nothing is counted, and nothing left the set without a commit (Release)
    EXPECT(objects.empty() && members.empty() && pending.empty() && !pooled);
  }

  static WMT::Device
  Device() {
    WMT::Device device;
    device.handle = kDevice;
    return device;
  }
  static WMTTextureInfo
  Info(uint32_t width = 64) {
    WMTTextureInfo info{};
    info.pixel_format = WMTPixelFormatBGRA8Unorm;
    info.width = info.height = width;
    info.depth = info.array_length = info.mipmap_level_count = info.sample_count = 1;
    info.type = WMTTextureType2D;
    info.usage = WMTTextureUsageShaderRead;
    return info;
  }
  // as CreateDeviceTextureInternal makes one, its last upload being `upload`
  Rc<Texture>
  Create(
      const WMTTextureInfo &info, uint64_t upload = 0, Flags<Flag> flags = {Flag::GpuPrivate, Flag::ShaderReadonly}
  ) {
    Rc<Texture> texture = new Texture(info, Device(), residency);
    auto allocation = pool->reuse(*texture, flags);
    if (!allocation)
      allocation = pool->allocate(*texture, flags);
    texture->rename(std::move(allocation));
    texture->current()->recycle_upload = upload;
    return texture;
  }
};
static obj_handle_t
Metal(const Rc<Texture> &texture) {
  return texture->current()->texture().handle;
}
