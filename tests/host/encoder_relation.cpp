// contract: a clear that a render pass doesn't take whole stays an encoder of its own, before every pass that waits for
// it, whichever of its planes the pass took (ArgumentEncodingContext::checkEncoderRelation); and an encoder's commands
// go to Metal in one call: its waits, its bindings, its marshals, what the pass recorded and its updates, in that order
// (ArgumentEncodingContext::flushCommands); and a MetalFX scaler comes between the passes that order it, in a command
// buffer of its own kind: on a Metal 4 queue only a Metal 3 one is handed to Metal 3; and a present is committed by
// itself, after the work before it, and passes its fences on whether it has a drawable or not, so that a pass which
// overwrites what it reads comes after it. the functions are the library's, and only the bridge and what they and the
// context's constructor call are fakes here: the linker drops the rest
#include <windows.h>
// mullion_diag.hpp's, which only a Windows compiler knows
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
DWORD GetCurrentThreadId();
#include "../../src/mullion/mullion_context.cpp"
#include "mullion_heartbeat.hpp"
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <sstream>
#include <string>

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

static constexpr obj_handle_t kFences = 1000;
// a scaler's, and its fence
static constexpr obj_handle_t kScaler = 50, kScalerFence = 51, kMetal3Buffer = 60, kDrawable = 70;
// what the queues get in order: "[" and "]" around an encoder's commands, each command buffer's commit, the events and
// the scaler with its fence
static std::string events;
static bool metal3_buffers = false;
// what the presenter does with a frame: draws it to a drawable, gets none, or draws it for a window without a layer
enum class Shows { Drawable, Nothing, Window };
static Shows shows;

void
NSObject_retain(obj_handle_t) {}
void
NSObject_release(obj_handle_t) {}
static WMTGPUFamily newest_apple = WMTGPUFamilyApple10;
bool
MTLDevice_supportsFamily(obj_handle_t, enum WMTGPUFamily family) {
  return family <= newest_apple || family == WMTGPUFamilyMetal4;
}
obj_handle_t
MTLDevice_newSamplerState(obj_handle_t, struct WMTSamplerInfo *) {
  return 0;
}
obj_handle_t
MTLDevice_newFence(obj_handle_t device) {
  // the context's, whose device is null here: their handles follow their index in its pool
  static obj_handle_t fences = 0;
  return device ? 1 : kFences + fences++ % mullion::kParityLane;
}
void
WMTDiagTimeCalls() {}
obj_handle_t
NSString_string(const char *, enum WMTStringEncoding) {
  return 0;
}

// an encoder and the calls that gave it commands, each command by what the order is about
struct Encoder {
  struct Call {
    unsigned stream;
    const wmtcmd_base *head;
    std::string commands;
  };
  bool metal4;
  std::vector<Call> calls;
  bool ended = false;
};
static std::vector<Encoder> encoders;
static constexpr uint32_t kRecordedVertices = 7;

static std::string
Stages(WMTRenderStages stages) {
  switch (unsigned(stages)) {
  case WMTRenderStagePreRaster | WMTRenderStageFragment | WMTRenderStageTile:
    return "all:";
  case WMTRenderStagePreRaster:
    return "pre:";
  case WMTRenderStageFragment:
    return "frag:";
  }
  return "?:";
}

