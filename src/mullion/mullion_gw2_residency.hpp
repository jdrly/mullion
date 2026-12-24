#pragma once

#include "Metal.hpp"
#include "thread.hpp"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// MULLION_RESIDENCY_SET=1: one MTLResidencySet for the Metal device, attached to every D3D11 command queue on it, in
// place of a useResource for each resource in each encoder. my DXMT fork has the same, but its buffers and textures
// enter the set when they are made. here they do when an encoder first names them (ArgumentEncodingContext::
// makeResident), so what no shader reads by address never does.
//
// - an allocation is in the set while one of its residency states (MULLION_RESOURCE_RESIDENCY_STATE: a buffer's own,
//   and one for each view) holds a ResidencyTicket for it. they go with the allocation, whose last reference goes no
//   sooner than the last chunk that used it has completed (CommandChunk::reset), so nothing leaves the set under the
//   GPU
// - Enter and Leave only list the change. Commit makes the listed ones, before each command buffer is committed, and
//   returns at once when there are none. an allocation enters while its commands are encoded, so the set has it by the
//   time Metal gets the command buffer
// - the set's owner holds the Metal object until its removal is committed, so its handle names nothing else before that
// - what the set can't or shouldn't hold is spilled: it has no ticket and keeps its useResource
//   (HeldByResidencySet)
//
// MULLION_METAL4=1 (mullion_gw2_mtl4.hpp) has the set on its Metal 4 queue whether or not MULLION_RESIDENCY_SET asks
namespace mullion::gw2 {

class DeviceResidency;

// keeps an allocation in the set until it goes. of the encode thread, but for its end, which any thread may bring
class ResidencyTicket {
public:
  ResidencyTicket() = default;
  ResidencyTicket(const ResidencyTicket &) = delete;
  ResidencyTicket &operator=(const ResidencyTicket &) = delete;
  inline ~ResidencyTicket();

  explicit
  operator bool() const {
    return residency_.load(std::memory_order_relaxed);
  }

private:
  friend class DeviceResidency;
  // stored last. the thread that drops an allocation's last reference (Allocation::decRef) has no acquire to see the
  // others' writes by, so the end takes this with an exchange, which can't read an old value, and the handle by it
  std::atomic<DeviceResidency *> residency_{nullptr};
  obj_handle_t allocation_ = NULL_OBJECT_HANDLE;
};

class DeviceResidency {
public:
  // the process's. never destroyed, as allocations are still freed while the process ends
  static DeviceResidency &
  Get() {
    static auto residency = new DeviceResidency;
    return *residency;
  }

  // whether `queue` has the set from here on: not where Metal made none, nor on another device than the first queue's
  template <typename Queue>
  bool
  Attach(WMT::Device device, Queue queue) {
    std::lock_guard lock(set_mutex_);
    if (!asked_) {
      asked_ = true;
      device_ = device;
      WMT::Reference<WMT::Error> error;
      set_ = device.newResidencySet(kInitialCapacity, error);
    }
    if (!set_ || device_ != device)
      return false;
    queue.addResidencySet(set_);
    return true;
  }

  // for a queue that has it: a Metal 4 command buffer names the sets it uses
  WMT::ResidencySet
  Set() const {
    return set_;
  }

  // gives an empty `ticket` for the allocation, which is in the set from the next Commit on. false for a null one
  bool
  Enter(ResidencyTicket &ticket, WMT::Allocation allocation) {
    if (!allocation)
      return false;
    std::lock_guard lock(mutex_);
    auto &entry = entries_[allocation.handle];
    if (!entry.object)
      entry.object = allocation;
    if (!entry.tickets++)
      List(allocation.handle, entry);
    ticket.allocation_ = allocation.handle;
    ticket.residency_.store(this, std::memory_order_release);
    return true;
  }

  // before every command buffer of a queue with the set is committed
  void
  Commit() {
    // the encode thread sees its own Enter here. another queue's thread that is making its change now has not stored
    // it in applied_ yet, so this one waits for it below
    if (applied_.load(std::memory_order_acquire) == listed_.load(std::memory_order_acquire))
      return;
    // released last, after the set has let go of them and outside both locks
    std::vector<WMT::Reference<WMT::Allocation>> gone;
    std::lock_guard set_lock(set_mutex_);
    std::vector<WMT::Allocation> adds, removes;
    uint64_t listed;
    {
      std::lock_guard lock(mutex_);
      listed = listed_.load(std::memory_order_relaxed);
      for (auto handle : changed_) {
        auto found = entries_.find(handle);
        auto &entry = found->second;
        entry.listed = false;
        if (entry.tickets) {
          if (!std::exchange(entry.resident, true))
            adds.push_back(entry.object);
          continue;
        }
        if (entry.resident)
          removes.push_back(entry.object);
        gone.push_back(std::move(entry.object));
        entries_.erase(found);
      }
      changed_.clear();
      resident_ += adds.size() - removes.size();
      adds_ += adds.size();
      removes_ += removes.size();
      commits_ += !adds.empty() || !removes.empty();
    }
    if (!adds.empty())
      set_.addAllocations(adds.data(), adds.size());
    if (!removes.empty())
      set_.removeAllocations(removes.data(), removes.size());
    if (!adds.empty() || !removes.empty())
      set_.commit();
    applied_.store(listed, std::memory_order_release);
  }

