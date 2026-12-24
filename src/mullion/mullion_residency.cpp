#include "mullion_residency.hpp"
#include "log/log.hpp"
#include <mutex>
#include <utility>

namespace mullion {

std::shared_ptr<DeviceResidency>
DeviceResidency::Create(WMT::Device device) {
  WMT::Reference<WMT::Error> error;
  auto set = device.newResidencySet(0, error);
  if (!set) {
    ERR("Failed to create MTLResidencySet: ", error.description().getUTF8String());
    return nullptr;
  }
  return std::shared_ptr<DeviceResidency>(new DeviceResidency(std::move(set)));
}

DeviceResidency::~DeviceResidency() {
  // a queue may outlive its device in Metal, and the set with it
  Commit();
}

void
DeviceResidency::Add(WMT::Allocation allocation) {
  if (!allocation)
    return;
  std::lock_guard<mullion::mutex> lock(changes_lock_);
  if (!holders_[allocation.handle]++)
    additions_.emplace(allocation.handle, allocation);
}

void
DeviceResidency::Remove(WMT::Allocation allocation, std::shared_ptr<void> memory) {
  std::lock_guard<mullion::mutex> lock(changes_lock_);
  auto holders = holders_.find(allocation.handle);
  if (holders == holders_.end() || --holders->second)
    return;
  holders_.erase(holders);
  // one the set never had
  if (additions_.erase(allocation.handle))
    return;
  removals_.push_back({std::move(memory), allocation});
}

std::vector<DeviceResidency::Removal>
DeviceResidency::CommitChanges() {
  std::unordered_map<obj_handle_t, WMT::Reference<WMT::Allocation>> additions;
  std::vector<Removal> removals;
  {
    std::lock_guard<mullion::mutex> lock(changes_lock_);
    additions.swap(additions_);
    removals.swap(removals_);
  }
  if (additions.empty() && removals.empty())
    return removals;
  // removals first: an allocation in both was taken out and then added again
  std::vector<WMT::Allocation> run;
  for (auto &removal : removals)
    run.push_back(removal.allocation);
  if (!run.empty())
    set_.removeAllocations(run.data(), run.size());
  run.clear();
  for (auto &[handle, allocation] : additions)
    run.push_back(allocation);
  if (!run.empty())
    set_.addAllocations(run.data(), run.size());
  set_.commit();
  return removals;
}

void
DeviceResidency::Commit() {
  std::vector<Removal> removed;
  std::lock_guard<mullion::mutex> lock(set_lock_);
  removed = CommitChanges();
}

void
DeviceResidency::CommitIdle(bool keep_resident) {
  std::vector<Removal> removed;
  std::lock_guard<mullion::mutex> lock(set_lock_);
  removed = CommitChanges();
  if (keep_resident)
    set_.requestResidency();
}

} // namespace mullion