static std::string
Commands(unsigned stream, const wmtcmd_base *head) {
  std::string line;
  auto fence = [&](const char *name, obj_handle_t fence) {
    line += name + (fence == kScalerFence ? "Scaler" : std::to_string(fence - kFences)) + ' ';
  };
  auto render_fence = [&](const char *name, const wmtcmd_base *cmd) {
    auto op = reinterpret_cast<const wmtcmd_render_fence_op *>(cmd);
    line += Stages(op->stages);
    fence(name, op->fence);
  };
  for (auto cmd = head; cmd; cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr)) {
    if (stream == WMTMetal4Render)
      switch (WMTRenderCommandType(cmd->type)) {
      case WMTRenderCommandNop:
        break;
      case WMTRenderCommandWaitForFence:
        render_fence("wait", cmd);
        break;
      case WMTRenderCommandUpdateFence:
        render_fence("update", cmd);
        break;
      case WMTRenderCommandSetVertexBuffer:
        line += "vs" + std::to_string(reinterpret_cast<const wmtcmd_render_setbuffer *>(cmd)->index) + ' ';
        break;
      case WMTRenderCommandSetFragmentBuffer:
        line += "ps" + std::to_string(reinterpret_cast<const wmtcmd_render_setbuffer *>(cmd)->index) + ' ';
        break;
      case WMTRenderCommandSetObjectBuffer:
        line += "os" + std::to_string(reinterpret_cast<const wmtcmd_render_setbuffer *>(cmd)->index) + ' ';
        break;
      case WMTRenderCommandSetMeshBuffer:
        line += "ms" + std::to_string(reinterpret_cast<const wmtcmd_render_setbuffer *>(cmd)->index) + ' ';
        break;
      case WMTRenderCommandSetPSO:
        line += "pso ";
        break;
      case WMTRenderCommandMemoryBarrier:
        line += "barrier ";
        break;
      case WMTRenderCommandDraw: {
        auto draw = reinterpret_cast<const wmtcmd_render_draw *>(cmd);
        line += draw->vertex_count == kRecordedVertices ? "draw "
                : draw->instance_count == 1             ? "marshal "
                                                        : "nothing ";
        break;
      }
      default:
        line += "? ";
      }
    else if (stream == WMTMetal4Compute)
      switch (WMTComputeCommandType(cmd->type)) {
      case WMTComputeCommandNop:
        break;
      case WMTComputeCommandWaitForFence:
        fence("wait", reinterpret_cast<const wmtcmd_compute_fence_op *>(cmd)->fence);
        break;
      case WMTComputeCommandUpdateFence:
        fence("update", reinterpret_cast<const wmtcmd_compute_fence_op *>(cmd)->fence);
        break;
      case WMTComputeCommandSetBuffer:
        line += "cs" + std::to_string(reinterpret_cast<const wmtcmd_compute_setbuffer *>(cmd)->index) + ' ';
        break;
      case WMTComputeCommandDispatch:
        line += "dispatch ";
        break;
      default:
        line += "? ";
      }
    else
      switch (WMTBlitCommandType(cmd->type)) {
      case WMTBlitCommandNop:
        break;
      case WMTBlitCommandWaitForFence:
        fence("wait", reinterpret_cast<const wmtcmd_blit_fence_op *>(cmd)->fence);
        break;
      case WMTBlitCommandUpdateFence:
        fence("update", reinterpret_cast<const wmtcmd_blit_fence_op *>(cmd)->fence);
        break;
      case WMTBlitCommandFillBuffer:
        line += "fill ";
        break;
      default:
        line += "? ";
      }
  }
  return line;
}

static obj_handle_t
Open(bool metal4) {
  encoders.push_back({metal4, {}});
  return encoders.size();
}
static void
Record(obj_handle_t encoder, bool metal4, unsigned stream, const wmtcmd_base *head) {
  auto &open = encoders.at(encoder - 1);
  EXPECT(open.metal4 == metal4 && !open.ended);
  open.calls.push_back({stream, head, Commands(stream, head)});
  events += "[" + open.calls.back().commands + "] ";
}

obj_handle_t
MTLDevice_newMTL4CommandQueue(obj_handle_t) {
  return 1;
}
obj_handle_t
MTLDevice_newSharedEvent(obj_handle_t) {
  return 1;
}
uint64_t
MTLDevice_queryTimestampFrequency(obj_handle_t) {
  return 1;
}
obj_handle_t
MTLDevice_newResidencySet(obj_handle_t, uint64_t, obj_handle_t *) {
  return 1;
}
obj_handle_t
MTLDevice_newBuffer(obj_handle_t, struct WMTBufferInfo *info) {
  info->gpu_address = 0;
  return 1;
}
void
MTLCommandQueue_addResidencySet(obj_handle_t, obj_handle_t) {}
void
MTLResidencySet_addAllocations(obj_handle_t, const obj_handle_t *, uint64_t) {}
void
MTLResidencySet_removeAllocations(obj_handle_t, const obj_handle_t *, uint64_t) {}
void
MTLResidencySet_commit(obj_handle_t) {}
void
MTLResidencySet_requestResidency(obj_handle_t) {}
void
MTL4CommandQueue_event(obj_handle_t, obj_handle_t, uint64_t, bool wait) {
  events += wait ? "queue-wait " : "queue-signal ";
}
obj_handle_t
MTLCommandQueue_commandBuffer(obj_handle_t) {
  return metal3_buffers ? kMetal3Buffer : 0;
}
void
MTLCommandBuffer_encodeSignalEvent(obj_handle_t buffer, obj_handle_t, uint64_t) {
  if (buffer == kMetal3Buffer)
    events += "metal3-signal ";
}
obj_handle_t
MTL4CommandBuffer_new(
    obj_handle_t, obj_handle_t, obj_handle_t, uint64_t, obj_handle_t, struct WMTMetal4BindingCounts
) {
  return 1;
}
void
MTL4CommandBuffer_commit(obj_handle_t) {
  events += "commit ";
}
obj_handle_t
MTL4CommandBuffer_encoder(
    obj_handle_t, enum WMTMetal4Stream, const struct WMTRenderPassInfo *, struct WMTSampleBufferAttachmentInfo *
) {
  return Open(true);
}
void
MTL4CommandEncoder_encodeCommands(obj_handle_t encoder, enum WMTMetal4Stream stream, const struct wmtcmd_base *head) {
  Record(encoder, true, stream, head);
}
void
MTL4CommandEncoder_endEncoding(obj_handle_t encoder, bool) {
  encoders.at(encoder - 1).ended = true;
}
obj_handle_t
MTLCommandBuffer_renderCommandEncoder(obj_handle_t, struct WMTRenderPassInfo *) {
  return Open(false);
}
obj_handle_t
MTLCommandBuffer_computeCommandEncoder(obj_handle_t, bool) {
  return Open(false);
}
obj_handle_t
MTLCommandBuffer_blitCommandEncoder(obj_handle_t) {
  return Open(false);
}
void
MTLRenderCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  Record(encoder, false, WMTMetal4Render, head);
}
void
MTLComputeCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  Record(encoder, false, WMTMetal4Compute, head);
}
void
MTLBlitCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  Record(encoder, false, WMTMetal4Blit, head);
}
void
MTLCommandEncoder_endEncoding(obj_handle_t encoder) {
  encoders.at(encoder - 1).ended = true;
}
// only a diagnostic or a capture names the encoders, and none is on here
void
MTLCommandEncoder_setLabel(obj_handle_t, obj_handle_t) {
  EXPECT(!"an encoder has a label");
}

