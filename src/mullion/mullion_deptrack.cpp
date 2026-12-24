#include "mullion_deptrack.hpp"
#include <algorithm>
#include <cassert>

namespace mullion {

void
GenericAccessTracker::accessShared(
    EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, EncoderId horizon
) {
  if (exclusive_ == id) {
    if (isShared)
      return;
    isShared = 1;
    barrier_state.barrierSet |= kBarrierTypeRW;
    return;
  }
  assert(exclusive_ < id);
  if (shared_.isLastAccess(id))
    return;
  shared_.add(id);
  if (id - exclusive_ < horizon) {
    wait_fences.set(exclusive_);
  }
}

void
GenericAccessTracker::accessExclusive(
    EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, bool uav, EncoderId horizon
) {
  isShared = 0;
  if (exclusive_ == id) {
    barrier_state.barrierSet |= (1 << uav);
    return;
  }
  if (shared_.isLastAccess(id)) {
    barrier_state.barrierSet |= kBarrierTypeRW;
  }
  shared_.enumerate(id, horizon, [&](EncoderId id) { wait_fences.set(id); });
  shared_.clear();
  if (id - exclusive_ < horizon)
    wait_fences.set(exclusive_);
  exclusive_ = id;
}

void
GenericAccessTracker::accessSharedPreRaster(
    EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, EncoderId horizon
) {
  if (exclusive_ == id + 1) {
    if (isSharedPreRaster)
      return;
    isSharedPreRaster = 1;
    if (lastWriteFromPreRaster)
      barrier_state.barrierPreRasterSet |= kBarrierTypeRW;
    else
      barrier_state.barrierPreRasterAfterFragmentSet |= kBarrierTypeRW;
    return;
  }
  if (exclusive_ == id) {
    if (isSharedPreRaster)
      return;
    isSharedPreRaster = 1;
    barrier_state.barrierPreRasterSet |= kBarrierTypeRW;
    return;
  }
  assert(exclusive_ < id);
  if (shared_.isLastAccess(id + 1)) {
    if (isSharedPreRaster)
      return;
    isSharedPreRaster = 1;
    if (id - exclusive_ < horizon)
      wait_fences.set(exclusive_);
    return;
  } else if (shared_.isLastAccess(id)) {
    // NOP
    return;
  }
  shared_.add(id);
  if (id - exclusive_ < horizon)
    wait_fences.set(exclusive_);
  isSharedPreRaster = 1;
  isShared = 0;
}

void
GenericAccessTracker::accessExclusivePreRaster(
    EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, bool uav, EncoderId horizon
) {
  auto last_exclusive = exclusive_;
  exclusive_ = id;

  if (last_exclusive == id + 1) {
    auto last = lastWriteFromPreRaster;
    lastWriteFromPreRaster = 1;
    if (!isShared && !isSharedPreRaster) {
      if (last)
        barrier_state.barrierPreRasterSet |= (1 << uav);
      else
        barrier_state.barrierPreRasterAfterFragmentSet |= (1 << uav);
      return;
    }
    if (isSharedPreRaster) {
      isSharedPreRaster = 0;
      barrier_state.barrierPreRasterSet |= kBarrierTypeRW;
    }
    if (isShared) {
      isShared = 0;
      barrier_state.barrierPreRasterAfterFragmentSet |= kBarrierTypeRW;
    }
    return;
  }
  if (last_exclusive == id) {
    if (!isShared && !isSharedPreRaster) {
      barrier_state.barrierPreRasterSet |= (1 << uav);
    }
    if (isSharedPreRaster) {
      isSharedPreRaster = 0;
      barrier_state.barrierPreRasterSet |= kBarrierTypeRW;
    }
    if (isShared) {
      isShared = 0;
      barrier_state.barrierPreRasterAfterFragmentSet |= kBarrierTypeRW;
    }
    return;
  }
  shared_.enumerate(id, horizon, [&](EncoderId id) { wait_fences.set(id); });
  // the legacy policy waits for a writer however old it is, which only its weak window makes harmless: past the
  // horizon the slot is another encoder's by now
  if (last_exclusive && (horizon == kLane || id - last_exclusive < horizon))
    wait_fences.set(last_exclusive);

  if (shared_.isLastAccess(id + 1) || shared_.isLastAccess(id)) {
    if (isSharedPreRaster) {
      isSharedPreRaster = 0;
      barrier_state.barrierPreRasterSet |= kBarrierTypeRW;
    }
    if (isShared) {
      isShared = 0;
      barrier_state.barrierPreRasterAfterFragmentSet |= kBarrierTypeRW;
    }
    shared_.clear();
    return;
  }
  shared_.clear();
  isShared = 0;
  isSharedPreRaster = 0;
}

void
GenericAccessTracker::accessSharedFragment(
    EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, EncoderId horizon
) {
  if (exclusive_ == id) {
    if (isShared)
      return;
    isShared = 1;
    if (isSharedPreRaster)
      return; // IMPLICIT BARRIER
    if (lastWriteFromPreRaster)
      barrier_state.barrierFragmentAfterPreRasterSet |= kBarrierTypeRW;
    else
      barrier_state.barrierSet |= kBarrierTypeRW;
    return;
  }
  if (exclusive_ == id - 1) {
    if (isShared)
      return;
    isShared = 1;
    // the pass wrote this before its rasterization and now reads it in its fragments. the legacy policy forgets the
    // read, so a writer less than 64 ids later waits for the write alone
    if (horizon != kLane)
      shared_.add(id);
    if (isSharedPreRaster)
      return; // IMPLICIT BARRIER
    barrier_state.barrierFragmentAfterPreRasterSet |= kBarrierTypeRW;
    return;
  }
  assert(exclusive_ < id - 1);
  if (shared_.isLastAccess(id))
    return;
  bool isVertexLastAccess = shared_.isLastAccess(id - 1);
  if (id - exclusive_ < horizon)
    wait_fences.set(exclusive_);
  shared_.add(id);
  isShared = 1;
  if (!isVertexLastAccess)
    isSharedPreRaster = 0;
}

void
GenericAccessTracker::accessExclusiveFragment(
    EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, bool uav, EncoderId horizon
) {
  auto last_exclusive = exclusive_;
  exclusive_ = id;
  if (last_exclusive == id) {
    auto last = lastWriteFromPreRaster;
    lastWriteFromPreRaster = 0;
    if (!isShared && !isSharedPreRaster) {
      if (last)
        barrier_state.barrierFragmentAfterPreRasterSet |= (1 << uav);
      else
        barrier_state.barrierSet |= (1 << uav);
      return;
    }
    if (isSharedPreRaster) {
      isSharedPreRaster = 0;
      barrier_state.barrierFragmentAfterPreRasterSet |= kBarrierTypeRW;
    }
    if (isShared) {
      isShared = 0;
      barrier_state.barrierSet |= kBarrierTypeRW;
    }
    return;
  }
  lastWriteFromPreRaster = 0;
  if (last_exclusive == id - 1) {
    if (!isShared && !isSharedPreRaster) {
      barrier_state.barrierFragmentAfterPreRasterSet |= (1 << uav);
      return;
    }
    if (isSharedPreRaster) {
      isSharedPreRaster = 0;
      barrier_state.barrierFragmentAfterPreRasterSet |= kBarrierTypeRW;
    }
    if (isShared) {
      isShared = 0;
      barrier_state.barrierSet |= kBarrierTypeRW;
    }
    return;
  }
  shared_.enumerate(id, horizon, [&](EncoderId id) { wait_fences.set(id); });
  // the legacy policy waits for a writer however old it is, which only its weak window makes harmless: past the
  // horizon the slot is another encoder's by now
  if (last_exclusive && (horizon == kLane || id - last_exclusive < horizon))
    wait_fences.set(last_exclusive);
  if (shared_.isLastAccess(id) || shared_.isLastAccess(id - 1)) {
    if (isSharedPreRaster) {
      isSharedPreRaster = 0;
      barrier_state.barrierFragmentAfterPreRasterSet |= kBarrierTypeRW;
    }
    if (isShared) {
      isShared = 0;
      barrier_state.barrierSet |= kBarrierTypeRW;
    }
    shared_.clear();
    return;
  }
  shared_.clear();
  isShared = 0;
  isSharedPreRaster = 0;
}

class WeakFenceMaskLTO {
public:
  constexpr WeakFenceMaskLTO() {
    int i = 0;
    for (int p = 0; p < kParity; ++p) {
      for (int l = 0; l < kLane; ++l) {
        weak_fences_lto[i++].fillGenerationBefore(p, l);
      }
    }
  }

