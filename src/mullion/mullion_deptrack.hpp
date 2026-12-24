#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include "util_bit.hpp"
#include "winemetal.h"

namespace mullion {

namespace ResourceAccess {
constexpr int Read = 1 << 0;
constexpr int Write = 1 << 1;
constexpr int ReadWrite = Read | Write;
constexpr int UAV = 1 << 2;
constexpr int All = ReadWrite | UAV;
}; // namespace ResourceAccess

constexpr auto kLog2Lane = 6ull;
constexpr auto kLane = 1 << kLog2Lane;
constexpr auto kLaneMask = kLane - 1;
constexpr auto kAllLaneMask = ~0ull >> (64 /* uint64_t */ - kLane);
constexpr auto kParity = 4; // can also use 3, although power of 2 is nice
constexpr auto kParityLane = kParity * kLane;

// how far back a tracker keeps a dependency under MULLION_DEPENDENCY_COMPRESSION=1, where the legacy policy keeps kLane
// ids; what is older the checkpoints cover (FenceLocalityCheck::collectCompressed). a checkpoint comes every
// kCheckpointStride ids at least
constexpr auto kCompressedHorizon = 2 * kLane;
constexpr auto kCheckpointStride = kLane - 1;

static_assert(kCompressedHorizon < kParityLane);
static_assert(kLog2Lane <= 6);
static_assert(kLane > 1);

using LaneStorage = uint64_t;
using EncoderId = uint64_t;

constexpr auto
PARITY(EncoderId id) {
  return (id >> kLog2Lane) % kParity;
}

constexpr auto
LANE(EncoderId id) {
  return id & kLaneMask;
}

class FenceSet {
public:
  constexpr FenceSet() {
    for (int i = 0; i < kParity; i++) {
      storage_[i] = 0;
    }
  }

  constexpr FenceSet(EncoderId id) {
    for (int i = 0; i < kParity; i++) {
      storage_[i] = 0;
    }
    set(id);
  }

  FenceSet(const FenceSet &copy) {
    memcpy(&storage_, &copy.storage_, sizeof(storage_));
  }

  FenceSet &
  operator=(const mullion::FenceSet &copy) {
    memcpy(&storage_, &copy.storage_, sizeof(storage_));
    return *this;
  }

  ~FenceSet() = default;

  constexpr void
  set(EncoderId id) {
    storage_[PARITY(id)] |= (1ull << LANE(id));
  }

  constexpr void
  unset(EncoderId id) {
    storage_[PARITY(id)] &= (kAllLaneMask & ~(1ull << LANE(id)));
  }

  constexpr void
  fillGenerationBefore(int parity, int lane) {
    const int idx = (parity + kParity + (kParity - 1)) * kLane + lane;
    for (int offset = 0; offset < kLane; ++offset) {
      set(idx - offset);
    }
  }

  constexpr bool
  test(EncoderId id) const {
    return storage_[PARITY(id)] & (1ull << LANE(id));
  }

  constexpr bool
  testAndSet(EncoderId id) {
    auto P = PARITY(id);
    auto LM = 1ull << LANE(id);
    if (storage_[P] & LM)
      return true;
    storage_[P] |= LM;
    return false;
  }

  constexpr bool
  intersectedWith(const FenceSet &set) const {
    for (int i = 0; i < kParity; i++) {
      if (storage_[i] & set.storage_[i])
        return true;
    }
    return false;
  }

  constexpr bool
  contains(const FenceSet &set) const {
    for (int i = 0; i < kParity; i++) {
      if ((storage_[i] & set.storage_[i]) != set.storage_[i])
        return false;
    }
    return true;
  }

  FenceSet &
  merge(const FenceSet &set) {
    for (int i = 0; i < kParity; i++) {
      storage_[i] |= set.storage_[i];
    }
    return *this;
  }

  FenceSet
  unionOf(const FenceSet &set) const {
    FenceSet ret{};
    for (int i = 0; i < kParity; i++) {
      ret.storage_[i] = storage_[i] | set.storage_[i];
    }
    return ret;
  }