// what flushCommands names and no encoder here calls
obj_handle_t
NSObject_description(obj_handle_t) {
  std::abort();
}
uint64_t
NSString_lengthOfBytesUsingEncoding(obj_handle_t, enum WMTStringEncoding) {
  std::abort();
}
uint32_t
NSString_getCString(obj_handle_t, char *, uint64_t, enum WMTStringEncoding) {
  std::abort();
}
obj_handle_t
MTLCommandBuffer_blitCommandEncoderWithSampleBuffers(obj_handle_t, struct WMTSampleBufferAttachmentInfo *, uint64_t) {
  std::abort();
}
obj_handle_t
MTLCommandBuffer_sampledCommandEncoder(
    obj_handle_t, enum WMTSampledEncoder, const struct WMTSampleBufferAttachmentInfo *, const struct WMTRenderPassInfo *
) {
  std::abort();
}
void
MTLCommandBuffer_commit(obj_handle_t buffer) {
  EXPECT(buffer == kMetal3Buffer);
  events += "metal3-commit ";
}
void
MTLCommandBuffer_presentDrawable(obj_handle_t, obj_handle_t drawable) {
  EXPECT(drawable == kDrawable);
  events += "present3 ";
}
void
MTLCommandBuffer_presentDrawableAfterMinimumDuration(obj_handle_t, obj_handle_t drawable, double after) {
  EXPECT(drawable == kDrawable && after == 0.5);
  events += "present3-after ";
}
void
MTL4CommandBuffer_present(obj_handle_t, obj_handle_t drawable, double after) {
  EXPECT(drawable == kDrawable && (!after || after == 0.5));
  events += after ? "present4-after " : "present4 ";
}
uint64_t
MTLTexture_width(obj_handle_t) {
  std::abort();
}
uint64_t
MTLTexture_height(obj_handle_t) {
  std::abort();
}
void
MTLCommandBuffer_encodeWaitForEvent(obj_handle_t buffer, obj_handle_t, uint64_t) {
  EXPECT(buffer == kMetal3Buffer);
  events += "metal3-wait ";
}
void
MTLCommandBuffer_pushDebugGroup(obj_handle_t, obj_handle_t) {
  std::abort();
}
void
MTLCommandBuffer_popDebugGroup(obj_handle_t) {
  std::abort();
}
void
MTLCommandBuffer_encodeSpatialScale(
    obj_handle_t, obj_handle_t scaler, obj_handle_t, obj_handle_t, obj_handle_t fence
) {
  EXPECT(scaler == kScaler && (!fence || fence == kScalerFence));
  events += fence ? "scale3-fenced " : "scale3 ";
}
void
MTL4CommandBuffer_encodeSpatialScale(
    obj_handle_t, obj_handle_t scaler, obj_handle_t, obj_handle_t, obj_handle_t fence
) {
  EXPECT(scaler == kScaler && fence == kScalerFence);
  events += "scale4-fenced ";
}
void
MTLCommandBuffer_encodeTemporalScale(
    obj_handle_t, obj_handle_t, obj_handle_t, obj_handle_t, obj_handle_t, obj_handle_t, obj_handle_t, obj_handle_t,
    obj_handle_t fence, const struct WMTFXTemporalScalerProps *
) {
  events += fence ? "temporal3-fenced " : "temporal3 ";
}

