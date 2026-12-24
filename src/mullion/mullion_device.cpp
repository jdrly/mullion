#include "mullion_device.hpp"
#include "config/config.hpp"
#include "mullion_command_queue.hpp"
#include "Metal.hpp"
#include "mullion_heartbeat.hpp"
#include "mullion_info.hpp"
#include "mullion_residency.hpp"
#include "util_error.hpp"
#include <mutex>

namespace mullion {

class DeviceImpl : public Device {
public:
  virtual WMT::Device
  device() override {
    return device_;
  };
  virtual CommandQueue &
  queue() override {
    return cmd_queue_;
  };

  virtual const std::shared_ptr<DeviceResidency> &
  residency() override {
    return residency_;
  };

  virtual WMTMetalVersion metalVersion() override {
    return metal_version_;
  };

  virtual uint64_t maxObjectThreadgroups() final {
    return max_object_threadgroups_;
  };

  virtual uint32_t maxMeshThreadgroups() final {
    std::call_once(mesh_grid_asked_, [&] { max_mesh_threadgroups_ = MeshGridLimit(device_); });
    return max_mesh_threadgroups_;
  };

  DeviceImpl(const DEVICE_DESC &desc) :
      device_(desc.device),
      residency_(MakeResidency(device_)),
      cmd_queue_(device_, residency_) {
    metal_version_ = ShaderMetalVersion(device_);
    MaximizeConcurrentCompilation(device_);
    if (!device_.supportsFamily(WMTGPUFamilyApple7)) {
      WARN("Experimental non-Apple GPU support");
      max_object_threadgroups_ = 1024;
    } else {
      max_object_threadgroups_ = -1ull;
    }
    heartbeat_ = heartbeat::Watch([residency = residency_](bool resident) { residency->CommitIdle(resident); });
  }

  ~DeviceImpl() {
    heartbeat::Forget(heartbeat_);
  }

private:
  // the queue starts its threads as it is made, so a device without a set fails before
  static std::shared_ptr<DeviceResidency>
  MakeResidency(WMT::Device device) {
    auto residency = DeviceResidency::Create(device);
    if (!residency)
      throw MTLD3DError("no MTLResidencySet");
    return residency;
  }

  WMT::Reference<WMT::Device> device_;
  std::shared_ptr<DeviceResidency> residency_;
  CommandQueue cmd_queue_;
  WMTMetalVersion metal_version_;
  uint64_t max_object_threadgroups_;
  std::once_flag mesh_grid_asked_;
  uint32_t max_mesh_threadgroups_ = 0;
  uint64_t heartbeat_ = 0;
};

std::unique_ptr<Device>
CreateMullionDevice(const DEVICE_DESC &desc) {
  return std::make_unique<DeviceImpl>(desc);
};

} // namespace mullion
