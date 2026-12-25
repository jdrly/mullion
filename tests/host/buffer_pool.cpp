// contract: a freed allocation's buffer stays in the device's residency set and serves the next allocation of its
// options and capacity, without a call that makes a buffer or changes the set; the allocation has the length, names
// and views it would have in a buffer of its own; memory of others is never kept; and what leaves the pool is in the
// set until a commit takes it out (mullion_buffer_pool.hpp, mullion_residency.hpp). what the CPU writes to a buffer it
// reaches, an allocation's, a counter's (mullion_counter.hpp) or a staging block's (mullion_ring_bump_allocator.hpp),
// is copied there without a call to the bridge. the bridge is a fake here
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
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

#include "../../src/mullion/mullion_buffer.cpp"
#include "../../src/mullion/mullion_counter.cpp"
#include "mullion_ring_bump_allocator.hpp"

using namespace mullion;
using Flag = BufferAllocationFlag;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

struct Object {
  int references = 1;
  uint64_t length = 0, address = 0;
  void *memory = nullptr;
  bool owned = false;
  obj_handle_t parent = 0; // a view's buffer, which it retains
};
static constexpr obj_handle_t kDevice = 1, kSet = 2, kHeap = 3;
static std::mutex fake;
static std::map<obj_handle_t, Object> objects;
static std::set<obj_handle_t> pending, members;
static obj_handle_t next = 100;
static unsigned made, changed, commits, updates;
static uint64_t view_width, view_bytes;
static bool refused;