namespace mullion {

void
heartbeat::Submitted() {}
Logger::Logger(const std::string &) : m_minLevel(LogLevel::None) {}
Logger::~Logger() {}
Logger Logger::s_instance({});
void
Logger::err(const std::string &) {}
void
Logger::warn(const std::string &) {}
void
Logger::info(const std::string &) {}
void
Logger::trace(const std::string &) {}
template <typename CommandBuffer, typename Encoder>
WMT::MetalDrawable
Presenter::encodeCommands(
    CommandBuffer cmdbuf, WMT::Texture, const PresentState &,
    std::type_identity_t<std::function<void(Encoder)>> &&wait_fences,
    std::type_identity_t<std::function<void(Encoder)>> &&update_fences, uint64_t, unsigned *encoder_count
) {
  events += "acquire ";
  if (shows == Shows::Nothing)
    return {};
  WMTRenderPassInfo info{};
  auto encoder = cmdbuf.renderCommandEncoder(info);
  ++*encoder_count;
  wait_fences(encoder);
  events += "draw ";
  update_fences(encoder);
  encoder.endEncoding();
  if (shows == Shows::Drawable)
    return {kDrawable};
  cmdbuf.blitCommandEncoder().endEncoding();
  ++*encoder_count;
  events += "copy ";
  return {};
}
template WMT::MetalDrawable Presenter::encodeCommands(
    WMT::CommandBuffer, WMT::Texture, const PresentState &, std::function<void(WMT::RenderCommandEncoder)> &&,
    std::function<void(WMT::RenderCommandEncoder)> &&, uint64_t, unsigned *
);
template WMT::MetalDrawable Presenter::encodeCommands(
    WMT::Metal4CommandBuffer, WMT::Texture, const PresentState &,
    std::function<void(WMT::Metal4RenderCommandEncoder)> &&, std::function<void(WMT::Metal4RenderCommandEncoder)> &&,
    uint64_t, unsigned *
);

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
Texture::incRef() {}
void
Texture::decRef() {}
// on the test's stack
void
SpatialScaler::incRef() {}
void
SpatialScaler::decRef() {}
SpatialScaler::SpatialScaler(WMT::Device, const WMTFXSpatialScalerInfo &, bool metal4) :
    metal4_(metal4),
    scaler_(kScaler),
    fence_(kScalerFence) {}
void
TemporalScaler::incRef() {}
void
TemporalScaler::decRef() {}
TemporalScaler::TemporalScaler(WMT::Device, const WMTFXTemporalScalerInfo &, bool) :
    scaler_(kScaler),
    fence_(kScalerFence) {}
void
CommandQueue::Retain(uint64_t, Allocation *) {
  std::abort();
}
TextureView &
Texture::view(TextureViewKey, TextureAllocation *) {
  std::abort();
}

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

// and so are the open encoder and the queue's argument buffers
EncoderData *&Current(ArgumentEncodingContext &ctx);
template <auto Member> struct ReachCurrent {
  friend EncoderData *&
  Current(ArgumentEncodingContext &ctx) {
    return ctx.*Member;
  }
};
template struct ReachCurrent<&ArgumentEncodingContext::encoder_current>;
using ArgumentBuffers = RingBumpState<StagingBufferBlockAllocator, kCommandChunkGPUHeapSize>;
ArgumentBuffers &Arguments(CommandQueue &queue);
template <auto Member> struct ReachArguments {
  friend ArgumentBuffers &
  Arguments(CommandQueue &queue) {
    return queue.*Member;
  }
};
template struct ReachArguments<&CommandQueue::argbuf_allocator>;

} // namespace mullion

using namespace mullion;

static constexpr unsigned kDepth = 1, kStencil = 2, kBoth = 3;
static constexpr auto kSwap = MULLION_ENCODER_LIST_OP_SWAP;
static constexpr auto kSynchronize = MULLION_ENCODER_LIST_OP_SYNCHRONIZE;

// the queue's constructor starts its threads, and a relation only counts in its statistics, which begin as zeros
alignas(CommandQueue) static std::byte queue_storage[sizeof(CommandQueue)];
// so is the presenter, which main holds a reference to: only the fake encodeCommands is called
alignas(Presenter) static std::byte presenter_storage[sizeof(Presenter)];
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

// a chunk whose passes come to one encoder
struct Chunk {
  InternalCommandLibrary library{{}};
  CommandQueue &queue = reinterpret_cast<CommandQueue &>(queue_storage);
  ArgumentEncodingContext ctx{queue, {}, {}, library};
  std::unique_ptr<Metal4Queue> metal4 = Metal4Queue::Create({1}, DeviceResidency::Create({1}));

  Chunk() {
    ctx.$$setEncodingContext(1, 0);
  }

