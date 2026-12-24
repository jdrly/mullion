// contract: a clear that a render pass doesn't take whole stays an encoder of its own, before every pass that waits for
// it, whichever of its planes the pass took (ArgumentEncodingContext::checkEncoderRelation). the function is the
// library's, and only the bridge and what the context's constructor makes are fakes here: the linker drops the rest
#include <windows.h>
// mullion_diag.hpp's, which only a Windows compiler knows
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
DWORD GetCurrentThreadId();
#include "../../src/mullion/mullion_context.cpp"
#include <cstdio>
#include <cstdlib>

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

void
NSObject_retain(obj_handle_t) {}
void
NSObject_release(obj_handle_t) {}
bool
MTLDevice_supportsFamily(obj_handle_t, enum WMTGPUFamily) {
  return true;
}
obj_handle_t
MTLDevice_newSamplerState(obj_handle_t, struct WMTSamplerInfo *) {
  return 0;
}
obj_handle_t
MTLDevice_newFence(obj_handle_t) {
  return 0;
}
void
WMTDiagTimeCalls() {}

namespace mullion {

std::string
env::getEnvVar(const char *) {
  return {};
}
const trace::Mask &
trace::Get() {
  static const Mask none;
  return none;
}
void
Counter::decRef() {}
void
Sampler::decRef() {}
void
Texture::decRef() {}

InternalCommandLibrary::InternalCommandLibrary(WMT::Device) {}
WMT::Reference<WMT::ComputePipelineState>
InternalCommandLibrary::ComputePipeline(const std::string &) {
  return {};
}
EmulatedCommandContext::EmulatedCommandContext(WMT::Device, InternalCommandLibrary &, ArgumentEncodingContext &ctx) :
    ctx(ctx) {}
DepthStencilBlitContext::DepthStencilBlitContext(
    WMT::Device device, InternalCommandLibrary &, ArgumentEncodingContext &ctx
) :
    ctx_(ctx),
    device_(device) {}
MTLFXMVScaleContext::MTLFXMVScaleContext(WMT::Device device, InternalCommandLibrary &, ArgumentEncodingContext &ctx) :
    ctx_(ctx),
    device_(device) {}
TileBarrierContext::TileBarrierContext(WMT::Device device, InternalCommandLibrary &, ArgumentEncodingContext &ctx) :
    ctx_(ctx),
    device_(device) {}

BufferAllocation::BufferAllocation(
    WMT::Reference<WMT::Buffer> &&, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags
) :
    info_(info),
    flags_(flags),
    mappedMemory_(info_.memory.get_accessible_or_null()),
    suballocation_size_(info_.length) {}
void
BufferAllocation::free() {
  delete this;
}
Rc<BufferAllocation>
Buffer::allocate(Flags<BufferAllocationFlag> flags, uint32_t, std::shared_ptr<void>) {
  std::shared_ptr<void> memory(std::malloc(length_), std::free);
  WMTBufferInfo info{};
  info.length = length_;
  info.memory.set(memory.get());
  Rc<BufferAllocation> allocation = new BufferAllocation({}, info, flags);
  allocation->memory_ = std::move(memory);
  return allocation;
}
Rc<BufferAllocation>
Buffer::rename(Rc<BufferAllocation> &&allocation) {
  return std::exchange(current_, std::move(allocation));
}
void
Buffer::incRef() {
  refcount_++;
}
void
Buffer::decRef() {
  if (--refcount_ == 0)
    delete this;
}

TextureView::TextureView(TextureAllocation *allocation) : gpuResourceID(0), allocation(allocation) {}
void
TextureView::incRef() {
  refcount_++;
}
void
TextureView::decRef() {
  if (--refcount_ == 0)
    delete this;
}

// the function is private, and an explicit instantiation may name it
MULLION_ENCODER_LIST_OP Relation(ArgumentEncodingContext &ctx, EncoderData *former, EncoderData *latter);
template <auto Function> struct Reach {
  friend MULLION_ENCODER_LIST_OP
  Relation(ArgumentEncodingContext &ctx, EncoderData *former, EncoderData *latter) {
    return (ctx.*Function)(former, latter);
  }
};
template struct Reach<&ArgumentEncodingContext::checkEncoderRelation>;

} // namespace mullion

using namespace mullion;

static constexpr unsigned kDepth = 1, kStencil = 2, kBoth = 3;
static constexpr auto kSwap = MULLION_ENCODER_LIST_OP_SWAP;
static constexpr auto kSynchronize = MULLION_ENCODER_LIST_OP_SYNCHRONIZE;

// the queue's constructor starts its threads, and a relation only counts in its statistics, which begin as zeros
alignas(CommandQueue) static std::byte queue_storage[sizeof(CommandQueue)];
// compared by address only
alignas(TextureAllocation) static std::byte allocations[3][sizeof(TextureAllocation)];

// a texture with one view of it, and the tracker its passes' waits come from
struct Target {
  TextureViewRef view;
  GenericAccessTracker tracker;

