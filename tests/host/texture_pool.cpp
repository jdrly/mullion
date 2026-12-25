// contract: a released texture stays in the device's residency set and serves the next one of its Metal description and
// flags, without a call that makes a texture or changes the set, once the last upload to it has run; the next texture's
// views are its own; what makes room, grows old or outlives the device leaves the set and is freed at a commit
// (D3D11TexturePool, mullion_texture.hpp). the bridge is a fake here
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
static std::atomic<uint64_t> uploaded, limit;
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
// what mullion_texture.cpp calls for buffers, heaps, shared textures and format views, which no texture here is of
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
  std::abort();
}
void
mullion::Buffer::decRef() {
  std::abort();
}
bool
mullion::memory::OverLimitPanics() {
  std::abort();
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

// frames that make and release what the ones before did make no texture and leave the set alone
static void
SteadyState() {
  Fixture f;
  for (uint64_t frame = 1; frame <= 10; frame++) {
    std::vector<Rc<Texture>> textures;
    for (uint32_t width : {1, 4, 64, 64, 200})
      textures.push_back(f.Create(f.Info(width), frame));
    f.residency->Commit();
    for (auto &texture : textures)
      EXPECT(Member(Metal(texture)));
    uploaded = frame;
    textures.clear();
    EXPECT(pooled == 4 * (1 + 16 + 2 * 4096 + 40000));
    EXPECT(made == 5 && changed == 5 && commits == 1);
  }
}

// another description or other flags never share a texture; the same take the one released last
static void
Descriptions() {
  Fixture f;
  std::vector<WMTTextureInfo> infos(10, f.Info());
  infos[1].pixel_format = WMTPixelFormatBGRA8Unorm_sRGB;
  infos[2].width = 32;
  infos[3].height = 32;
  infos[4].depth = 2;
  infos[5].array_length = 2;
  infos[6].type = WMTTextureType2DArray;
  infos[7].mipmap_level_count = 2;
  infos[8].sample_count = 4;
  infos[9].usage = WMTTextureUsage(WMTTextureUsageShaderRead | WMTTextureUsageRenderTarget);
  std::set<obj_handle_t> apart;
  for (auto &info : infos)
    apart.insert(Metal(f.Create(info)));
  apart.insert(Metal(f.Create(infos[0], 0, {Flag::GpuPrivate})));
  apart.insert(Metal(f.Create(infos[0], 0, {Flag::GpuPrivate, Flag::ShaderReadonly, Flag::GpuReadonly})));
  EXPECT(apart.size() == 12 && made == 12);
  for (auto &info : infos)
    EXPECT(apart.count(Metal(f.Create(info))));
  EXPECT(made == 12);
  auto a = f.Create(infos[0]), b = f.Create(infos[0]);
  auto last = Metal(b);
  a = nullptr, b = nullptr;
  EXPECT(Metal(f.Create(infos[0])) == last);
}

// a texture released while its upload runs is not written by the next one's until that has run
static void
Uploads() {
  Fixture f;
  uploaded = 4;
  auto older = f.Create(f.Info(), 4), newer = f.Create(f.Info(), 6);
  auto done = Metal(older), running = Metal(newer);
  older = nullptr, newer = nullptr;
  auto first = f.Create(f.Info(), 7);
  EXPECT(Metal(first) == done && asked == 1);
  auto second = f.Create(f.Info(), 7);
  EXPECT(Metal(second) != running && made == 3);
  uploaded = 6;
  EXPECT(Metal(f.Create(f.Info(), 8)) == running && made == 3);
}

// a reused texture's views are of its own descriptions, not the released one's of the same number
static void
Views() {
  Fixture f;
  auto info = f.Info();
  info.mipmap_level_count = 3;
  auto view = [](Texture &texture, unsigned level) -> TextureView & {
    return texture.view(texture.createView(
        {.format = WMTPixelFormatBGRA8Unorm, .type = WMTTextureType2D, .firstMiplevel = level, .miplevelCount = 1}
    ));
  };
  auto texture = f.Create(info);
  auto metal = Metal(texture);
  for (unsigned level : {0, 1, 2})
    EXPECT(view(*texture, level).key.mip_start == level);
  // an encoder's reference outlives the texture's
  Rc<TextureAllocation> encoded = texture->current();
  texture = nullptr;
  EXPECT(!pooled && encoded->texture().handle == metal);
  encoded = nullptr;
  EXPECT(pooled);
  texture = f.Create(info);
  EXPECT(Metal(texture) == metal && texture->current()->descriptor == texture.ptr());
  for (unsigned level : {2, 0, 1}) {
    auto &made_view = view(*texture, level);
    EXPECT(made_view.key.mip_start == level && made_view.allocation == texture->current());
  }
}

// the longest parked makes room, and leaves the set at a commit; one larger than the pool is never kept
static void
Cap() {
  Fixture f(3 * 4096 * 4);
  std::vector<Rc<Texture>> textures;
  std::vector<obj_handle_t> metal;
  auto other = f.Info();
  other.usage = WMTTextureUsage(WMTTextureUsageShaderRead | WMTTextureUsageRenderTarget);
  for (int i = 0; i < 5; i++) {
    textures.push_back(f.Create(i % 2 ? other : f.Info()));
    metal.push_back(Metal(textures[i]));
  }
  f.residency->Commit();
  for (auto &texture : textures)
    texture = nullptr;
  EXPECT(pooled == 3 * 4096 * 4 && Member(metal[0]) && Exists(metal[0]) && Exists(metal[1]));
  f.residency->Commit();
  for (int i = 0; i < 5; i++)
    EXPECT(Exists(metal[i]) == (i >= 2) && Member(metal[i]) == (i >= 2));
  auto large = f.Create(f.Info(200));
  auto handle = Metal(large);
  large = nullptr;
  EXPECT(!Exists(handle) && pooled == 3 * 4096 * 4);
  // 4 GiB, which the bridge says is nothing
  auto info = f.Info(16384);
  info.array_length = 4;
  large = f.Create(info);
  handle = Metal(large);
  large = nullptr;
  EXPECT(!Exists(handle));
}

// what was parked more than 2 seconds ago goes; what was not stays
static void
Age() {
  Fixture f;
  auto old = f.Create(f.Info()), young = f.Create(f.Info(32));
  auto old_metal = Metal(old), young_metal = Metal(young);
  f.residency->Commit();
  f.pool->age();
  old = nullptr;
  ticks += D3D11TexturePool::kAge;
  young = nullptr;
  f.pool->age();
  f.residency->Commit();
  EXPECT(Exists(old_metal) && commits == 1);
  ticks += 1;
  f.pool->age();
  EXPECT(Member(old_metal));
  f.residency->Commit();
  EXPECT(!Exists(old_metal) && Member(young_metal) && commits == 2);
  EXPECT(f.pool->age(0) == 32 * 32 * 4 && !f.pool->age(0));
  f.residency->Commit();
  EXPECT(!Exists(young_metal) && !pooled);
}

// macOS short of memory: nothing is held back
static void
Pressure() {
  Fixture f;
  auto texture = f.Create(f.Info());
  f.residency->Commit();
  pressed = true;
  auto metal = Metal(texture);
  texture = nullptr;
  f.residency->Commit();
  EXPECT(!Exists(metal) && !pooled);
}

// one Metal could not make is not kept for the next
static void
Refused() {
  Fixture f;
  refused = true;
  EXPECT(!Metal(f.Create(f.Info())));
  refused = false;
  EXPECT(Metal(f.Create(f.Info())));
}

// an allocation may outlive the device's pool, and be the last to hold the set
static void
Teardown() {
  {
    Fixture f;
    auto alive = f.Create(f.Info()), parked = f.Create(f.Info(32));
    f.residency->Commit();
    parked = nullptr;
    f.pool->close();
    EXPECT(!pooled && f.pool.use_count() == 2);
    f.pool.reset();
    f.residency.reset();
    gone = true;
    EXPECT(Exists(Metal(alive)));
    alive = nullptr;
  }
}

// threads that make textures, one that releases what the GPU is done with, and the presents' and the queue's calls
static void
Threads() {
  Fixture f(6 * 4096 * 4);
  std::mutex mutex;
  std::vector<Rc<TextureAllocation>> retired;
  std::set<obj_handle_t> used;
  std::atomic<bool> done = false;
  std::atomic<uint64_t> upload = 0;
  auto retire = [&] {
    std::vector<Rc<TextureAllocation>> batch;
    std::lock_guard lock(mutex);
    batch.swap(retired);
    for (auto &allocation : batch)
      EXPECT(used.erase(allocation->texture().handle));
  };
  std::thread finish([&] {
    while (!done) {
      retire();
      uploaded = upload.load();
    }
  });
  std::thread present([&] {
    while (!done) {
      ticks += 100;
      f.pool->age();
      f.residency->Commit();
    }
  });
  std::vector<std::thread> threads;
  for (int t = 0; t < 2; t++)
    threads.emplace_back([&] {
      for (int i = 0; i < 1500; i++) {
        auto texture = f.Create(f.Info(i % 3 ? 64 : 32), ++upload);
        texture->view(texture->createView({.format = WMTPixelFormatBGRA8Unorm_sRGB, .type = WMTTextureType2D}));
        f.residency->Commit();
        EXPECT(Member(Metal(texture)));
        std::lock_guard lock(mutex);
        // no other texture has the memory meanwhile
        EXPECT(used.insert(Metal(texture)).second);
        retired.push_back(texture->current());
      }
    });
  for (auto &thread : threads)
    thread.join();
  done = true;
  finish.join();
  present.join();
  retire();
}

int
main() {
  SteadyState();
  Descriptions();
  Uploads();
  Views();
  Cap();
  Age();
  Pressure();
  Refused();
  Teardown();
  Threads();
  std::puts("passed");
}
