#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

// which planes of a depth stencil target a render pass has no use for. nothing here knows Windows or Metal, so
// tests/gw2 builds it alone
namespace mullion::ds {

// DepthStencilPlanarFlags' bits, D3D11_CLEAR_FLAG's and D3D11_DSV_FLAG's
constexpr uint32_t kDepth = 1, kStencil = 2, kPlanes = kDepth | kStencil;

struct Switches {
  // MULLION_ELIDE_UNUSED_DS and MULLION_ELIDE_UNUSED_STENCIL
  bool depth_stencil = false, stencil = false;
  explicit operator bool() const {
    return depth_stencil || stencil;
  }
};

// D3D11_COMPARISON_ALWAYS, D3D11_STENCIL_OP_KEEP and D3D11_DEPTH_WRITE_MASK_ZERO
constexpr int kCompareAlways = 8, kStencilKeep = 1, kDepthWriteZero = 0;

template <typename Face>
constexpr bool
UsesStencil(const Face &face, bool writes) {
  return int(face.StencilFunc) != kCompareAlways ||
         (writes && (int(face.StencilFailOp) != kStencilKeep || int(face.StencilDepthFailOp) != kStencilKeep ||
                     int(face.StencilPassOp) != kStencilKeep));
}

// the planes a D3D11_DEPTH_STENCIL_DESC tests or writes. a plane it leaves out rejects no sample and keeps its values
template <typename Desc>
constexpr uint32_t
PlanesUsed(const Desc &desc) {
  uint32_t planes = 0;
  if (desc.DepthEnable && (int(desc.DepthFunc) != kCompareAlways || int(desc.DepthWriteMask) != kDepthWriteZero))
    planes |= kDepth;
  if (desc.StencilEnable && (UsesStencil(desc.FrontFace, desc.StencilWriteMask != 0) ||
                             UsesStencil(desc.BackFace, desc.StencilWriteMask != 0)))
    planes |= kStencil;
  return planes;
}

enum class FormatView {
  // made without Metal's format view, which no view of the texture needs
  None,
  // made without it, for the texture to move to an allocation with it at its first stencil view
  // (Texture::deferFormatView)
  Deferred,
  // made with it, which costs the texture its lossless compression
  Always,
};

// whether a depth texture takes Metal's format view. its depth views only swizzle its own format, but the X32_Stencil8
// view that reads the stencil casts it. `compress` (MULLION_DEPTH_COMPRESS) leaves it out of a depth target whose
// maker `can_move` the texture, one no other process or API makes views of
constexpr FormatView
FormatViewOf(bool compress, uint32_t planes, bool typeless, bool depth_stencil_target, bool can_move) {
  if (!(planes & kStencil) && !(planes && typeless))
    return FormatView::None;
  if (!compress || !depth_stencil_target || !can_move)
    return FormatView::Always;
  return planes & kStencil ? FormatView::Deferred : FormatView::None;
}

// a clear of the whole texture takes another allocation of its pool, unless it moved out of the pool
constexpr bool
RenamesOnClear(bool defers, bool has_format_view) {
  return !defers || !has_format_view;
}

// held while a clear renames such a texture, on the encoding thread, and while a stencil view makes the allocation it
// moves to, on any other, from the one it has then
inline std::mutex format_view_mutex;

struct Attachment {
  const void *texture = nullptr;
  uint64_t view = 0;
  uint32_t depth_plane = 0;
  bool operator==(const Attachment &) const = default;
};

// what two render passes share for Metal to run them as one
struct Signature {
  std::array<Attachment, 8> colors{};
  Attachment depth_stencil{};
  uint32_t color_count = 0, array_length = 0, dsv_readonly = 0;
  bool operator==(const Signature &) const = default;
};

struct Target {
  // the planes the view has, and of those the read-only ones
  uint32_t planes = 0, readonly = 0;
  bool has_color = false;
  // one Depth32Float_Stencil8 texture holds both planes
  bool combined = false;
};

// Metal objects to put in place of others
class HandleMap {
public:
  void
  Add(uint64_t from, uint64_t to) {
    pairs_.emplace_back(from, to);
  }

  std::optional<uint64_t>
  Find(uint64_t from) {
    if (last_ < pairs_.size() && pairs_[last_].first == from)
      return pairs_[last_].second;
    for (size_t i = 0; i < pairs_.size(); i++)
      if (pairs_[i].first == from)
        return pairs_[last_ = i].second;
    return {};
  }

private:
  std::vector<std::pair<uint64_t, uint64_t>> pairs_;
  size_t last_ = 0;
};

// puts a pass's pipelines and depth stencil states in place, all of them or none: a pass that sets one the maps do not
// know (a tile barrier's) keeps its attachments. `each(visit)` calls visit(is_pipeline, handle) for every one set
template <typename Each>
bool
ReplaceHandles(HandleMap &pipelines, HandleMap &states, Each &&each) {
  bool known = true;
  each([&](bool pipeline, uint64_t &handle) { known = known && (pipeline ? pipelines : states).Find(handle); });
  if (known)
    each([&](bool pipeline, uint64_t &handle) { handle = *(pipeline ? pipelines : states).Find(handle); });
  return known;
}

// render passes of one chunk in a row with the same targets. Metal may run them as one, so what they leave out is
// decided for all of them. the recording thread writes it until the chunk is committed, then the encoding thread has it
template <typename Pipeline, typename State>
struct PassGroup {
  static constexpr size_t kMaxObjects = 128;

