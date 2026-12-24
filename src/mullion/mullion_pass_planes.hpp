#pragma once

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace mullion {

// which planes of its depth-stencil view a Direct3D 11 render pass attaches, bit 0 for depth and bit 1 for stencil. an
// attached plane is loaded and stored whether a draw uses it or not, so a pass takes those its first draw uses, and
// those that let it join what is recorded before it (ArgumentEncodingContext::checkEncoderRelation): a clear folds into
// a pass that attaches the planes it clears, and two passes of the same targets merge where they attach the same planes
class PassPlanes {
public:
  // a pass's targets by identity, never dereferenced: a stale one that matches keeps a plane too many
  struct Targets {
    std::array<const void *, 8> colors{};
    uint32_t color_count = 0;
    const void *depth_stencil = nullptr;
    // the view's mips and slices
    uint64_t subresource = 0;

    bool operator==(const Targets &) const = default;
  };

  void
  Clear(const void *texture, uint64_t subresource, uint32_t planes, uint32_t available) {
    Cleared(texture, subresource, available) |= planes;
  }

  // the planes a pass attaches of the `available` ones, whose first draw uses `used`
  uint32_t
  Begin(const Targets &targets, uint32_t used, uint32_t available) {
    uint32_t planes = 0;
    if (available) {
      planes = used | std::exchange(Cleared(targets.depth_stencil, targets.subresource, available), 0);
      if (targets == last_)
        planes |= last_planes_;
      planes &= available;
      // Metal needs an attachment for the pass's samples and size
      bool colors = false;
      for (auto color : targets.colors)
        colors |= color != nullptr;
      if (!planes && !colors)
        planes = available & -available;
    }
    last_ = targets;
    last_planes_ = planes;
    return planes;
  }

  // work that no pass is likely to move past, as a copy of what the last one drew
  void
  Separate() {
    last_ = {};
    last_planes_ = 0;
  }

  // nothing recorded before can be joined, or, with `unknown`, a clear this has not seen may be: of a command list, or
  // of the context that will execute the one being recorded
  void
  Restart(bool unknown) {
    Separate();
    cleared_.clear();
    unknown_ = unknown;
  }

private:
  struct View {
    const void *texture;
    uint64_t subresource;
    uint32_t planes;
  };

  // the planes of a view whose clear no pass has attached yet
  uint32_t &
  Cleared(const void *texture, uint64_t subresource, uint32_t available) {
    for (auto &view : cleared_)
      if (view.texture == texture && view.subresource == subresource)
        return view.planes;
    cleared_.push_back({texture, subresource, unknown_ ? available : 0});
    return cleared_.back().planes;
  }

  std::vector<View> cleared_;
  Targets last_;
  uint32_t last_planes_ = 0;
  bool unknown_ = false;
};

} // namespace mullion
