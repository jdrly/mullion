// contract: an allocation is in the device's residency set at every command buffer that may use it, and neither its
// Metal object nor the host memory it wraps goes before the set's commit that takes it out, on any thread
// (mullion_residency.hpp). the bridge is a fake here: a set that changes at its commit, as Metal's does, and objects
// that count their references
#include "../../src/mullion/mullion_residency.hpp"
#include "log/log.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

using mullion::DeviceResidency;

static constexpr obj_handle_t kSet = 1;
static std::mutex fake;
static std::map<obj_handle_t, int> references;
static std::set<obj_handle_t> pending, members, hosted; // hosted: whose host memory exists
static unsigned commits, requests;
static obj_handle_t next = kSet;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

void
NSObject_retain(obj_handle_t object) {
  std::lock_guard lock(fake);
  EXPECT(references[object] > 0);
  references[object]++;
}
void
NSObject_release(obj_handle_t object) {
  std::lock_guard lock(fake);
  EXPECT(references[object] > 0);
  if (--references[object])
    return;
  EXPECT(object == kSet || !members.count(object));
  references.erase(object);
}
obj_handle_t
MTLDevice_newResidencySet(obj_handle_t device, uint64_t, obj_handle_t *) {
  if (!device)
    return 0;
  std::lock_guard lock(fake);
  references[kSet] = 1;
  return kSet;
}
void
MTLResidencySet_addAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  std::lock_guard lock(fake);
  for (uint64_t i = 0; i < count; i++) {
    EXPECT(references[allocations[i]] > 0);
    EXPECT(pending.insert(allocations[i]).second);
  }
}
void
MTLResidencySet_removeAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  std::lock_guard lock(fake);
  for (uint64_t i = 0; i < count; i++)
    EXPECT(pending.erase(allocations[i]));
}
void
MTLResidencySet_commit(obj_handle_t) {
  std::lock_guard lock(fake);
  commits++;
  // until here the objects taken out were whole
  for (auto object : members)
    EXPECT(references[object] > 0 && hosted.count(object));
  members = pending;
}
void
MTLResidencySet_requestResidency(obj_handle_t) {
  std::lock_guard lock(fake);
  requests++;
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
void
mullion::Logger::err(const std::string &) {}

// an allocation as Buffer's and Texture's are: a Metal object over host memory
struct Resource {
  std::shared_ptr<void> memory;
  WMT::Reference<WMT::Allocation> object;

  Resource() {
    std::lock_guard lock(fake);
    object.handle = ++next;
    references[object.handle] = 1;
    hosted.insert(object.handle);
    memory = std::shared_ptr<void>(std::malloc(16), [handle = object.handle](void *bytes) {
      {
        std::lock_guard lock(fake);
        // Metal gave the object up first
        EXPECT(!references.count(handle));
        hosted.erase(handle);
      }
      std::free(bytes);
    });
  }
};

static bool
Member(obj_handle_t object) {
  std::lock_guard lock(fake);
  return members.count(object);
}
static bool
Whole(obj_handle_t object) {
  std::lock_guard lock(fake);
  return references.count(object) && hosted.count(object);
}

int
main() {
  WMT::Device device;
  EXPECT(!DeviceResidency::Create(device));
  device.handle = 1;
  auto residency = DeviceResidency::Create(device);
  EXPECT(residency && residency->set().handle == kSet);

  residency->Add({});
  residency->Remove({});
  residency->Commit();
  EXPECT(commits == 0);

  obj_handle_t handle;
  {
    Resource a;
    handle = a.object.handle;
    residency->Add(a.object);
    residency->Commit();
    EXPECT(Member(handle) && commits == 1);
    residency->Commit();
    EXPECT(commits == 1);
    residency->Remove(a.object, a.memory);
  }
  EXPECT(Member(handle) && Whole(handle));
  residency->Commit();
  EXPECT(!Member(handle) && !Whole(handle) && commits == 2);

  // released before a commit: the set never has it, and it goes at once
  {
    Resource a;
    handle = a.object.handle;
    residency->Add(a.object);
    residency->Remove(a.object, a.memory);
  }
  EXPECT(!Whole(handle));
  residency->Commit();
  EXPECT(commits == 2);

  // two holders of one heap, then one that comes back between two commits
  {
    Resource heap;
    handle = heap.object.handle;
    residency->Add(heap.object);
    residency->Add(heap.object);
    residency->Commit();
    residency->Remove(heap.object);
    residency->Commit();
    EXPECT(Member(handle) && commits == 3);
    residency->Remove(heap.object, heap.memory);
    residency->Add(heap.object);
    residency->Commit();
    EXPECT(Member(handle) && commits == 4);
    residency->Remove(heap.object, heap.memory);
  }
  // the heartbeat of an idle device frees what was released
  residency->CommitIdle(false);
  EXPECT(!Whole(handle) && requests == 0);
  residency->CommitIdle(true);
  EXPECT(commits == 5 && requests == 1);

  // threads that make resources, use them and release them while others commit
  std::atomic<bool> done = false;
  std::thread heartbeat([&] {
    while (!done)
      residency->CommitIdle(true);
  });
  std::vector<std::thread> threads;
  for (int t = 0; t < 3; t++)
    threads.emplace_back([&] {
      for (int i = 0; i < 2000; i++) {
        std::vector<Resource> made(1 + i % 5);
        for (auto &a : made)
          residency->Add(a.object);
        if (i % 3)
          residency->Commit();
        for (auto &a : made) {
          EXPECT(!(i % 3) || Member(a.object.handle));
          residency->Remove(a.object, a.memory);
        }
      }
    });
  for (auto &thread : threads)
    thread.join();
  done = true;
  heartbeat.join();

  // the last holder's release ends with the set, whose queue may outlive it
  {
    Resource a;
    residency->Add(a.object);
    residency->Commit();
    residency->Remove(a.object, a.memory);
  }
  residency.reset();
  EXPECT(members.empty() && hosted.empty() && references.empty());
  std::puts("passed");
}