  template <typename Data>
  Data *
  Begin(EncoderType type) {
    auto data = ctx.allocate<Data>();
    data->type = type;
    data->id = ctx.nextEncoderId();
    data->fence_update = {data->id};
    Current(ctx) = data;
    return data;
  }

  RenderEncoderData *
  Render() {
    auto pass = ctx.startRenderPass(0, 0, 0, 64);
    pass->default_raster_sample_count = 1;
    pass->render_target_array_length = 0;
    pass->render_target_width = pass->render_target_height = 64;
    return pass;
  }

  PresentData *
  Present(double after = 0) {
    auto data = Begin<PresentData>(EncoderType::Present);
    data->presenter = reinterpret_cast<Presenter *>(presenter_storage);
    data->after = after;
    return data;
  }

  void
  Draw() {
    auto &draw = ctx.encodeRenderCommand<wmtcmd_render_draw>();
    draw.type = WMTRenderCommandDraw;
    draw.vertex_count = kRecordedVertices;
  }

  // what it waits for, which the tracker adds the encoders of the last generation to
  FenceSet
  End() {
    auto data = Current(ctx);
    ctx.endPass();
    auto waits = data->fence_wait;
    if (data->type == EncoderType::Render)
      waits.merge(static_cast<RenderEncoderData *>(data)->fence_wait_vertex);
    EXPECT(!waits.empty());
    return waits;
  }

  void
  Encode(bool on_metal4) {
    encoders.clear();
    events.clear();
    Submissions submissions;
    if (on_metal4) {
      Metal4Encoding encoding(*metal4, submissions);
      ctx.flushCommands(encoding, 1, 1);
    } else {
      WMT::CommandBuffer cmdbuf{1};
      ctx.flushCommands(cmdbuf, 1, 1);
    }
  }

  // the commands of the one encoder it takes, on either queue
  std::string
  Flush(bool on_metal4) {
    Encode(on_metal4);
    EXPECT(encoders.size() == 1 && encoders[0].ended && encoders[0].calls.size() == 1);
    auto &call = encoders[0].calls[0];
    // the links are in the chunk's memory, which is there until the next chunk is encoded
    EXPECT(Commands(call.stream, call.head) == call.commands);
    ctx.$$setEncodingContext(1, 0);
    return call.commands;
  }
};

static void
Expect(int line, const std::string &commands, const std::string &expected) {
  if (commands != expected)
    std::printf("failed: line %d: got:      %s\n             expected: %s\n", line, commands.c_str(), expected.c_str()),
        std::exit(1);
}

static std::string
Fence(const char *name, EncoderId id) {
  return name + std::to_string(id % kParityLane) + ' ';
}

static std::string
Waits(FenceSet fences, const std::string &stages = {}) {
  std::string waits;
  fences.forEach([&](auto id) { waits += stages + Fence("wait", id); });
  return waits;
}

static std::string
Slot(const char *stage, unsigned index) {
  return stage + std::to_string(index) + ' ';
}