  Target(int index) : view(new TextureView(reinterpret_cast<TextureAllocation *>(allocations[index]))) {}
};

// a context and a list of its encoders, whose waits are found as ArgumentEncodingContext::access and endPass find them
struct Frame {
  InternalCommandLibrary library{{}};
  ArgumentEncodingContext ctx{reinterpret_cast<CommandQueue &>(queue_storage), {}, {}, library};
  FenceLocalityCheck locality;
  Target color{0}, other_color{1}, depth{2};
  std::vector<ClearEncoderData *> clears;
  std::vector<RenderEncoderData *> passes;

  Frame() {
    ctx.$$setEncodingContext(1, 0);
  }

  ~Frame() {
    for (auto clear : clears)
      if (clear->type != EncoderType::Null)
        clear->~ClearEncoderData();
    for (auto pass : passes)
      if (pass->type != EncoderType::Null)
        pass->~RenderEncoderData();
  }

  ClearEncoderData *
  Clear(Target &target, unsigned planes, unsigned layers = 0) {
    auto clear = clears.emplace_back(ctx.allocate<ClearEncoderData>());
    clear->type = EncoderType::Clear;
    clear->id = ctx.nextEncoderId();
    clear->fence_update = {clear->id};
    clear->clear_dsv = planes;
    if (planes)
      clear->depth_stencil = {0.25f, 7};
    else
      clear->color = {0.5, 0.5, 0.5, 1}, clear->format = WMTPixelFormatRGBA8Unorm;
    clear->attachment = target.view;
    clear->array_length = layers;
    target.tracker.accessExclusive(clear->id, clear->fence_wait, clear->barrier_state, false);
    clear->fence_wait = locality.collectAndSimplifyWaits(clear->fence_wait, clear->id);
    return clear;
  }

  // a pass of `target` and the depth-stencil's `planes`, of which it writes those not `readonly`
  RenderEncoderData *
  Render(Target &target, unsigned planes, unsigned layers = 0, unsigned readonly = 0) {
    auto pass = passes.emplace_back(ctx.allocate<RenderEncoderData>());
    pass->type = EncoderType::Render;
    pass->encoder_id_vertex = ctx.nextEncoderId();
    pass->fence_update_vertex = {pass->encoder_id_vertex};
    pass->id = ctx.nextEncoderId();
    pass->fence_update = {pass->id};
    pass->cmd_head.type = WMTRenderCommandNop;
    pass->cmd_head.next.set(0);
    pass->cmd_tail = reinterpret_cast<wmtcmd_base *>(&pass->cmd_head);
    pass->dsv_planar_flags = planes;
    pass->dsv_readonly_flags = readonly;
    pass->render_target_array_length = layers;
    pass->render_target_count = 1;
    auto &attachment = pass->colors[0];
    attachment.attachment = target.view;
    attachment.load_action = WMTLoadActionLoad;
    attachment.store_action = WMTStoreActionStore;
    // read as a clear, the pass has this green for its texture view and this alpha for its layers and depth plane: the
    // game crashed on such a color
    attachment.clear_color = {0, 0.4745, 0, 0};
    pass->tile_barrier_pso_key.color_formats[0] = WMTPixelFormatRGBA8Unorm;
    Access(pass, target, true);
    if (planes & kDepth) {
      pass->depth.attachment = depth.view;
      pass->depth.load_action = WMTLoadActionLoad;
      pass->depth.store_action = WMTStoreActionStore;
      Access(pass, depth, !(readonly & kDepth));
    }
    if (planes & kStencil) {
      pass->stencil.attachment = depth.view;
      pass->stencil.load_action = WMTLoadActionLoad;
      pass->stencil.store_action = WMTStoreActionStore;
      Access(pass, depth, !(readonly & kStencil));
    }
    pass->fence_wait_vertex = locality.collectAndSimplifyWaits(pass->fence_wait_vertex, pass->encoder_id_vertex);
    pass->fence_wait = locality.collectAndSimplifyWaits(pass->fence_wait, pass->id, true);
    return pass;
  }

  static void
  Access(RenderEncoderData *pass, Target &target, bool write) {
    target.tracker.accessSharedFragment(pass->id, pass->fence_wait, pass->barrier_state);
    if (write)
      target.tracker.accessExclusiveFragment(pass->id, pass->fence_wait, pass->barrier_state, false);
  }

  MULLION_ENCODER_LIST_OP
  Relate(EncoderData *former, EncoderData *latter) {
    return Relation(ctx, former, latter);
  }
};

