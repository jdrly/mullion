// contract: what Metal refuses a block is alone in having none: the next allocation of the ring has one once Metal
// makes them again. until the GPU is done with the command buffer, host memory the refused block had takes the writes
// of the caller, who does not look (mullion_ring_bump_allocator.hpp). the bridge is a fake here
#include "../../src/mullion/mullion_ring_bump_allocator.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>

using namespace mullion;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

static constexpr obj_handle_t kDevice = 1, kSet = 2;
static obj_handle_t next = 100;
static std::set<obj_handle_t> members;
static bool refused;

void
NSObject_retain(obj_handle_t) {}
void
NSObject_release(obj_handle_t) {}
obj_handle_t
MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo *info) {
  // as the bridge answers: no address, and the caller's memory stays the caller's
  info->gpu_address = refused ? 0 : 0x1000 * ++next;
  return refused ? 0 : next;
}
obj_handle_t
MTLDevice_newResidencySet(obj_handle_t, uint64_t, obj_handle_t *) {
  return kSet;
}
void
MTLResidencySet_addAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  for (uint64_t i = 0; i < count; i++)
    EXPECT(allocations[i] && members.insert(allocations[i]).second);
}
void
MTLResidencySet_removeAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  for (uint64_t i = 0; i < count; i++)
    EXPECT(members.erase(allocations[i]));
}
void
MTLResidencySet_commit(obj_handle_t) {}
void
MTLResidencySet_requestResidency(obj_handle_t) {}
obj_handle_t
NSAutoreleasePool_alloc_init() {
  return 0;
}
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
  return 0;
}
void
Logger::err(const std::string &) {}
void
Logger::warn(const std::string &) {}

int
main() {
  WMT::Device device;
  device.handle = kDevice;
  auto residency = DeviceResidency::Create(device);
  EXPECT(residency);
  constexpr size_t kSize = 65536;
  for (bool own_memory : {false, true}) {
    RingBumpState<StagingBufferBlockAllocator, kSize> ring({device, WMTResourceStorageModeShared, own_memory, residency});
    refused = true;
    auto [larger, larger_offset] = ring.allocate(1, 0, 100000, 16);
    auto [lost, lost_offset] = ring.allocate(1, 0, 16, 16);
    auto [none, none_offset] = ring.allocate(1, 0, 0, 16);
    refused = false;
    EXPECT(!larger.buffer && !lost.buffer && !none.buffer && bool(lost.mapped_address) == own_memory);
    // one of no bytes finds no room in a refused block of none either
    auto [empty, empty_offset] = ring.allocate(1, 0, 0, 16);
    auto [block, offset] = ring.allocate(1, 0, 16, 16);
    auto [beside, beside_offset] = ring.allocate(1, 0, 16, 16);
    EXPECT(empty.buffer && block.buffer == empty.buffer && !offset);
    EXPECT(beside.buffer == block.buffer && beside_offset == 16);
    residency->Commit();
    EXPECT(members.count(block.buffer.handle) && members.size() == 1);
    // the GPU isn't done with 1, so ASan finds these where the memory has gone
    ring.free_blocks(0);
    if (own_memory) {
      std::memcpy(static_cast<char *>(lost.mapped_address) + lost_offset, "lost", 4);
      std::memcpy(static_cast<char *>(larger.mapped_address) + larger_offset + 99996, "lost", 4);
    }
    auto kept = block.buffer.handle;
    ring.free_blocks(1);
    // the block is used again, not those that were refused
    EXPECT(ring.allocate(3, 2, kSize, 16).first.buffer.handle == kept);
  }
  residency->Commit();
  EXPECT(members.empty());
  {
    RingBumpState<GpuPrivateBufferBlockAllocator, kSize> ring({device, WMTResourceStorageModePrivate, residency});
    refused = true;
    EXPECT(!ring.allocate(1, 0, 16, 16).first.buffer);
    refused = false;
    auto [block, offset] = ring.allocate(1, 0, 16, 16);
    EXPECT(block.buffer && block.gpu_address && !offset);
    residency->Commit();
    EXPECT(members.count(block.buffer.handle));
  }
  std::puts("passed");
}