static void
Streams(bool metal4, WMTGPUFamily apple) {
  newest_apple = apple;
  // Metal 4 waits before the fragment stage alone only from Apple10, and always updates after all stages
  const std::string pre_raster = metal4 ? "all:" : "pre:", fragment_update = metal4 ? "all:" : "frag:",
                    fragment_wait = metal4 && apple < WMTGPUFamilyApple10 ? "all:" : "frag:";
  auto render_waits = [&](FenceSet fragment, FenceSet vertex) {
    std::string waits;
    for (EncoderId id = 0; id < kParityLane; id++)
      if (vertex.test(id))
        waits += pre_raster + Fence("wait", id);
      else if (fragment.test(id))
        waits += fragment_wait + Fence("wait", id);
    return waits;
  };
  auto render_updates = [&](EncoderId vertex, EncoderId fragment) {
    return pre_raster + Fence("update", vertex) + fragment_update + Fence("update", fragment);
  };
  constexpr unsigned vertices = SM50_BINDING_INDEX_VERTEX_BUFFER, constants = SM50_BINDING_INDEX_CONSTANT_BUFFER,
                     table = SM50_BINDING_INDEX_ARGUMENT_TABLE, arguments = SM50_BINDING_INDEX_DRAW_ARGUMENTS,
                     constants2 = SM50_BINDING_INDEX_CONSTANT_BUFFER2, table2 = SM50_BINDING_INDEX_ARGUMENT_TABLE2;
  const auto bindings = Slot("vs", vertices) + Slot("vs", constants) + Slot("vs", table) + Slot("ps", constants) +
                        Slot("ps", table);
  Chunk chunk;
  {
    auto pass = chunk.Render();
    auto vertex = pass->encoder_id_vertex, fragment = pass->id;
    chunk.Draw();
    chunk.Draw();
    chunk.End();
    const auto waits = render_waits(pass->fence_wait, pass->fence_wait_vertex);
    Expect(
        __LINE__, chunk.Flush(metal4), waits + bindings + "draw draw " + render_updates(vertex, fragment)
    );
  }
  {
    // a fence both stages wait for is waited for once, before the vertex stage. on Metal 4 the pass doesn't wait for
    // the fences it updates itself
    auto pass = chunk.Render();
    auto vertex = pass->encoder_id_vertex, fragment = pass->id;
    const EncoderId vertex_only = vertex + 10, both = vertex + 11, fragment_only = vertex + 12;
    chunk.Draw();
    chunk.End();
    pass->fence_wait_vertex = {vertex_only};
    pass->fence_wait_vertex.set(both);
    pass->fence_wait = {both};
    pass->fence_wait.set(fragment_only);
    if (metal4) {
      pass->fence_wait.set(vertex);
      pass->fence_wait.set(fragment);
      pass->fence_wait_vertex.set(vertex);
    }
    Expect(
        __LINE__, chunk.Flush(metal4),
        pre_raster + Fence("wait", vertex_only) + pre_raster + Fence("wait", both) + fragment_wait +
            Fence("wait", fragment_only) + bindings + "draw " + render_updates(vertex, fragment)
    );
  }
  {
    // the marshals write what the draws read, and draw auto's what the others read
    auto pass = chunk.Render();
    auto vertex = pass->encoder_id_vertex, fragment = pass->id;
    pass->use_geometry = pass->use_tessellation = true;
    chunk.Draw();
    pass->draw_auto_marshal_tasks.push_back({});
    pass->gs_arg_marshal_tasks.push_back({});
    pass->ts_arg_marshal_tasks.push_back({});
    chunk.End();
    const auto waits = render_waits(pass->fence_wait, pass->fence_wait_vertex);
    const auto marshal = "pso " + Slot("vs", kCustomBufferArgumentIndex0) + "marshal " +
                         Slot("vs", kCustomBufferArgumentIndex0);
    Expect(
        __LINE__, chunk.Flush(metal4),
        waits + bindings + Slot("os", vertices) + Slot("os", arguments) + Slot("os", constants2) +
            Slot("os", table2) + Slot("ms", constants2) + Slot("ms", table2) + Slot("os", constants) +
            Slot("os", table) + Slot("ms", constants) + Slot("ms", table) + marshal + "barrier " + marshal + marshal +
            "barrier draw " + render_updates(vertex, fragment)
    );
  }
  {
    // a pass that takes the one before it keeps that one's draws, though it recorded none
    auto former = chunk.Render();
    auto former_vertex = former->encoder_id_vertex, former_fragment = former->id;
    chunk.Draw();
    chunk.Draw();
    chunk.End();
    auto latter = chunk.Render();
    auto vertex = latter->encoder_id_vertex, fragment = latter->id;
    chunk.End();
    auto merged = [&](FenceSet waits, const FenceSet &latter_waits) {
      return waits.merge(latter_waits).subtract(former->fence_update).subtract(former->fence_update_vertex);
    };
    const auto waits = render_waits(
        merged(former->fence_wait, latter->fence_wait), merged(former->fence_wait_vertex, latter->fence_wait_vertex)
    );
    Expect(
        __LINE__, chunk.Flush(metal4),
        waits + bindings + "draw draw " + render_updates(former_vertex, former_fragment) +
            render_updates(vertex, fragment)
    );
  }
  {
    auto id = chunk.ctx.startComputePass(64)->id;
    chunk.ctx.encodeComputeCommand<wmtcmd_compute_dispatch>().type = WMTComputeCommandDispatch;
    auto waits = chunk.End();
    Expect(
        __LINE__, chunk.Flush(metal4),
        Waits(waits) + Slot("cs", constants) + Slot("cs", table) + "dispatch " + Fence("update", id)
    );
  }
  {
    auto id = chunk.ctx.startBlitPass()->id;
    chunk.ctx.encodeBlitCommand<wmtcmd_blit_fillbuffer>().type = WMTBlitCommandFillBuffer;
    auto waits = chunk.End();
    Expect(__LINE__, chunk.Flush(metal4), Waits(waits) + "fill " + Fence("update", id));
  }
  {
    auto clear = chunk.Begin<ClearEncoderData>(EncoderType::Clear);
    auto id = clear->id;
    clear->color = {};
    clear->clear_dsv = clear->array_length = clear->width = clear->height = 0;
    auto waits = chunk.End();
    Expect(
        __LINE__, chunk.Flush(metal4), Waits(waits, fragment_wait) + fragment_update + Fence("update", id)
    );
  }
  {
    auto id = chunk.Begin<ResolveEncoderData>(EncoderType::Resolve)->id;
    auto waits = chunk.End();
    Expect(
        __LINE__, chunk.Flush(metal4), Waits(waits, fragment_wait) + fragment_update + Fence("update", id)
    );
  }
}