  struct Decision {
    uint32_t omitted = 0;
    HandleMap pipelines, states;
  };

  Signature signature;
  Target target;
  uint64_t seq = 0;
  uint32_t passes = 1;
  // the planes a draw tests or writes, the ones a clear before the passes fills (Metal clears them as the pass begins),
  // and the ones a clear after them fills before anything can read them
  uint32_t used = 0, cleared = 0, dead = 0;
  std::vector<Pipeline *> pipelines;
  std::vector<State *> states;
  std::optional<Decision> decision;

  uint32_t
  Omits(Switches switches) const {
    uint32_t unused = target.planes & ~(used | cleared);
    if (switches.depth_stencil && target.has_color && target.planes && unused == target.planes)
      return target.planes;
    if (switches.stencil && target.combined && target.planes == kPlanes && (unused & kStencil))
      return kStencil;
    return 0;
  }

  // the attached planes whose contents neither the pass nor anything after it sees
  uint32_t
  Discards(Switches switches) const {
    if (passes != 1 || target.readonly)
      return 0;
    uint32_t allowed = switches.depth_stencil ? kPlanes : switches.stencil ? kStencil : 0;
    return target.planes & dead & allowed & ~(used | cleared);
  }

  void
  UseAll() {
    used = kPlanes;
  }

  void
  Add(Switches switches, Pipeline *pipeline, State *state) {
    if (!Omits(switches))
      return;
    AddOnce(pipelines, pipeline);
    AddOnce(states, state);
  }

private:
  template <typename T>
  void
  AddOnce(std::vector<T *> &objects, T *object) {
    if (!object || (!objects.empty() && objects.back() == object))
      return;
    for (auto known : objects)
      if (known == object)
        return;
    if (objects.size() == kMaxObjects)
      UseAll();
    else
      objects.push_back(object);
  }
};

// follows the render passes and clears as they are recorded. what a clear drops is proven by the order of the commands
// alone, never by an application's discard: the clear comes right after the pass, on the same view, in the same chunk
template <typename Group>
class PassTracker {
public:
  Group *
  Open() const {
    return open_.get();
  }

  void
  Begin(const Signature &signature, const Target &target, uint64_t seq) {
    ended_ = nullptr;
    if (last_ && last_->seq == seq && last_->signature == signature) {
      last_->passes++;
      open_ = last_;
      return;
    }
    open_ = std::make_shared<Group>();
    open_->signature = signature;
    open_->target = target;
    open_->seq = seq;
    if (cleared_texture_ == signature.depth_stencil.texture && cleared_seq_ == seq)
      open_->cleared = std::exchange(cleared_planes_, 0);
    last_ = open_;
  }

  // the group of the pass that ends, for the encoding thread to end it with
  std::shared_ptr<Group>
  End() {
    ended_ = std::exchange(open_, nullptr);
    return ended_;
  }

  // something else is recorded, which may read the targets
  void
  Interrupt() {
    ended_ = nullptr;
  }

  void
  Clear(const void *texture, uint64_t view, uint32_t planes, uint64_t seq) {
    if (ended_ && ended_->seq == seq && ended_->signature.depth_stencil.texture == texture &&
        ended_->signature.depth_stencil.view == view)
      ended_->dead |= planes;
    if (last_ && last_->signature.depth_stencil.texture == texture)
      last_ = nullptr;
    if (cleared_texture_ != texture || cleared_seq_ != seq)
      cleared_planes_ = 0;
    cleared_texture_ = texture;
    cleared_seq_ = seq;
    cleared_planes_ |= planes;
  }

private:
  std::shared_ptr<Group> open_, ended_, last_;
  const void *cleared_texture_ = nullptr;
  uint64_t cleared_seq_ = 0;
  uint32_t cleared_planes_ = 0;
};

enum class Variant { NoDepthStencil, NoStencil };

// a pipeline's variants without a depth stencil attachment or a stencil one, found without a lock. threads that miss
// one at once each ask the device's cache, which makes one pipeline of a description, so both store the same
template <typename Pipeline>
class VariantSlots {
public:
  template <typename Create>
  Pipeline *
  Get(Variant variant, Create &&create) {
    auto &slot = slots_[size_t(variant)];
    if (auto pipeline = slot.load(std::memory_order_acquire))
      return pipeline;
    Pipeline *pipeline = create();
    if (pipeline)
      slot.store(pipeline, std::memory_order_release);
    return pipeline;
  }

private:
  std::array<std::atomic<Pipeline *>, 2> slots_{};
};

} // namespace mullion::ds
