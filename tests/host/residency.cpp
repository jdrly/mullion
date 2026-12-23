#include <algorithm>
#include <atomic>
#include <cassert>
#include <future>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
namespace mullion = std;
namespace late_fence { using Phase = std::atomic<const char *>; }
namespace hitch { constexpr int Residency = 0; struct Scope { explicit Scope(int) {} ~Scope() {} }; }
constexpr int S_OK = 0;

namespace WMT {
using obj_handle_t = int;
constexpr int NULL_OBJECT_HANDLE = 0;
static std::atomic<int> refs[4];
struct Allocation {
  int handle;
  void retain() { ++refs[handle]; }
  void release() { assert(--refs[handle] >= 0); }
};
#include "reference.inc"
}

struct Pause {
  std::promise<void> entered, resume;
  void block() {
    entered.set_value();
    resume.get_future().wait();
  }
};

struct Set {
  std::set<int> allocations, resident;
  int adds = 0, removes = 0, commits = 0;
  Pause *adding = nullptr, *committing = nullptr;
  void addAllocations(WMT::Allocation *batch, size_t count) {
    if (adding)
      std::exchange(adding, nullptr)->block();
    ++adds;
    for (size_t i = 0; i < count; ++i)
      allocations.insert(batch[i].handle);
  }
  void removeAllocations(WMT::Allocation *batch, size_t count) {
    assert(count == 1);
    ++removes;
    assert(allocations.erase(batch->handle) == 1);
  }
  void commit() {
    if (committing)
      std::exchange(committing, nullptr)->block();
    ++commits;
    resident = allocations;
  }
};

struct Device {
  std::mutex residency_lock_;
  Set residency_set_;
  bool enabled = true;
  bool kQueueResidency() { return enabled; }
#include "device.inc"
};

static void
cancel() {
  Device device;
  auto &set = device.residency_set_;
  device.RegisterResidency({1});
  device.RegisterResidency({2});
  device.RegisterResidency({1});
  assert(WMT::refs[1] == 2);
  device.UnregisterResidency({1});
  assert(WMT::refs[1] == 1);
  device.UnregisterResidency({2});
  device.UnregisterResidency({1});
  assert(!WMT::refs[1] && !WMT::refs[2]);
  device.CommitResidency(nullptr);
  assert(!set.adds && !set.removes && !set.commits);
  device.RegisterResidency({1});
  device.CommitResidency(nullptr);
  device.UnregisterResidency({1});
  device.RegisterResidency({1});
  device.CommitResidency(nullptr);
  assert(set.resident.contains(1) && set.adds == 2 && set.removes == 1 && set.commits == 2);
  device.RegisterResidency({2});
  assert(WMT::refs[2] == 1);
}

static void
queues() {
  Device device;
  auto &set = device.residency_set_;
  Pause first;
  set.committing = &first;
  device.RegisterResidency({1});
  auto commit = [&] { device.CommitResidency(nullptr); };
  auto queue1 = std::async(std::launch::async, commit);
  first.entered.get_future().wait();
  auto creation = std::async(std::launch::async, [&] {
    device.RegisterResidency({2});
    device.RegisterResidency({3});
    device.UnregisterResidency({3});
  });
  assert(creation.wait_for(2s) == std::future_status::ready);
  creation.get();
  auto queue2 = std::async(std::launch::async, [&] {
    commit();
    assert(set.resident == std::set<int>({1, 2}));
  });
  assert(queue2.wait_for(100ms) == std::future_status::timeout);
  first.resume.set_value();
  queue1.get();
  queue2.get();
  commit();
  assert(set.commits == 2 && set.adds == 2 && !set.removes);
}

static void
removeDuringDrain() {
  Device device;
  auto &set = device.residency_set_;
  Pause drain;
  set.adding = &drain;
  device.RegisterResidency({1});
  auto queue = std::async(std::launch::async, [&] { device.CommitResidency(nullptr); });
  drain.entered.get_future().wait();
  assert(WMT::refs[1] == 1);
  auto removal = std::async(std::launch::async, [&] { device.UnregisterResidency({1}); });
  assert(removal.wait_for(100ms) == std::future_status::timeout);
  drain.resume.set_value();
  queue.get();
  removal.get();
  assert(!WMT::refs[1] && set.allocations.empty() && set.removes == 1);
  device.CommitResidency(nullptr);
  assert(set.resident.empty() && set.commits == 2);
}

int main() {
  Device direct{.enabled = false};
  direct.RegisterResidency({1});
  assert(direct.residency_set_.adds == 1 && !WMT::refs[1]);
  direct.UnregisterResidency({1});
  direct.CommitResidency(nullptr);
  assert(direct.residency_set_.removes == 1 && direct.residency_set_.commits == 1);
  cancel();
  assert(!WMT::refs[2]);
  queues();
  removeDuringDrain();
  for (auto &ref : WMT::refs)
    assert(!ref);
}