// what a chunk with work and a present in it, then another present, gives the queue
static void Presents(bool metal4, WMTGPUFamily apple) {
  newest_apple = apple;
  Chunk chunk;
  const std::string update_stages = metal4 ? "all:" : "frag:",
                    wait_stages = metal4 && apple < WMTGPUFamilyApple10
                                      ? "all:"
                                      : "frag:";
  const std::string commit = metal4 ? "commit " : "", present = metal4 ? "present4" : "present3";
  // the presenter encodes each fence by itself
  auto each = [&](FenceSet fences) {
    std::string waits;
    fences.forEach([&](auto id) {
      waits += "[" + wait_stages + Fence("wait", id) + "] ";
    });
    return waits;
  };
  for (auto kind : {Shows::Drawable, Shows::Nothing, Shows::Window}) {
    shows = kind;
    auto fill = chunk.ctx.startBlitPass()->id;
    auto fill_waits = chunk.End();
    std::string expected = "[" + Waits(fill_waits) + Fence("update", fill) + "] " + commit;
    for (double after : {0.5, 0.}) {
      auto id = chunk.Present(after)->id;
      auto waits = chunk.End();
      const auto update = Fence("update", id);
      expected += "acquire ";
      if (kind == Shows::Nothing)
        expected += "[" + Waits(waits) + update + "] ";
      else
        expected += each(waits) + "draw [" + update_stages + update + "] ";
      if (kind == Shows::Window)
        expected += "copy ";
      if (kind == Shows::Drawable)
        expected += present + (after ? "-after " : " ");
      expected += commit;
    }
    chunk.Encode(metal4);
    Expect(__LINE__, events, expected + (metal4 ? "queue-signal " : ""));
    chunk.ctx.$$setEncodingContext(1, 0);
  }
  shows = Shows::Drawable;
}

// a pass that writes a back buffer runs after every present that read it, by the fences alone: in the next chunk or
// hundreds of passes later, when their numbers have come round, and with frames that had no drawable in between
static void
Overwrites(bool metal4, unsigned buffers) {
  constexpr size_t kNodes = 4096;
  Chunk chunk;
  std::vector<GenericAccessTracker> trackers(buffers);
  // the passes each back buffer's next write has to come after
  std::vector<std::vector<size_t>> before(buffers);
  // each pass with all that runs before it, and the last pass that updated each fence
  std::vector<std::bitset<kNodes>> after;
  std::map<int, size_t> updated;
  struct Access {
    unsigned buffer;
    bool write;
  };
  std::vector<std::optional<Access>> accesses;
  auto access = [&](EncoderData *data, unsigned buffer, bool write) {
    if (write)
      trackers[buffer].accessExclusive(data->id, data->fence_wait, data->barrier_state, false);
    else
      trackers[buffer].accessShared(data->id, data->fence_wait, data->barrier_state);
    accesses.push_back({{buffer, write}});
  };
  const unsigned gaps[] = {0, 1, 5, 62, 63, 64, 65, 130, 0, 253, 254, 255, 256, 2, 300};
  unsigned overwritten = 0;
  for (unsigned frame = 0; frame < 2 * std::size(gaps); frame++) {
    const auto buffer = frame % buffers;
    shows = frame % 4 == 3 ? Shows::Nothing : Shows::Drawable;
    accesses.clear();
    access(chunk.ctx.startBlitPass(), buffer, true);
    chunk.End();
    access(chunk.Present(), buffer, false);
    chunk.End();
    for (unsigned i = 0; i < gaps[frame % std::size(gaps)]; i++) {
      chunk.ctx.startBlitPass();
      accesses.push_back({});
      chunk.End();
    }
    chunk.Encode(metal4);
    EXPECT(encoders.size() == accesses.size());
    for (size_t i = 0; i < encoders.size(); i++) {
      const auto node = after.size();
      EXPECT(node < kNodes);
      auto &earlier = after.emplace_back();
      std::vector<int> updates;
      for (auto &call : encoders[i].calls) {
        std::istringstream words(call.commands);
        for (std::string word; words >> word;) {
          // a render pass's fences name their stages first
          word.erase(0, word.find(':') + 1);
          if (word.starts_with("wait")) {
            if (auto last = updated.find(std::stoi(word.substr(4))); last != updated.end())
              earlier |= std::bitset<kNodes>(after[last->second]).set(last->second);
          } else if (word.starts_with("update")) {
            updates.push_back(std::stoi(word.substr(6)));
          }
        }
      }
      EXPECT(!updates.empty());
      for (auto fence : updates)
        updated[fence] = node;
      if (!accesses[i])
        continue;
      auto &others = before[accesses[i]->buffer];
      for (auto other : others)
        EXPECT(earlier.test(other));
      if (accesses[i]->write)
        overwritten += !others.empty(), others.clear();
      others.push_back(node);
    }
    chunk.ctx.$$setEncodingContext(1, 0);
  }
  EXPECT(overwritten == 2 * std::size(gaps) - buffers);
  shows = Shows::Drawable;
}