  // calls `each` with a function that says whether an allocation is in the set from the next Commit on. it stays there
  // while the asking chunk retains it, as its tickets go with it
  template <typename Each>
  void
  Ask(Each &&each) {
    std::lock_guard lock(mutex_);
    each([&](obj_handle_t allocation) {
      auto found = entries_.find(allocation);
      return found != entries_.end() && found->second.tickets;
    });
  }

  struct Totals {
    // allocations in the set now
    uint64_t resident;
    // since the last Take
    uint64_t adds, removes, commits;
  };

  Totals
  Take() {
    std::lock_guard lock(mutex_);
    return {resident_, std::exchange(adds_, 0), std::exchange(removes_, 0), std::exchange(commits_, 0)};
  }

private:
  friend class ResidencyTicket;

  static constexpr uint64_t kInitialCapacity = 4096;

  struct Entry {
    WMT::Reference<WMT::Allocation> object;
    uint32_t tickets = 0;
    // in the set, as of the last Commit
    bool resident = false;
    // in changed_
    bool listed = false;
  };

  void
  Leave(obj_handle_t allocation) {
    // the process ends, and a thread it has ended may have held the lock
    if (this_thread::isInModuleDetachment())
      return;
    std::lock_guard lock(mutex_);
    auto &entry = entries_.find(allocation)->second;
    if (!--entry.tickets)
      List(allocation, entry);
  }

  // under mutex_
  void
  List(obj_handle_t allocation, Entry &entry) {
    if (std::exchange(entry.listed, true))
      return;
    changed_.push_back(allocation);
    listed_.fetch_add(1, std::memory_order_release);
  }

  // held over the set's calls, which can take as long as the kernel needs for new memory. taken before mutex_
  mullion::mutex set_mutex_;
  bool asked_ = false;
  WMT::Device device_;
  WMT::Reference<WMT::ResidencySet> set_;

  // of everything below but the two counts. never held over a call that waits, as threads that free resources take it
  mullion::mutex mutex_;
  std::unordered_map<obj_handle_t, Entry> entries_;
  std::vector<obj_handle_t> changed_;
  uint64_t resident_ = 0, adds_ = 0, removes_ = 0, commits_ = 0;

  // how many changes were ever listed, and how many of them the set has
  std::atomic<uint64_t> listed_{0}, applied_{0};
};

// a command queue's hold of the set. a member that goes after all of the queue's members that hold allocations, so what
// they were the last to hold leaves the set as the queue goes, though no queue may commit again
class QueueResidency {
public:
  QueueResidency() = default;
  QueueResidency(const QueueResidency &) = delete;
  QueueResidency &operator=(const QueueResidency &) = delete;

  ~QueueResidency() {
    // the process ends, and a thread it has ended may have held a lock
    if (residency_ && !this_thread::isInModuleDetachment())
      residency_->Commit();
  }

  // whether the queue has the set (DeviceResidency::Attach)
  template <typename Queue>
  bool
  Attach(DeviceResidency &residency, WMT::Device device, Queue queue) {
    if (residency.Attach(device, queue))
      residency_ = &residency;
    return residency_;
  }

  // null without the set
  DeviceResidency *
  get() const {
    return residency_;
  }

  DeviceResidency *
  operator->() const {
    return residency_;
  }

  explicit
  operator bool() const {
    return residency_;
  }

private:
  DeviceResidency *residency_ = nullptr;
};

inline ResidencyTicket::~ResidencyTicket() {
  if (auto residency = residency_.exchange(nullptr, std::memory_order_acquire))
    residency->Leave(allocation_);
}

// what a context has encoded since its last lines. of its encode thread
struct EncodeTotals {
  // makeResident's: resources outside the set, or without it all of them. the few an indirect draw's marshalling names
  // are not in it
  uint64_t use_resources = 0;
  uint64_t encoders = 0, fence_waits = 0, fence_updates = 0;
};

// MULLION_STATS=1: lines of the log beside those of mullion_d3d11_stats.hpp, per frame where they have /f. not by
// std::format, whose header every file with a buffer would then read
inline std::string
ResidencyLine(const EncodeTotals &encoded, uint64_t frames, const DeviceResidency::Totals *set, uint64_t device_bytes) {
  auto totals = set ? *set : DeviceResidency::Totals{};
  char line[256];
  snprintf(
      line, sizeof(line), "RESIDENCY set=%s useres/f=%.1f resident=%llu adds=%llu removes=%llu commits=%llu devmb=%.1f",
      set ? "on" : "off", double(encoded.use_resources) / frames, (unsigned long long)totals.resident,
      (unsigned long long)totals.adds, (unsigned long long)totals.removes, (unsigned long long)totals.commits,
      device_bytes / 1e6
  );
  return line;
}

inline std::string
DependencyLine(const EncodeTotals &encoded, uint64_t frames, bool compressed, bool all_stages) {
  char line[256];
  snprintf(
      line, sizeof(line), "DEPS policy=%s stages=%s encoders/f=%.1f waits/f=%.1f updates/f=%.1f",
      compressed ? "compressed" : "legacy", all_stages ? "all" : "narrow", double(encoded.encoders) / frames,
      double(encoded.fence_waits) / frames, double(encoded.fence_updates) / frames
  );
  return line;
}

} // namespace mullion::gw2