  FenceSet &
  subtract(const FenceSet &set) {
    for (int i = 0; i < kParity; i++) {
      storage_[i] &= (kAllLaneMask & ~set.storage_[i]);
    }
    return *this;
  }

  FenceSet &
  mergeWithLaneMaskOff(const FenceSet &set, const LaneStorage &mask) {
    for (int i = 0; i < kParity; i++) {
      storage_[i] |= (set.storage_[i] & (kAllLaneMask & ~mask));
    }
    return *this;
  }

  LaneStorage
  laneMask() const {
    LaneStorage ret = 0;
    for (int i = 0; i < kParity; i++) {
      ret |= storage_[i];
    }
    return ret;
  }

  bool
  empty() const {
    return laneMask() == 0;
  }

  uint32_t
  count() const {
    uint32_t ret = 0;
    for (int i = 0; i < kParity; i++)
      ret += __builtin_popcountll(storage_[i]);
    return ret;
  }

  template <typename Fn>
  void
  forEach(Fn &&fn) {
    for (int P = 0; P < kParity; P++) {
      auto lanes = storage_[P];
      while (lanes) {
        auto lane = bit::tzcnt(lanes);
        fn(P * kLane + lane);
        lanes &= ~(1ull << lane);
      }
    }
  }

  template <typename Fn, typename FnPrior>
  void
  forEach(const FenceSet &prior, FnPrior &&fnPrior, Fn &&fn) {
    for (int P = 0; P < kParity; P++) {
      auto lanes = storage_[P];
      auto lanes_prior = prior.storage_[P];
      while (auto lanes_combine = lanes | lanes_prior) {
        auto lane = bit::tzcnt(lanes_combine);
        if (lanes_prior & (1ull << lane))
          fnPrior(P * kLane + lane);
        else
          fn(P * kLane + lane);
        lanes &= ~(1ull << lane);
        lanes_prior &= ~(1ull << lane);
      }
    }
  }

private:
  LaneStorage storage_[kParity];
};

template <size_t Sz = kLane, size_t Forward = 1> class TrackingSet {
public:
  TrackingSet() {
    cursor = 0;
    clear();
  };

  bool
  add(EncoderId id) {
    assert(storage_[cursor] <= id);
    if (storage_[cursor] == id)
      return false;
    {
      cursor++;
      cursor = cursor % Sz;
    }
    storage_[cursor] = id;
    return true;
  };

  bool
  isLastAccess(EncoderId id) {
    return storage_[cursor] == id;
  }

  void
  clear() {
    storage_[cursor] = 0;
  };

  // the accesses less than `horizon` ids before `id_before`. a horizon past Sz can hold more of them than the ring
  // does: where the ring is full of them, every id between the horizon and the oldest one it has is given too, as each
  // may have been an access that a later one took the place of. but none below kParityLane, which no encoder has
  template <typename Fn>
  size_t
  enumerate(EncoderId id_before, EncoderId horizon, Fn &&fn) {
    size_t count = 0;
    EncoderId oldest = id_before;
    assert(id_before > Sz && id_before > horizon);
    for (size_t i = 0; i < Sz; i++) {
      auto c = storage_[(cursor + Sz - i) % Sz];
      if (c >= id_before) {
        assert(c - id_before <= Forward);
        continue;
      }
      if (c > (id_before - horizon)) {
        fn(c);
        oldest = c;
        count++;
        continue;
      }
      return count;
    }
    if (horizon > Sz) {
      for (auto c = std::max(id_before - horizon + 1, EncoderId(kParityLane)); c < oldest; c++, count++)
        fn(c);
    }
    return count;
  }

private:
  EncoderId storage_[Sz + Forward];
  uint32_t cursor;
};

constexpr auto kBarrierTypeRW = 1 << 0;
constexpr auto kBarrierTypeWaW = 1 << 1;

struct EncoderBarrierState {
  uint64_t barrierSet                       : 2 = 0;
  uint64_t barrierPreRasterSet              : 2 = 0;
  uint64_t barrierFragmentAfterPreRasterSet : 2 = 0;
  uint64_t barrierPreRasterAfterFragmentSet : 2 = 0;
  uint64_t reserved                         : 56;
};

// `horizon` is the context's (FenceLocalityCheck::horizon): kLane, or kCompressedHorizon
class GenericAccessTracker {
public:
  void accessShared(
      EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, EncoderId horizon = kLane
  );
  void accessExclusive(
      EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, bool uav, EncoderId horizon = kLane
  );

