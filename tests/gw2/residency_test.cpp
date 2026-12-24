// MULLION_RESIDENCY_SET: the device's residency set (mullion_gw2_residency.hpp) against a Metal that keeps count. what
// a command buffer uses without naming it must be in the set Metal has committed, from the command buffer's commit to
// its completion; what spills is named once an encoder; what the set lets go of is freed.
// g++ -std=c++20 -Wall -Wextra -Wno-unused-parameter -pthread -Isrc/mullion -Isrc/util -Isrc/winemetal
//   -isystem include/native/windows tests/gw2/residency_test.cpp -o /tmp/t && /tmp/t
#include "check.hpp"
// as meson.build has it, for Metal.hpp
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "mullion_allocation.cpp"
#include "mullion_residency.hpp"

#include <array>
#include <condition_variable>
#include <deque>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>

using namespace mullion;

namespace {

// Metal's objects, by handle, and the one set
struct Metal {
  std::mutex mutex;
  std::unordered_map<obj_handle_t, int> references;
  obj_handle_t next = 1000;
  bool makes_sets = true;
  std::set<obj_handle_t> pending, committed;
  std::vector<obj_handle_t> queues;
  unsigned commits = 0;

  obj_handle_t
  Make() {
    std::lock_guard lock(mutex);
    references[++next] = 1;
    return next;
  }

  bool
  Lives(obj_handle_t handle) {
    std::lock_guard lock(mutex);
    return references.contains(handle);
  }

  bool
  Resident(obj_handle_t handle) {
    std::lock_guard lock(mutex);
    return committed.contains(handle);
  }
} metal;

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
  if (handle && !--metal.references[handle]) {
    // the handle may name another object from here on
    CHECK(!metal.pending.contains(handle) && !metal.committed.contains(handle));
    metal.references.erase(handle);
  }
}
obj_handle_t
MTLDevice_newResidencySet(obj_handle_t, uint64_t, obj_handle_t *) {
  return metal.makes_sets ? metal.Make() : 0;
}
void
MTLCommandQueue_addResidencySet(obj_handle_t queue, obj_handle_t) {
  metal.queues.push_back(queue);
}
void
MTLResidencySet_addAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  std::lock_guard lock(metal.mutex);
  for (uint64_t i = 0; i < count; i++)
    CHECK(metal.references.contains(allocations[i]) && metal.pending.insert(allocations[i]).second);
}
void
MTLResidencySet_removeAllocations(obj_handle_t, const obj_handle_t *allocations, uint64_t count) {
  std::lock_guard lock(metal.mutex);
  for (uint64_t i = 0; i < count; i++)
    CHECK(metal.references.contains(allocations[i]) && metal.pending.erase(allocations[i]));
}
void
MTLResidencySet_commit(obj_handle_t) {
  std::lock_guard lock(metal.mutex);
  metal.committed = metal.pending;
  metal.commits++;
}
}

namespace {

// an allocation as a buffer or a texture is one: its states go after its Metal object's own reference
class Memory final : public Allocation {
public:
  explicit Memory(bool spills = false) : spills(spills), object(metal.Make()) {}

  // ManyQueues deletes what its threads freed once they have joined. Allocation::decRef drops the last reference
  // without an acquire, so the thread sanitizer sees a race on the count if the freeing thread deletes it. all else of
  // it goes on that thread, as in Mullion
  static void
  DeleteFreed() {
    for (auto memory : std::exchange(freed_, {}))
      delete memory;
  }

  std::unique_ptr<std::array<MULLION_RESOURCE_RESIDENCY_STATE, 3>> states =
      std::make_unique<std::array<MULLION_RESOURCE_RESIDENCY_STATE, 3>>();
  const bool spills;
  WMT::Reference<WMT::Allocation> object;

private:
  void
  free() override {
    object = nullptr;
    states.reset();
    std::lock_guard lock(freed_mutex_);
    freed_.push_back(this);
  }