static obj_handle_t
Make(Object object = {}) {
  objects[++next] = object;
  return next;
}
static size_t
Count() {
  std::lock_guard lock(fake);
  return objects.size();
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
  if (objects[object].owned)
    std::free(objects[object].memory);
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
MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo *info) {
  std::lock_guard lock(fake);
  if (refused) {
    // as the bridge answers: no address, and the caller's memory stays the caller's
    info->gpu_address = 0;
    return 0;
  }
  made++;
  Object buffer{.length = info->length, .memory = info->memory.ptr};
  if (!buffer.memory && !(info->options & WMTResourceStorageModePrivate))
    buffer.memory = std::malloc(info->length), buffer.owned = true;
  info->memory.set(buffer.memory);
  info->gpu_address = buffer.address = (next + 1) << 32;
  return Make(buffer);
}
obj_handle_t
MTLHeap_newBuffer(obj_handle_t, WMTBufferInfo *info, uint64_t) {
  std::lock_guard lock(fake);
  info->memory.set(nullptr);
  return Make({.length = info->length});
}
obj_handle_t
MTLDevice_newPlacementSparseBuffer(obj_handle_t, uint64_t length, WMTResourceOptions, WMTSparsePageSize, uint64_t *) {
  std::lock_guard lock(fake);
  return Make({.length = length});
}
uint64_t
MTLDevice_sparseTileSizeInBytes(obj_handle_t, WMTSparsePageSize) {
  return 65536;
}
obj_handle_t
MTLBuffer_newTexture(obj_handle_t buffer, WMTTextureInfo *info, uint64_t offset, uint64_t bytes) {
  std::lock_guard lock(fake);
  EXPECT(offset + bytes <= objects[buffer].length);
  view_width = info->width, view_bytes = bytes;
  objects[buffer].references++;
  return Make({.parent = buffer});
}
bool
MTLDevice_supportsFamily(obj_handle_t, WMTGPUFamily) {
  return true;
}
void
MTLBuffer_updateContents(obj_handle_t buffer, uint64_t offset, WMTConstMemoryPointer data, uint64_t length) {
  std::lock_guard lock(fake);
  EXPECT(offset + length <= objects[buffer].length);
  std::memcpy(static_cast<char *>(objects[buffer].memory) + offset, data.ptr, length);
  updates++;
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
void
WMTDiagTimeCalls() {}
uint32_t
WMTDiagWrite(const char *, const char *, uint64_t) {
  return true;
}
void
mullion::Logger::err(const std::string &) {}
void
mullion::Logger::warn(const std::string &) {}
std::string
mullion::env::getEnvVar(const char *) {
  return {};
}
const trace::Mask &
mullion::trace::Get() {
  static const Mask none;
  return none;
}
std::string
mullion::trace::Directory() {
  return {};
}
uint32_t
mullion::MTLGetTexelSize(WMTPixelFormat) {
  return 4;
}
void *
mullion::wsi::aligned_malloc(size_t size, size_t) {
  return std::malloc(size);
}
void
mullion::wsi::aligned_free(void *memory) {
  {
    std::lock_guard lock(fake);
    // Metal gave up the buffer over it first
    for (auto &[handle, object] : objects)
      EXPECT(object.memory != memory);
  }
  std::free(memory);
}

static WMT::Device
Device() {
  WMT::Device device;
  device.handle = kDevice;
  return device;
}
static std::shared_ptr<DeviceResidency>
Residency() {
  auto residency = DeviceResidency::Create(Device());
  EXPECT(residency && Count() == 1);
  return residency;
}
// after the residency's last reference
static void
ExpectNothingLeft() {
  EXPECT(objects.empty() && members.empty() && pending.empty());
}
static Rc<BufferAllocation>
Allocate(const std::shared_ptr<DeviceResidency> &residency, uint64_t length, Flags<Flag> flags, uint32_t names = 0) {
  return Buffer(length, Device(), residency).allocate(flags, names);
}

static_assert(BufferPool::Capacity(1) == 256 && BufferPool::Capacity(256) == 256 && BufferPool::Capacity(257) == 512);
static_assert(BufferPool::Capacity(642656) == 1 << 20 && BufferPool::Capacity(526176) == 1 << 20);
static_assert(BufferPool::Capacity(4 << 20) == 4 << 20 && !BufferPool::Capacity((4 << 20) + 1));

// frames that make and release what the ones before did
static void
SteadyState() {
  auto residency = Residency();
  static const std::pair<uint64_t, Flags<Flag>> frame[] = {
      {642656, {Flag::CpuWriteCombined, Flag::SuballocateFromOnePage}},
      {526176, {Flag::CpuWriteCombined, Flag::SuballocateFromOnePage}},
      {256, {}},
      {64, {Flag::CpuWriteCombined, Flag::SuballocateFromOnePage}},
      {8192, Flag::GpuPrivate},
      {4096, Flag::CpuPlaced},
  };
  for (int i = 0; i < 10; i++) {
    std::vector<Rc<BufferAllocation>> allocations;
    for (auto &[length, flags] : frame)
      allocations.push_back(Allocate(residency, length, flags));
    residency->Commit();
    for (auto &allocation : allocations)
      EXPECT(members.count(allocation->buffer().handle));
    EXPECT(made == std::size(frame) && changed == std::size(frame) && commits == 1);
  }
  residency->Commit();
  EXPECT(commits == 1 && members.size() == std::size(frame));
  residency.reset();
  EXPECT(commits == 2);
  ExpectNothingLeft();
}

// a buffer of another capacity, options or kind of memory is never taken
static void
Buckets() {
  auto residency = Residency();
  auto handle = [&](uint64_t length, Flags<Flag> flags) { return Allocate(residency, length, flags)->buffer().handle; };
  std::set<obj_handle_t> apart{
      handle(1024, {}),
      handle(1025, {}),
      handle(1024, Flag::CpuWriteCombined),
      handle(1024, Flag::GpuPrivate),
      handle(1024, Flag::CpuPlaced),
      handle(1024, {Flag::CpuPlaced, Flag::CpuWriteCombined}),
  };
  EXPECT(apart.size() == 6);
  auto shared = handle(1024, {});
  EXPECT(apart.count(shared) && shared == handle(513, {}) && shared != handle(512, {}));
  // the one parked last, whose memory the caches may still have
  auto a = Allocate(residency, 1024, {}), b = Allocate(residency, 1024, {});
  auto last = b->buffer().handle;
  a = nullptr, b = nullptr;
  EXPECT(handle(1024, {}) == last);
}

// lengths, names, addresses and views, in a buffer made for the allocation and in one taken from the pool
static void
Exact() {
  auto residency = Residency();
  obj_handle_t handle = 0;
  for (int i = 0; i < 2; i++) {
    Buffer buffer(5000, Device(), residency);
    auto key = buffer.createView({.format = WMTPixelFormatR32Uint});
    auto allocation = buffer.allocate({Flag::CpuWriteCombined, Flag::SuballocateFromOnePage}, 3);
    EXPECT(allocation->info().length == 3 * 5008 && objects[allocation->buffer().handle].length == 16384);
    EXPECT(allocation->suballocationOffset(1) == 5008);
    EXPECT(allocation->hasSuballocatoin(2) && !allocation->hasSuballocatoin(3));
    EXPECT(allocation->fenceTrackers.size() == 3 && allocation->currentSuballocation() == 0);
    allocation->useSuballocation(2);
    auto &object = objects[allocation->buffer().handle];
    EXPECT(allocation->gpuAddress() == object.address && allocation->mappedMemory(0) == object.memory);
    // the view is the allocation's own, not one left by the last
    view_width = 0;
    EXPECT(buffer.view(key, allocation.ptr()));
    EXPECT(view_width == 3 * 5008 / 4 && view_bytes == 3 * 5008);
    EXPECT(!i || handle == allocation->buffer().handle);
    handle = allocation->buffer().handle;
  }
  auto small = Allocate(residency, 20, {});
  EXPECT(small->info().length == 256);
  auto longer = Allocate(residency, 9000, {});
  EXPECT(longer->info().length == 9000 && objects[longer->buffer().handle].length == 16384);
}

// an application's memory, a heap's, a sparse buffer, another API's, one too long, and those the caller registers
static void
NeverKept() {
  auto residency = Residency();
  auto idle = Count();
  WMT::Heap heap;
  heap.handle = kHeap;
  objects[kHeap];
  auto released = [&](Rc<BufferAllocation> &&allocation) {
    auto handle = allocation->buffer().handle;
    residency->Commit();
    allocation = nullptr;
    residency->Commit();
    std::lock_guard lock(fake);
    return !objects.count(handle);
  };
  auto pages = std::shared_ptr<void>(std::malloc(4096), wsi::aligned_free);
  std::weak_ptr<void> kept = pages;
  EXPECT(released(Buffer(4096, Device(), residency).allocate({}, 0, std::move(pages))) && kept.expired());
  EXPECT(released(Buffer(4096, Device(), residency).allocate(Flag::GpuPrivate, heap, 0)));
  EXPECT(released(Buffer(4096, Device(), residency).allocate({}, WMTSparsePageSize64)));
  WMTBufferInfo info{.length = 4096, .options = WMTResourceHazardTrackingModeUntracked};
  auto foreign = Device().newBuffer(info);
  EXPECT(released(Buffer(4096, Device(), residency).wrap(std::move(foreign), info, {}, {})));
  auto longer = Allocate(residency, BufferPool::kMaxCapacity + 1, {});
  EXPECT(objects[longer->buffer().handle].length == BufferPool::kMaxCapacity + 1);
  EXPECT(released(std::move(longer)));
  auto registered = Allocate(nullptr, 5000, {});
  EXPECT(objects[registered->buffer().handle].length == 5000);
  EXPECT(released(std::move(registered)));
  NSObject_release(kHeap);
  EXPECT(Count() == idle);
}

// at the cap the longest parked leaves the set, and lives until the commit that takes it out
static void
Cap() {
  auto residency = Residency();
  constexpr size_t fit = BufferPool::kMaxBytes / BufferPool::kMaxCapacity;
  std::vector<Rc<BufferAllocation>> allocations;
  std::vector<obj_handle_t> handles;
  allocations.push_back(Allocate(residency, 256, {}));
  for (size_t i = 0; i < fit; i++)
    allocations.push_back(Allocate(residency, BufferPool::kMaxCapacity, i % 2 ? Flag::GpuPrivate : Flag::CpuPlaced));
  for (auto &allocation : allocations)
    handles.push_back(allocation->buffer().handle);
  residency->Commit();
  auto before = commits;
  for (size_t i = 0; i < fit; i++)
    allocations[i] = nullptr;
  // the 256 bytes and all but one of the largest fit
  residency->Commit();
  EXPECT(commits == before);
  allocations[fit] = nullptr;
  EXPECT(members.count(handles[0]) && objects.count(handles[0]));
  residency->Commit();
  EXPECT(commits == before + 1 && !objects.count(handles[0]) && members.size() == fit);
  allocations.push_back(Allocate(residency, BufferPool::kMaxCapacity, Flag::CpuWriteCombined));
  allocations.back() = nullptr;
  residency->Commit();
  EXPECT(!objects.count(handles[1]) && objects.count(handles[2]) && members.size() == fit);

  // one no commit has added yet goes at once, its host memory after it
  allocations.clear();
  auto early = Allocate(residency, 256, Flag::CpuPlaced);
  handles[0] = early->buffer().handle;
  early = nullptr;
  for (size_t i = 0; i < fit; i++)
    allocations.push_back(Allocate(residency, BufferPool::kMaxCapacity, Flag::CpuWriteCombined));
  allocations.clear();
  EXPECT(!objects.count(handles[0]));

  // small ones are bounded by their count
  allocations.clear();
  constexpr size_t most = BufferPool::kMaxBytes / BufferPool::kMinCharge;
  for (size_t i = 0; i < most + 10; i++)
    allocations.push_back(Allocate(residency, 256, {}));
  allocations.clear();
  residency->Commit();
  EXPECT(members.size() == most);
}

// an allocation may be the last to hold the set, and one may go before any commit
static void
Teardown() {
  auto residency = Residency();
  auto buffer = std::make_unique<Buffer>(1000, Device(), residency);
  auto last = buffer->allocate(Flag::CpuPlaced);
  EXPECT(buffer->view(buffer->createView({.format = WMTPixelFormatR32Uint}), last.ptr()));
  buffer = nullptr;
  Allocate(residency, 1000, Flag::CpuPlaced);
  Allocate(residency, 5000, Flag::GpuPrivate);
  residency.reset();
  EXPECT(Count() == 5);
  last = nullptr;
  ExpectNothingLeft();
}

// bytes at `offset` of a buffer's memory, as the GPU would read them
static bool
Holds(WMT::Buffer buffer, uint64_t offset, std::string_view bytes) {
  std::lock_guard lock(fake);
  auto &object = objects[buffer.handle];
  EXPECT(offset + bytes.size() <= object.length);
  return !std::memcmp(static_cast<char *>(object.memory) + offset, bytes.data(), bytes.size());
}

// writes to an allocation, at a name's place in it, and to staging slices
static void
Updates() {
  auto residency = Residency();
  updates = 0;
  auto plain = Allocate(residency, 1024, {});
  plain->updateContents(100, "plain", 5);
  EXPECT(Holds(plain->buffer(), 100, "plain"));
  auto named = Allocate(residency, 5000, {Flag::CpuWriteCombined, Flag::SuballocateFromOnePage}, 3);
  named->updateContents(7, "named", 5, 2);
  EXPECT(Holds(named->buffer(), 2 * 5008 + 7, "named"));
  auto placed = Allocate(residency, 1024, Flag::CpuPlaced);
  placed->updateContents(0, "placed", 6);
  EXPECT(Holds(placed->buffer(), 0, "placed"));
  EXPECT(!updates);

  for (bool own_memory : {false, true}) {
    updates = 0;
    RingBumpState<StagingBufferBlockAllocator, 4096> ring(
        {Device(), WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked, own_memory, residency}
    );
    auto allocate = [&](uint64_t seq, uint64_t coherent, size_t size) {
      auto [block, offset] = ring.allocate(seq, coherent, size, 16);
      return block.slice(offset);
    };
    // two in a block, one longer than a block, and one in the first block again once the GPU is done with it
    auto a = allocate(1, 0, 5), b = allocate(1, 0, 4000), longer = allocate(1, 0, 9000);
    EXPECT(a.buffer == b.buffer && b.offset == 16 && longer.buffer != a.buffer && !longer.offset);
    a.updateContents(0, "first", 5);
    b.updateContents(0, "second", 6);
    b.updateContents(3995, "last", 4);
    longer.updateContents(8996, "end", 3);
    EXPECT(Holds(a.buffer, 0, "first") && Holds(b.buffer, 16, "second") && Holds(b.buffer, 16 + 3995, "last"));
    EXPECT(Holds(longer.buffer, 8996, "end"));
    auto again = allocate(3, 2, 4096);
    EXPECT(again.buffer == a.buffer && !again.offset);
    again.updateContents(1, "again", 5);
    EXPECT(Holds(again.buffer, 1, "again") && !updates);
    // a mapping an i386 process cannot reach
    b.mapped = nullptr;
    b.updateContents(9, "bridge", 6);
    EXPECT(updates == 1 && Holds(b.buffer, 16 + 9, "bridge"));
  }
}

// a counter starts at its value in shared memory, in a set of them that is full or in the next, and one that takes a
// freed one's place does too
static void
Counters() {
  auto residency = Residency();
  auto before = made;
  updates = 0;
  {
    CounterPool pool(Device(), residency);
    std::vector<Rc<Counter>> counters;
    std::set<std::pair<obj_handle_t, uint32_t>> places;
    auto starts = [&](const Rc<Counter> &counter, uint32_t value) {
      pool.updateCounter(counter, value);
      auto allocation = pool.getCurrentAllocation(counter);
      auto buffer = allocation->buffer();
      EXPECT(!(buffer->info().options & (WMTResourceStorageModeManaged | WMTResourceStorageModePrivate)));
      EXPECT(Holds(buffer->buffer(), allocation->offset(), {reinterpret_cast<char *>(&value), sizeof(value)}));
      return std::pair(buffer->buffer().handle, allocation->offset());
    };
    for (uint32_t i = 0; i < kCounterSetSize + 1; i++)
      places.insert(starts(counters.emplace_back(new Counter), 1000 + i));
    EXPECT(places.size() == counters.size() && made == before + 2);
    counters.clear();
    for (uint32_t i = 0; i < 2 * kCounterSetSize; i++)
      places.insert(starts(counters.emplace_back(new Counter), 2000 + i));
    EXPECT(places.size() == counters.size() && made == before + 2 && !updates);
  }
  residency.reset();
  ExpectNothingLeft();
}

// a staging ring keeps the block it allocates from while allocations come, releases one that no allocation used for
// kStagingBlockLifetime completions, and never writes over or releases what the GPU has yet to read
static void
Ring() {
  auto residency = Residency();
  using Staging = RingBumpState<StagingBufferBlockAllocator, 65536>;
  auto options = WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked;
  auto alive = [&](WMT::Buffer buffer) {
    residency->Commit();
    std::lock_guard lock(fake);
    return objects.count(buffer.handle) != 0;
  };
  auto allocate = [](Staging &ring, uint64_t seq, uint64_t coherent, size_t size) {
    auto [block, offset] = ring.allocate(seq, coherent, size, 16);
    return block.slice(offset);
  };
  updates = 0;

  {
    // small uploads for many times a block's lifetime, the GPU done with each before the next
    Staging ring({Device(), options, false, residency});
    constexpr uint64_t last = 12 * kStagingBlockLifetime;
    auto before = made;
    StagingSlice slice{};
    for (uint64_t seq = 1; seq <= last; seq++) {
      slice = allocate(ring, seq, seq - 1, 16);
      EXPECT(slice.offset == (seq - 1) * 16 && slice.mapped);
      slice.updateContents(0, &seq, sizeof(seq));
      ring.free_blocks(seq);
    }
    EXPECT(made == before + 1);
    for (uint64_t seq = 1; seq <= last; seq++)
      EXPECT(Holds(slice.buffer, (seq - 1) * 16, {reinterpret_cast<char *>(&seq), sizeof(seq)}));
    // the GPU stays before the last use, however often it is asked
    for (uint64_t i = 0; i < 2 * kStagingBlockLifetime; i++)
      ring.free_blocks(last - 1);
    EXPECT(alive(slice.buffer));
    for (uint64_t i = 1; i <= kStagingBlockLifetime; i++)
      ring.free_blocks(last + i);
    EXPECT(alive(slice.buffer));
    ring.free_blocks(last + kStagingBlockLifetime + 1);
    EXPECT(!alive(slice.buffer));
  }

  {
    // uploads that go round the ring, each read when the GPU gets to it
    Staging ring({Device(), options, false, residency});
    constexpr uint64_t lag = 5;
    constexpr size_t size = 40000; // one to a block, so a block taken early is written over at once
    std::map<uint64_t, StagingSlice> in_flight;
    std::set<obj_handle_t> buffers;
    auto before = made;
    for (uint64_t seq = lag; seq < 5 * kStagingBlockLifetime; seq++) {
      auto coherent = seq - lag;
      auto slice = in_flight[seq] = allocate(ring, seq, coherent, size);
      buffers.insert(slice.buffer.handle);
      slice.updateContents(0, std::string(size, char(seq)).data(), size);
      if (auto read = in_flight.find(coherent + 1); read != in_flight.end()) {
        EXPECT(Holds(read->second.buffer, read->second.offset, std::string(size, char(coherent + 1))));
        in_flight.erase(read);
      }
      ring.free_blocks(coherent);
    }
    EXPECT(made == before + buffers.size() && buffers.size() == lag + 1);
  }

  {
    // a block a burst left behind goes while the one after it is in use
    Staging ring({Device(), options, false, residency});
    auto idle = allocate(ring, 1, 0, 65536), active = allocate(ring, 1, 0, 16);
    EXPECT(idle.buffer != active.buffer);
    for (uint64_t seq = 2; seq < 3 * kStagingBlockLifetime; seq++) {
      EXPECT(allocate(ring, seq, 0, 16).buffer == active.buffer);
      ring.free_blocks(seq - 1);
    }
    EXPECT(!alive(idle.buffer) && alive(active.buffer));
  }
  EXPECT(!updates);
}

// what Metal refuses a block is alone in having none: the next allocation has one once Metal makes them again. until
// the GPU is done, host memory the block had takes the writes of the caller, who does not look. without any they go
// nowhere
static void
Refused() {
  auto residency = Residency();
  auto options = WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked;
  for (bool own_memory : {false, true}) {
    RingBumpState<StagingBufferBlockAllocator, 65536> ring({Device(), options, own_memory, residency});
    auto allocate = [&](uint64_t seq, uint64_t coherent, size_t size) {
      auto [block, offset] = ring.allocate(seq, coherent, size, 16);
      return block.slice(offset);
    };
    refused = true;
    auto larger = allocate(1, 0, 100000), lost = allocate(1, 0, 16), none = allocate(1, 0, 0);
    refused = false;
    EXPECT(!lost.buffer && !larger.buffer && !none.buffer && bool(lost.mapped) == own_memory);
    // one of no bytes finds no room in a refused block of none either
    auto empty = allocate(1, 0, 0), slice = allocate(1, 0, 16), beside = allocate(1, 0, 16);
    EXPECT(empty.buffer && slice.buffer == empty.buffer && !slice.offset);
    EXPECT(beside.buffer == slice.buffer && beside.offset == 16);
    slice.updateContents(0, "kept", 4);
    ring.free_blocks(0);
    updates = 0;
    lost.updateContents(0, "lost", 4), larger.updateContents(99996, "lost", 4);
    EXPECT(!updates && Holds(slice.buffer, 0, "kept"));
    ring.free_blocks(1);
    // the block is used again, not those that were refused
    EXPECT(allocate(3, 2, 65536).buffer == slice.buffer);
  }
  RingBumpState<GpuPrivateBufferBlockAllocator, 65536> ring(
      {Device(), WMTResourceStorageModePrivate | WMTResourceHazardTrackingModeUntracked, residency}
  );
  refused = true;
  EXPECT(!ring.allocate(1, 0, 16, 16).first.buffer);
  refused = false;
  auto [block, offset] = ring.allocate(1, 0, 16, 16);
  EXPECT(block.buffer && block.gpu_address && !offset);
  residency->Commit();
  EXPECT(members.count(block.buffer.handle));
}

// threads that allocate, one that releases what the GPU is done with, and the queue's and the heartbeat's commits
static void
Threads() {
  auto residency = Residency();
  std::mutex mutex;
  std::vector<std::pair<Rc<BufferAllocation>, char>> retired;
  std::atomic<bool> done = false;
  auto retire = [&] {
    std::vector<std::pair<Rc<BufferAllocation>, char>> batch;
    {
      std::lock_guard lock(mutex);
      batch.swap(retired);
    }
    // no other allocation had the buffer meanwhile
    for (auto &[allocation, mark] : batch)
      EXPECT(static_cast<char *>(allocation->mappedMemory(0))[allocation->info().length - 1] == mark);
  };
  std::thread finish([&] {
    while (!done)
      retire();
  });
  std::thread heartbeat([&] {
    while (!done)
      residency->CommitIdle(true);
  });
  std::vector<std::thread> threads;
  for (int t = 0; t < 3; t++)
    threads.emplace_back([&, t] {
      static constexpr uint64_t lengths[] = {256, 5000, 70000, 3 << 20};
      for (int i = 0; i < 1500; i++) {
        auto allocation = Allocate(residency, lengths[i % 4], i % 3 ? Flag::CpuPlaced : Flag::CpuWriteCombined);
        char mark = char(t * 40 + i % 40);
        static_cast<char *>(allocation->mappedMemory(0))[allocation->info().length - 1] = mark;
        residency->Commit();
        {
          std::lock_guard lock(fake);
          EXPECT(members.count(allocation->buffer().handle));
        }
        std::lock_guard lock(mutex);
        retired.emplace_back(std::move(allocation), mark);
      }
    });
  for (auto &thread : threads)
    thread.join();
  done = true;
  finish.join();
  heartbeat.join();
  retire();
  residency.reset();
  ExpectNothingLeft();
}

int
main() {
  SteadyState();
  Buckets();
  ExpectNothingLeft();
  Exact();
  ExpectNothingLeft();
  NeverKept();
  ExpectNothingLeft();
  Cap();
  ExpectNothingLeft();
  Teardown();
  Updates();
  ExpectNothingLeft();
  Counters();
  Ring();
  ExpectNothingLeft();
  Refused();
  ExpectNothingLeft();
  Threads();
  std::puts("passed");
}