  void accessSharedPreRaster(
      EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, EncoderId horizon = kLane
  );
  void accessExclusivePreRaster(
      EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, bool uav, EncoderId horizon = kLane
  );
  void accessSharedFragment(
      EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, EncoderId horizon = kLane
  );
  void accessExclusiveFragment(
      EncoderId id, FenceSet &wait_fences, EncoderBarrierState &barrier_state, bool uav, EncoderId horizon = kLane
  );

private:
  /**
   * Previous shared access
   */
  TrackingSet<> shared_;
  /**
   * Last exclusive access
   */
  EncoderId exclusive_{};
  uint64_t isShared               : 1 = 0;
  uint64_t isSharedPreRaster      : 1 = 0;
  uint64_t lastWriteFromPreRaster : 1 = 0;
};

class FenceLocalityCheck {
public:
  FenceSet collectAndSimplifyWaits(FenceSet strong_fences, EncoderId id, bool implicit_pre_raster_wait = false);

  // MULLION_DEPENDENCY_COMPRESSION=1. chosen before the first encoder and never changed after it
  void
  setCompressed(bool compressed) {
    compressed_ = compressed;
  }

  bool
  compressed() const {
    return compressed_;
  }

  EncoderId
  horizon() const {
    return compressed_ ? kCompressedHorizon : kLane;
  }

private:
  FenceSet collectLegacy(FenceSet strong_fences, EncoderId id, bool implicit_pre_raster_wait);
  FenceSet collectCompressed(FenceSet strong_fences, EncoderId id, bool implicit_pre_raster_wait);

  std::array<FenceSet, kParityLane> summary_;

  bool compressed_ = false;
  // of the compressed policy: the encoder each summary is of, the first encoder, the latest checkpoint, and the encoder
  // up to which all have finished once that checkpoint has
  std::array<EncoderId, kParityLane> summary_ids_{};
  EncoderId first_ = 0;
  EncoderId checkpoint_ = 0;
  EncoderId covered_ = 0;
};

// the fences an encoder waits for or updates: a render pass does so once for each of its two stages' sets together
inline uint32_t
EmittedFences(const FenceSet &set, const FenceSet *vertex_set = nullptr) {
  return vertex_set ? set.unionOf(*vertex_set).count() : set.count();
}

// a clear becomes the load action of the render pass after it, whose fences these three are. the pass then updates the
// clear's fence, so no stage of it may wait for that: a pre-raster stage that did, which it does for the latest
// checkpoint, waits for what the clear waited for instead
inline void
FoldClearFences(
    const FenceSet &clear_wait, const FenceSet &clear_update, FenceSet &wait, FenceSet &wait_vertex, FenceSet &update
) {
  if (wait_vertex.intersectedWith(clear_update)) {
    wait_vertex.merge(clear_wait);
    wait_vertex.subtract(clear_update);
  }
  wait.merge(clear_wait);
  wait.subtract(clear_update);
  update.merge(clear_update);
}

constexpr WMTRenderStages kAllRenderStages = WMTRenderStages(
    WMTRenderStageVertex | WMTRenderStageFragment | WMTRenderStageTile | WMTRenderStageObject | WMTRenderStageMesh
);

// the stages a render pass waits before and updates after, for a fence `stages` need. MULLION_RENDER_FENCE_ALL_STAGES=1
// widens each to the whole pass: it holds back no stage alone and lets none go early. that took the hangs from Metal 4
// on my DXMT fork (its ADR 0025), where the narrow stages left passes unordered
class RenderFenceStages {
public:
  constexpr RenderFenceStages(bool all = false) : all_(all) {}

  constexpr WMTRenderStages
  operator()(WMTRenderStages stages) const {
    return all_ ? kAllRenderStages : stages;
  }

  constexpr bool
  all() const {
    return all_;
  }

private:
  bool all_;
};

} // namespace mullion
