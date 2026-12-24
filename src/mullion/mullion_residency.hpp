#pragma once
#include "Metal.hpp"
#include "thread.hpp"
#include <memory>
#include <unordered_map>
#include <vector>

namespace mullion {

// a device's MTLResidencySet, which its queues have attached: what the GPU reaches by address or resource ID is
// resident while it is in the set, and no encoder names it. a view is resident with its parent, and a resource placed
// on a heap with the heap.
//
// an allocation leaves the set only once no command buffer in flight can use it: a D3D11 allocation's last reference
// goes with the last chunk that used it, after the GPU completed that chunk, and D3D12 ends its own after the work in
// flight. the Metal object, and the host memory it wraps, live on until the commit that takes the allocation out.
//
// making or releasing a resource only lists the change, under a lock never held across the set's commit (a kernel
// call that makes new memory resident, about 1 ms for 64 MiB), so a thread streaming textures in waits for no queue
class DeviceResidency {
public:
  // null, with the reason logged, where Metal makes no set
  static std::shared_ptr<DeviceResidency> Create(WMT::Device device);
  ~DeviceResidency();

  DeviceResidency(const DeviceResidency &) = delete;
  DeviceResidency &operator=(const DeviceResidency &) = delete;

  WMT::ResidencySet
  set() const {
    return set_;
  }

  // an allocation stays until each Add of it has had its Remove: resources D3D11On12 wraps may share a heap
  void Add(WMT::Allocation allocation);
  // `memory`: the host memory the allocation wraps, kept until Metal has given the allocation up
  void Remove(WMT::Allocation allocation, std::shared_ptr<void> memory = {});

  // makes the changes since the last commit take effect: right before a command buffer that may rely on them commits
  void Commit();
  // the same from the heartbeat, and asks macOS to keep an idle GPU's memory wired (mullion_heartbeat.hpp)
  void CommitIdle(bool keep_resident);

private:
  struct Removal {
    std::shared_ptr<void> memory; // before the allocation, so it is freed after
    WMT::Reference<WMT::Allocation> allocation;
  };

  DeviceResidency(WMT::Reference<WMT::ResidencySet> &&set) : set_(std::move(set)) {}
  // the listed changes, committed under set_lock_; what they removed is the caller's to free without the lock
  std::vector<Removal> CommitChanges();

  WMT::Reference<WMT::ResidencySet> set_;
  mullion::mutex set_lock_;
  // taken after set_lock_ where both are
  mullion::mutex changes_lock_;
  std::unordered_map<obj_handle_t, uint32_t> holders_;
  std::unordered_map<obj_handle_t, WMT::Reference<WMT::Allocation>> additions_;
  std::vector<Removal> removals_;
};

} // namespace mullion