  static inline std::mutex freed_mutex_;
  static inline std::vector<Memory *> freed_;
};

// a chunk of a queue: what it holds until it completes (CommandChunk's own tracker), and what its shaders use
struct Chunk {
  AllocationRefTracking holds;
  std::deque<std::vector<char>> storage;
  std::vector<obj_handle_t> unnamed;
  uint64_t named = 0;

  // ArgumentEncodingContext::makeResident
  void
  Use(gw2::DeviceResidency *residency, uint64_t encoder, Memory *memory, unsigned state = 0) {
    auto hold = [&] {
      while (!holds.track(memory))
        holds.addStorage(storage.emplace_back(4096).data(), 4096);
    };
    if (HeldByResidencySet(residency, (*memory->states)[state], memory->object, [&] { return memory->spills; })) {
      hold();
      unnamed.push_back(memory->object);
      return;
    }
    hold();
    auto requested = MULLION_RESOURCE_RESIDENCY_FRAGMENT_READ;
    named += CheckResourceResidency((*memory->states)[state], encoder, requested);
  }

  void
  Runs() const {
    for (auto handle : unnamed)
      CHECK(metal.Resident(handle));
  }

  void
  Complete() {
    Runs();
    holds.clear();
    unnamed.clear();
  }
};

void
Reset() {
  CHECK(metal.pending.empty() && metal.committed.empty());
  metal.commits = 0;
  metal.queues.clear();
}

const WMT::Device kDevice{7}, kOther{8};

void
AttachesToOneDevice() {
  {
    gw2::DeviceResidency residency;
    CHECK(residency.Attach(kDevice, WMT::CommandQueue{1}) && residency.Attach(kDevice, WMT::CommandQueue{2}));
    CHECK(!residency.Attach(kOther, WMT::CommandQueue{3}));
    CHECK((metal.queues == std::vector<obj_handle_t>{1, 2}));
  }
  metal.makes_sets = false;
  gw2::DeviceResidency none;
  CHECK(!none.Attach(kDevice, WMT::CommandQueue{4}));
  metal.makes_sets = true;
  // a queue without it stays without, as another may have been told no already
  CHECK(!none.Attach(kDevice, WMT::CommandQueue{4}));
  Reset();
}

void
EntersOnceAndLeavesLast() {
  gw2::DeviceResidency residency;
  CHECK(residency.Attach(kDevice, WMT::CommandQueue{1}));
  residency.Commit();
  CHECK(!metal.commits);

  auto memory = Rc<Memory>(new Memory);
  obj_handle_t handle = memory->object;
  Chunk first, second;
  first.Use(&residency, 1, memory.ptr());
  CHECK(!metal.Resident(handle));
  residency.Commit();
  first.Runs();
  CHECK(metal.commits == 1 && first.named == 0);
  // the steady state: nothing is named, listed or committed
  for (uint64_t encoder = 2; encoder < 100; encoder++) {
    second.Use(&residency, encoder, memory.ptr(), encoder % 3);
    residency.Commit();
  }
  CHECK(metal.commits == 1 && second.named == 0);
  auto totals = residency.Take();
  CHECK(totals.resident == 1 && totals.adds == 1 && totals.removes == 0 && totals.commits == 1);

  // its last owner but the chunks goes, and then a chunk at a time
  memory = nullptr;
  residency.Commit();
  first.Complete();
  residency.Commit();
  second.Runs();
  CHECK(metal.commits == 1 && metal.Resident(handle));
  second.Complete();
  // out of the application's sight, but in the set and alive until the next commit
  CHECK(metal.Resident(handle) && metal.Lives(handle));
  residency.Commit();
  CHECK(metal.commits == 2 && !metal.Resident(handle) && !metal.Lives(handle));
  totals = residency.Take();
  CHECK(totals.resident == 0 && totals.adds == 0 && totals.removes == 1 && totals.commits == 1);
  Reset();
}

// the members of a command queue that matter as it goes, in CommandQueue's order: chunks first, and after the set's
// hold what the encoding context still has bound and the counters
void
TeardownLeavesNothing() {
  gw2::DeviceResidency residency;
  std::vector<obj_handle_t> handles;
  {
    struct Queue {
      Chunk chunk;
      gw2::QueueResidency residency;
      std::vector<Rc<Memory>> context;
      Rc<Memory> counters;
    } queue, other;
    CHECK(!queue.residency && !queue.residency.get());
    CHECK(queue.residency.Attach(residency, kDevice, WMT::CommandQueue{1}));
    CHECK(!other.residency.Attach(residency, kOther, WMT::CommandQueue{2}) && !other.residency);
    for (unsigned i = 0; i < 4; i++) {
      auto memory = Rc<Memory>(new Memory);
      handles.push_back(memory->object);
      queue.chunk.Use(queue.residency.get(), 1, memory.ptr(), i % 3);
      // the first only the chunk holds
      if (i == 3)
        queue.counters = memory;
      else if (i)
        queue.context.push_back(memory);
    }
    queue.residency->Commit();
    // CommandQueue::Shutdown
    queue.chunk.Complete();
    for (auto handle : handles)
      CHECK(metal.Resident(handle));
  }
  Memory::DeleteFreed();
  for (auto handle : handles)
    CHECK(!metal.Resident(handle) && !metal.Lives(handle));
  auto totals = residency.Take();
  CHECK(!totals.resident && totals.adds == 4 && totals.removes == 4 && totals.commits == 2);
  Reset();
}

// changes that come to nothing before a commit
void
ChangesCancel() {
  gw2::DeviceResidency residency;
  CHECK(residency.Attach(kDevice, WMT::CommandQueue{1}));
  obj_handle_t handle;
  {
    MULLION_RESOURCE_RESIDENCY_STATE state;
    WMT::Reference<WMT::Allocation> object(metal.Make());
    handle = object;
    CHECK(residency.Enter(state.ticket, object));
  }
  CHECK(metal.Lives(handle));
  residency.Commit();
  CHECK(!metal.commits && !metal.Lives(handle));

  // a view goes and another comes, as for a render target that is used again (D3D11TexturePool)
  WMT::Reference<WMT::Allocation> object(metal.Make());
  auto view = std::make_unique<MULLION_RESOURCE_RESIDENCY_STATE>();
  CHECK(residency.Enter(view->ticket, object));
  residency.Commit();
  view = std::make_unique<MULLION_RESOURCE_RESIDENCY_STATE>();
  CHECK(!view->ticket && residency.Enter(view->ticket, object));
  residency.Commit();
  CHECK(metal.commits == 1 && metal.Resident(object));
  view = nullptr;
  residency.Commit();
  CHECK(metal.commits == 2 && metal.Lives(object) && !metal.Resident(object));
  Reset();
}

void
Spills() {
  gw2::DeviceResidency residency;
  CHECK(residency.Attach(kDevice, WMT::CommandQueue{1}));
  auto spilled = Rc<Memory>(new Memory(true)), held = Rc<Memory>(new Memory);
  for (auto set : {(gw2::DeviceResidency *)nullptr, &residency}) {
    Chunk chunk;
    for (uint64_t encoder = 1; encoder <= 10; encoder++)
      for (unsigned draw = 0; draw < 5; draw++) {
        chunk.Use(set, encoder + (set ? 10 : 0), spilled.ptr());
        chunk.Use(set, encoder + (set ? 10 : 0), held.ptr());
      }
    // once an encoder each without a set, as before it; with one only what spills
    CHECK(chunk.named == (set ? 10 : 20));
    residency.Commit();
    chunk.Complete();
  }
  CHECK(!metal.Resident(spilled->object) && metal.Resident(held->object));
  // Metal made no object
  MULLION_RESOURCE_RESIDENCY_STATE state;
  CHECK(!HeldByResidencySet(&residency, state, {}, [] { return false; }) && !state.ticket);
  spilled = held = nullptr;
  residency.Commit();
  Reset();
}

// queues of one device, each with its encode and its finish thread, that share the set: allocations are made, used by
// some chunks and dropped, and a chunk completes long after it was committed
void
ManyQueues() {
  gw2::DeviceResidency residency;
  constexpr unsigned kQueues = 3, kChunks = 400, kInFlight = 6;
  std::vector<std::thread> threads;
  std::atomic<uint64_t> named{0};
  struct Queue {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::unique_ptr<Chunk>> committed;
    bool ended = false;
  };
  std::array<Queue, kQueues> queues;
  for (unsigned at = 0; at < kQueues; at++) {
    auto &queue = queues[at];
    CHECK(residency.Attach(kDevice, WMT::CommandQueue{at + 1}));
    threads.emplace_back([&, at] {
      std::mt19937 rng(at);
      std::vector<Rc<Memory>> memory(24);
      for (unsigned id = 1; id <= kChunks; id++) {
        auto chunk = std::make_unique<Chunk>();
        for (unsigned use = 0; use < 40; use++) {
          auto &used = memory[rng() % memory.size()];
          if (!used || rng() % 20 == 0)
            used = new Memory(rng() % 8 == 0);
          chunk->Use(&residency, id, used.ptr(), rng() % 3);
        }
        residency.Commit();
        chunk->Runs();
        named += chunk->named;
        std::unique_lock lock(queue.mutex);
        queue.changed.wait(lock, [&] { return queue.committed.size() < kInFlight; });
        queue.committed.push_back(std::move(chunk));
        queue.changed.notify_all();
      }
      std::lock_guard lock(queue.mutex);
      queue.ended = true;
      queue.changed.notify_all();
    });
    threads.emplace_back([&] {
      for (;;) {
        std::unique_ptr<Chunk> chunk;
        {
          std::unique_lock lock(queue.mutex);
          queue.changed.wait(lock, [&] { return queue.committed.size() || queue.ended; });
          if (queue.committed.empty())
            return;
          chunk = std::move(queue.committed.front());
          queue.committed.pop_front();
          queue.changed.notify_all();
        }
        chunk->Complete();
      }
    });
  }
  for (auto &thread : threads)
    thread.join();
  Memory::DeleteFreed();
  CHECK(named > 0);
  residency.Commit();
  auto totals = residency.Take();
  CHECK(!totals.resident && totals.adds == totals.removes && totals.adds > 1000 && totals.commits == metal.commits);
  Reset();
}

void
Lines() {
  gw2::EncodeTotals encoded{.use_resources = 30, .encoders = 250, .fence_waits = 405, .fence_updates = 500};
  gw2::DeviceResidency::Totals set{.resident = 8150, .adds = 3, .removes = 2, .commits = 1};
  CHECK(gw2::ResidencyLine(encoded, 10, &set, 2'500'000'000) ==
        "RESIDENCY set=on useres/f=3.0 resident=8150 adds=3 removes=2 commits=1 devmb=2500.0");
  CHECK(gw2::ResidencyLine(encoded, 10, nullptr, 0) ==
        "RESIDENCY set=off useres/f=3.0 resident=0 adds=0 removes=0 commits=0 devmb=0.0");
  CHECK(gw2::DependencyLine(encoded, 10, true, false) ==
        "DEPS policy=compressed stages=narrow encoders/f=25.0 waits/f=40.5 updates/f=50.0");
  CHECK(gw2::DependencyLine(encoded, 10, false, true) ==
        "DEPS policy=legacy stages=all encoders/f=25.0 waits/f=40.5 updates/f=50.0");
}

} // namespace

int
main() {
  AttachesToOneDevice();
  EntersOnceAndLeavesLast();
  TeardownLeavesNothing();
  ChangesCancel();
  Spills();
  ManyQueues();
  Lines();
  // every object that was made is gone, the sets with their owners
  CHECK(metal.references.empty());
}