int
main() {
  for (unsigned plane : {kDepth, kStencil}) {
    {
      // a pass that writes one plane takes that plane's clear and leaves the other's before it. what reads the planes
      // later comes after the pass
      Frame frame;
      auto clear = frame.Clear(frame.depth, kBoth);
      auto pass = frame.Render(frame.color, plane);
      auto reader = frame.Render(frame.other_color, plane, 0, plane);
      EXPECT(frame.Relate(clear, pass) == kSynchronize);
      EXPECT(clear->type == EncoderType::Clear && clear->clear_dsv == (kBoth & ~plane) && clear->attachment);
      if (plane == kDepth) {
        EXPECT(pass->depth.load_action == WMTLoadActionClear && pass->depth.clear_depth == 0.25f);
      } else {
        EXPECT(pass->stencil.load_action == WMTLoadActionClear && pass->stencil.clear_stencil == 7);
      }
      EXPECT(pass->fence_wait.test(clear->id));
      EXPECT(frame.Relate(pass, reader) == kSynchronize);
    }
    {
      // one that only reads it takes nothing: a later reader waits for the clear alone
      Frame frame;
      auto clear = frame.Clear(frame.depth, kBoth);
      auto pass = frame.Render(frame.color, plane, 0, plane);
      auto reader = frame.Render(frame.other_color, plane, 0, plane);
      EXPECT(frame.Relate(clear, pass) == kSynchronize);
      EXPECT(clear->type == EncoderType::Clear && clear->clear_dsv == kBoth);
      EXPECT((plane == kDepth ? pass->depth.load_action : pass->stencil.load_action) == WMTLoadActionLoad);
      EXPECT(reader->fence_wait.test(clear->id) && frame.Relate(pass, reader) == kSwap);
    }
  }
  for (unsigned readonly : {0u, kDepth, kStencil, kBoth}) {
    // a pass with both planes takes all of it, and what waited for the clear waits for the pass
    Frame frame;
    auto clear = frame.Clear(frame.depth, kBoth);
    auto id = clear->id;
    auto pass = frame.Render(frame.color, kBoth, 0, readonly);
    auto reader = frame.Render(frame.other_color, kBoth, 0, kBoth);
    EXPECT(frame.Relate(clear, pass) == kSynchronize);
    EXPECT(clear->type == EncoderType::Null);
    EXPECT(pass->depth.load_action == WMTLoadActionClear && pass->depth.clear_depth == 0.25f);
    EXPECT(pass->stencil.load_action == WMTLoadActionClear && pass->stencil.clear_stencil == 7);
    EXPECT(!pass->fence_wait.test(id) && pass->fence_update.test(id));
    EXPECT(frame.Relate(pass, reader) == kSynchronize);
  }
  {
    // of another layer count, none of it, and the pass still comes after
    Frame frame;
    auto clear = frame.Clear(frame.depth, kBoth, 0);
    auto pass = frame.Render(frame.color, kBoth, 6);
    EXPECT(frame.Relate(clear, pass) == kSynchronize);
    EXPECT(clear->type == EncoderType::Clear && clear->clear_dsv == kBoth);
    EXPECT(pass->depth.load_action == WMTLoadActionLoad && pass->stencil.load_action == WMTLoadActionLoad);
    auto color_clear = frame.Clear(frame.other_color, 0, 0);
    auto color_pass = frame.Render(frame.other_color, 0, 6);
    EXPECT(frame.Relate(color_clear, color_pass) == kSynchronize);
    EXPECT(color_clear->type == EncoderType::Clear && color_pass->colors[0].load_action == WMTLoadActionLoad);
  }
  {
    // a clear moves past the passes of other targets, whatever their layers, to the one that takes it
    Frame frame;
    auto depth_clear = frame.Clear(frame.depth, kBoth);
    auto color_clear = frame.Clear(frame.color, 0);
    auto other = frame.Render(frame.other_color, 0);
    auto layered = frame.Render(frame.other_color, 0, 6);
    auto pass = frame.Render(frame.color, kBoth);
    for (EncoderData *clear : {static_cast<EncoderData *>(depth_clear), static_cast<EncoderData *>(color_clear)}) {
      EXPECT(frame.Relate(clear, other) == kSwap);
      EXPECT(frame.Relate(clear, layered) == kSwap);
      EXPECT(clear->type == EncoderType::Clear);
      EXPECT(frame.Relate(clear, pass) == kSynchronize);
      EXPECT(clear->type == EncoderType::Null);
    }
    EXPECT(other->colors[0].load_action == WMTLoadActionLoad && layered->colors[0].load_action == WMTLoadActionLoad);
    EXPECT(pass->colors[0].load_action == WMTLoadActionClear && pass->colors[0].clear_color.r == 0.5);
    EXPECT(pass->depth.load_action == WMTLoadActionClear && pass->stencil.load_action == WMTLoadActionClear);
  }
  {
    // a clear of one plane replaces that plane of the clear before it, which stays before it for the other
    Frame frame;
    auto both = frame.Clear(frame.depth, kBoth);
    auto stencil = frame.Clear(frame.depth, kStencil);
    EXPECT(frame.Relate(both, stencil) == kSynchronize);
    EXPECT(both->type == EncoderType::Clear && both->clear_dsv == kDepth && stencil->clear_dsv == kStencil);
    auto depth = frame.Clear(frame.depth, kDepth);
    EXPECT(frame.Relate(both, depth) == kSynchronize);
    EXPECT(both->type == EncoderType::Null && depth->clear_dsv == kDepth);
  }
}