  const FenceSet &
  operator[](EncoderId i) const {
    return weak_fences_lto[i % kParityLane];
  }

private:
  FenceSet weak_fences_lto[kParityLane];
};

constexpr auto WEAK_FENCE_MASK = WeakFenceMaskLTO();

FenceSet
FenceLocalityCheck::collectAndSimplifyWaits(FenceSet strong_fences, EncoderId id, bool implicit_pre_raster_wait) {
  return compressed_ ? collectCompressed(strong_fences, id, implicit_pre_raster_wait)
                     : collectLegacy(strong_fences, id, implicit_pre_raster_wait);
}

FenceSet
FenceLocalityCheck::collectLegacy(FenceSet strong_fences, EncoderId id, bool implicit_pre_raster_wait) {
  if (implicit_pre_raster_wait)
    strong_fences.set(id - 1);

  FenceSet full_fences(strong_fences);
  full_fences.mergeWithLaneMaskOff(WEAK_FENCE_MASK[id], strong_fences.laneMask());

  FenceSet minimal_fences;
  FenceSet accessible_fences;

  constexpr auto start_offset = kParityLane == 1 ? 0 : 1;

  for (auto offset = start_offset; offset < kParityLane; offset++) {
    EncoderId prev_encoder_id = id - offset;

    if (full_fences.test(prev_encoder_id) && !accessible_fences.testAndSet(prev_encoder_id))
      minimal_fences.set(prev_encoder_id);
    if (accessible_fences.test(prev_encoder_id))
      accessible_fences.merge(summary_[prev_encoder_id % kParityLane]);
    if (accessible_fences.contains(full_fences))
      break;
  }

  summary_[id % kParityLane] = full_fences;

  if (implicit_pre_raster_wait)
    minimal_fences.unset(id - 1);

  return minimal_fences;
}

// my DXMT fork's checkpoints, after GameSir's DXMT, which has no weak window but tracks every access. the trackers here
// drop what is past their horizon, so something must make sure it has finished.
//
// the legacy policy gives every encoder a weak window: it waits for the encoders 64 to 127 ids back that its other
// waits do not reach, which is most of the waits it gives (tests/gw2/deptrack_test.cpp counts them). here only a
// checkpoint has a window, one encoder in kCheckpointStride ids: it waits for every encoder after those the checkpoint
// before it covers, up to 64 ids back, and for that checkpoint. every other encoder waits for the latest checkpoint,
// which an encoder it waits for has mostly done already.
//
// so when an encoder C runs, every encoder up to C-126 has finished:
// - a checkpoint S covers all up to S-64: those the one before it covers have finished with it, and S waits for the
//   rest.
// - any other C is at most 62 ids after its checkpoint, which covers all up to C-126.
// - the trackers keep what is less than kCompressedHorizon, 128 ids, back, so all they drop has finished.
// a wait names an encoder less than kParityLane ids back, the last to update that fence. that suffices, whether or not
// Metal's wait covers the fence's updates before it too.
// were ids to come with gaps, a window would only be wider, and it is cut to the fences there are
FenceSet
FenceLocalityCheck::collectCompressed(FenceSet strong_fences, EncoderId id, bool implicit_pre_raster_wait) {
  assert(id >= kParityLane);
  if (!first_)
    first_ = id;

  if (implicit_pre_raster_wait)
    strong_fences.set(id - 1);

  FenceSet full_fences(strong_fences);
  if (!checkpoint_ || id - checkpoint_ >= kCheckpointStride) {
    auto end = id - kLane;
    for (auto covers = std::max({covered_ + 1, id - (kParityLane - 1), first_}); covers <= end; covers++)
      full_fences.set(covers);
    if (checkpoint_ && id - checkpoint_ < kParityLane)
      full_fences.set(checkpoint_);
    covered_ = end;
    checkpoint_ = id;
  } else {
    full_fences.set(checkpoint_);
  }

  FenceSet minimal_fences;
  FenceSet accessible_fences;

  for (EncoderId offset = 1; offset < kParityLane && id - offset >= first_; offset++) {
    auto prev_encoder_id = id - offset;

    if (full_fences.test(prev_encoder_id) && !accessible_fences.testAndSet(prev_encoder_id))
      minimal_fences.set(prev_encoder_id);
    // a summary left by the encoder that had the slot before says nothing of this one
    if (accessible_fences.test(prev_encoder_id) && summary_ids_[prev_encoder_id % kParityLane] == prev_encoder_id)
      accessible_fences.merge(summary_[prev_encoder_id % kParityLane]);
    if (accessible_fences.contains(full_fences))
      break;
  }

  summary_[id % kParityLane] = full_fences;
  summary_ids_[id % kParityLane] = id;

  if (implicit_pre_raster_wait)
    minimal_fences.unset(id - 1);

  return minimal_fences;
}

} // namespace mullion