// what a chunk of one upscale gives the queues
static void
Scalers() {
  Chunk chunk;
  metal3_buffers = true;
  const std::string handed = "commit queue-signal metal3-wait ", back = "metal3-signal metal3-commit queue-wait ";
  auto expect = [&](int line, bool on_metal4, FenceSet waits, EncoderId id, const std::string &fence,
                    const std::string &scale) {
    chunk.Encode(on_metal4);
    Expect(
        line, events,
        "[" + Waits(waits) + (fence.empty() ? "" : "update" + fence) + "] " + scale + "[" +
            (fence.empty() ? "" : "wait" + fence) + Fence("update", id) + "] " +
            (on_metal4 ? "commit queue-signal " : "")
    );
    chunk.ctx.$$setEncodingContext(1, 0);
  };
  auto spatial = [&](int line, bool on_metal4, bool metal4, const std::string &fence, const std::string &scale) {
    SpatialScaler scaler({1}, {}, metal4);
    auto data = chunk.Begin<SpatialUpscaleData>(EncoderType::SpatialUpscale);
    data->scaler = &scaler;
    auto id = data->id;
    auto waits = chunk.End();
    expect(line, on_metal4, waits, id, fence, scale);
  };
  // one queue has all of it, in one command buffer
  spatial(__LINE__, true, true, "Scaler ", "scale4-fenced ");
  spatial(__LINE__, false, false, "Scaler ", "scale3-fenced ");
  // two queues, with events and no fence between them
  spatial(__LINE__, true, false, "", handed + "scale3 " + back);
  for (bool on_metal4 : {true, false}) {
    TemporalScaler scaler({1}, {});
    auto data = chunk.Begin<TemporalUpscaleData>(EncoderType::TemporalUpscale);
    data->scaler = &scaler;
    auto id = data->id;
    auto waits = chunk.End();
    expect(__LINE__, on_metal4, waits, id, on_metal4 ? "" : "Scaler ",
           on_metal4 ? handed + "temporal3 " + back : "temporal3-fenced ");
  }
  metal3_buffers = false;
}

int
main() {
  auto &queue = reinterpret_cast<CommandQueue &>(queue_storage);
  auto arguments = new (&Arguments(queue)) ArgumentBuffers({{1}, WMTResourceStorageModeShared, true, nullptr});
  for (auto apple : {WMTGPUFamilyApple9, WMTGPUFamilyApple10})
    for (bool metal4 : {true, false})
      Streams(metal4, apple);
  Scalers();
  reinterpret_cast<Presenter *>(presenter_storage)->incRef();
  for (auto apple : {WMTGPUFamilyApple9, WMTGPUFamilyApple10})
    for (bool metal4 : {true, false}) {
      Presents(metal4, apple);
      for (unsigned buffers : {1, 3})
        Overwrites(metal4, buffers);
    }
  std::destroy_at(arguments);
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
  for (unsigned planes : {0u, kBoth}) {
    // a pass that takes a clear waits before its vertex stage for what the clear waited for, if that stage waited for
    // the clear, whose fence stood for the others
    for (bool vertex_waits : {true, false}) {
      Frame frame;
      auto &target = planes ? frame.depth : frame.color;
      auto writer = frame.Render(frame.color, planes);
      auto clear = frame.Clear(target, planes);
      const auto clear_id = clear->id;
      EXPECT(clear->fence_wait.test(writer->id));
      auto pass = frame.Render(planes ? frame.other_color : target, planes);
      pass->fence_wait_vertex = {};
      if (vertex_waits) {
        FenceSet waits{writer->id};
        waits.set(clear_id);
        pass->fence_wait_vertex =
            FenceLocalityCheck(frame.locality).collectAndSimplifyWaits(waits, pass->encoder_id_vertex);
        EXPECT(pass->fence_wait_vertex.test(clear_id) && !pass->fence_wait_vertex.test(writer->id));
      }
      EXPECT(frame.Relate(clear, pass) == kSynchronize && clear->type == EncoderType::Null);
      EXPECT(pass->fence_wait.test(writer->id) && pass->fence_update.test(clear_id));
      EXPECT(pass->fence_wait_vertex.test(writer->id) == vertex_waits);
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
