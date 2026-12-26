#pragma once

#include "Metal.hpp"
#include "rc/util_rc_ptr.hpp"
#include <atomic>

namespace mullion {

class SpatialScaler {
public:
  void incRef();
  void decRef();

  // metal4: a scaler for Metal 4 command buffers (MTL4FXSpatialScaler)
  SpatialScaler(WMT::Device device, const WMTFXSpatialScalerInfo &info, bool metal4);

  // for D3D11, whose Metal 4 queue can hand work to Metal 3 (flushCommands): with `metal4` a Metal 4 one, or a Metal 3
  // one where MetalFX makes none. null where it makes neither
  static Rc<SpatialScaler> Create(WMT::Device device, const WMTFXSpatialScalerInfo &info, bool metal4);

  WMT::FXSpatialScaler scaler() {
    return scaler_;
  }

  // the command buffers that take it: only Metal 4 ones, or only Metal 3 ones
  bool
  metal4() const {
    return metal4_;
  }

  // what its textures have to be made with, at least
  WMTTextureUsage
  colorUsage() const {
    return usage_.color;
  }

  WMTTextureUsage
  outputUsage() const {
    return usage_.output;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  const bool metal4_;
  WMTFXSpatialScalerUsage usage_{};
  WMT::Reference<WMT::FXSpatialScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
  std::atomic<uint32_t> refcount_;
};

class TemporalScaler {
public:
  void incRef();
  void decRef();

  // metal4: a scaler for Metal 4 command buffers (MTL4FXTemporalScaler). motion vectors that hold jitter
  // (info.jittered_motion_vectors) have it taken out where MetalFX does that (macOS 27), and are read as they are
  // elsewhere
  TemporalScaler(WMT::Device device, const WMTFXTemporalScalerInfo &info, bool metal4 = false);

  WMT::FXTemporalScaler scaler() {
    return scaler_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  WMT::Reference<WMT::FXTemporalScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
  std::atomic<uint32_t> refcount_;
};

// MetalFX temporal denoised upscaling (MTLFXTemporalDenoisedScaler)
class DenoisedScaler {
public:
  void incRef();
  void decRef();

  DenoisedScaler(WMT::Device device, const WMTFXDenoisedScalerInfo &info, bool metal4);

  WMT::FXDenoisedScaler scaler() {
    return scaler_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  WMT::Reference<WMT::FXDenoisedScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
  std::atomic<uint32_t> refcount_;
};

// MetalFX frame interpolation (MTLFXFrameInterpolator)
class FrameInterpolator {
public:
  void incRef();
  void decRef();

  FrameInterpolator(WMT::Device device, const WMTFXFrameInterpolatorInfo &info, bool metal4);

  WMT::FXFrameInterpolator interpolator() {
    return interpolator_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  WMT::Reference<WMT::FXFrameInterpolator> interpolator_;
  WMT::Reference<WMT::Fence> fence_;
  std::atomic<uint32_t> refcount_;
};

} // namespace mullion