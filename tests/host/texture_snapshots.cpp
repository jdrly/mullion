// contract: every draw samples what Direct3D 11's order of draws and UpdateSubresource calls gives it, though uploads
// go before the open render pass and earlier draws keep snapshots (SnapshotUpdate, TextureUploads in
// d3d11_context_impl.cpp), whatever ends the pass, the chunk or the texture meanwhile; no snapshot and no pooled
// texture is freed, reused or left out of the residency set while a command names it; the scene MetalFX upscales is
// read at its place in that order; and only a stage that writes a resource orders the draws around it. the context's
// functions, the textures, the pool and the residency set are the library's. the encoders and the GPU are a model here
#include "texture_bridge.hpp"
#include "../../src/airconv/airconv_public.h"
#include "../../src/mullion/mullion_binding_set.hpp"
#include "../../src/mullion/mullion_format.hpp"
#include "../../src/util/util_env.hpp"
#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <variant>

static bool governing;
bool
mullion::memory::Governing() {
  return governing;
}
uint64_t
mullion::memory::Budget(WMT::Device) {
  return 1ull << 40;
}
std::string
mullion::env::getEnvVar(const char *) {
  return {};
}
uint32_t
mullion::MTLGetTexelSize(WMTPixelFormat) {
  return 4;
}

constexpr UINT D3D11_BIND_VERTEX_BUFFER = 0x1, D3D11_BIND_CONSTANT_BUFFER = 0x4, D3D11_BIND_SHADER_RESOURCE = 0x8,
               D3D11_BIND_RENDER_TARGET = 0x20, D3D11_BIND_UNORDERED_ACCESS = 0x80, D3D11_1_UAV_SLOT_COUNT = 64;
constexpr int D3D11_MAP_WRITE_DISCARD = 4;
struct D3D11_MAPPED_SUBRESOURCE {};
enum D3D11_DEVICE_CONTEXT_TYPE { D3D11_DEVICE_CONTEXT_IMMEDIATE, D3D11_DEVICE_CONTEXT_DEFERRED };

namespace mullion {

enum class PipelineStage { Vertex = 0, Pixel = 1, Geometry = 2, Hull = 3, Domain = 4, Compute = 5 };

struct ShaderReflection {
  MTL_SHADER_REFLECTION reflection{};
  std::vector<MTL_SM50_SHADER_ARGUMENT> arguments;
};
class Shader {
  ShaderReflection info_;
  uint64_t uav_writes_ = 0;

public:
  explicit Shader(ShaderReflection &&info);
  const MTL_SHADER_REFLECTION &
  reflection() const {
    return info_.reflection;
  }
  uint64_t
  uav_writes() const {
    return uav_writes_;
  }
};
#define PART_SHADER
#include "d3d11_parts.hpp"
#undef PART_SHADER

struct D3D11ResourceCommon {
  struct {
    std::atomic<uint64_t> used = 0, written = 0;
  } immediate_passes_, deferred_passes_;
  static bool
  hazardsFree() {
    return false;
  }
};

} // namespace mullion

struct ID3D11Resource : mullion::D3D11ResourceCommon {
  Rc<Texture> texture;
};
struct ID3D11Buffer : ID3D11Resource {};

// a texture is 8 by 8 tiles of 64 by 64 texels, each of which holds the number of the upload that wrote it last
static constexpr uint32_t kTile = 64, kTiles = 8, kSize = kTile * kTiles;
static constexpr uint64_t kBytes = kSize * kSize * 4;
using Contents = std::array<uint64_t, kTiles * kTiles>;
static std::map<obj_handle_t, Contents> texels;

struct TextureUpdateCommand {
  ID3D11Resource *pDst;
  struct {
    uint32_t MipLevel = 0, ArraySlice = 0;
  } Dst;
  WMTOrigin DstOrigin;
  WMTSize DstSize;
  uint32_t EffectiveBytesPerRow, EffectiveRows;
  struct {
    uint32_t Flag = 0;
  } DstFormat;
};

struct Counts {
  unsigned renders = 0, full_copies = 0, region_copies = 0;
};

namespace mullion {

class ArgumentEncodingContext {
public:
  struct Encoder {
    bool render;
    std::deque<std::variant<wmtcmd_blit_copy_texture, wmtcmd_blit_copy_from_buffer_to_texture>> blits;
    // what a draw or the upscaler reads, and what it has to find there
    std::vector<std::pair<obj_handle_t, Contents>> reads;
    std::set<std::pair<obj_handle_t, int>> accessed;
  };
  std::vector<Encoder> encoders;
  std::vector<Rc<TextureAllocation>> retained;
  std::array<obj_handle_t, 4> table{};
  std::optional<Encoder> current;
  uint64_t seq = 0;

  void
  startBlitPass() {
    EXPECT(!current);
    current.emplace().render = false;
  }
  void
  startRenderPass() {
    EXPECT(!current);
    current.emplace().render = true;
  }
  void
  endPass() {
    EXPECT(current);
    encoders.push_back(std::move(*current));
    current.reset();
  }
  WMT::Texture
  access(const Rc<Texture> &texture, unsigned, unsigned, int flags) {
    auto allocation = texture->current();
    if (!allocation->checkRetained(seq))
      retained.push_back(allocation);
    current->accessed.insert({allocation->texture().handle, flags});
    return allocation->texture();
  }
  template <typename Command>
  Command &
  encodeBlitCommand() {
    EXPECT(current && !current->render);
    return current->blits.emplace_back().template emplace<Command>();
  }
  std::pair<WMT::Buffer, uint64_t>
  allocateTempBuffer(uint64_t, uint64_t) {
    std::abort();
  }
  struct {
    void
    run(bool, WMT::Buffer, uint64_t, WMT::Buffer, uint64_t, std::array<uint64_t, 4>, WMTSize) {
      std::abort();
    }
  } rgb32_copy_cmd;

  // `apart`: no command of an encoder may need the ones before it. uploads outside a pass do, as they always have
  void
  Execute(Counts &counts, bool apart) {
    auto usable = [](const Encoder &encoder, obj_handle_t texture, int flags) {
      EXPECT(Exists(texture) && Member(texture));
      EXPECT(encoder.accessed.count({texture, flags}));
    };
    for (auto &encoder : encoders) {
      std::set<obj_handle_t> read;
      std::set<std::pair<obj_handle_t, uint64_t>> written;
      for (auto &blit : encoder.blits) {
        if (auto copy = std::get_if<wmtcmd_blit_copy_texture>(&blit)) {
          usable(encoder, copy->src, ResourceAccess::Read);
          usable(encoder, copy->dst, ResourceAccess::Write);
          EXPECT(!apart || !read.count(copy->dst));
          read.insert(copy->src);
          for (uint64_t tile = 0; tile < kTiles * kTiles; tile++) {
            EXPECT(!apart || !written.count({copy->src, tile}));
            EXPECT(written.insert({copy->dst, tile}).second || !apart);
          }
          texels[copy->dst] = texels[copy->src];
          counts.full_copies++;
          continue;
        }
        auto &write = std::get<wmtcmd_blit_copy_from_buffer_to_texture>(blit);
        usable(encoder, write.dst, ResourceAccess::Write);
        EXPECT(!apart || !read.count(write.dst));
        for (auto y = write.origin.y / kTile; y < (write.origin.y + write.size.height) / kTile; y++)
          for (auto x = write.origin.x / kTile; x < (write.origin.x + write.size.width) / kTile; x++) {
            EXPECT(written.insert({write.dst, y * kTiles + x}).second || !apart);
            texels[write.dst][y * kTiles + x] = write.src_offset;
          }
        counts.region_copies++;
      }
      for (auto &[texture, expected] : encoder.reads) {
        usable(encoder, texture, ResourceAccess::Read);
        EXPECT(texels[texture] == expected);
      }
      counts.renders += encoder.render;
    }
  }
};

template <typename T> struct Pointer {
  T *pointer = nullptr;
  T *
  ptr() const {
    return pointer;
  }
};
struct View {
  Pointer<D3D11ResourceCommon> resource_;
};
struct SRVBinding {
  View *SRV = nullptr;
};
struct UAVBinding {
  mullion::View *View = nullptr;
};
struct BufferBinding {
  Pointer<D3D11ResourceCommon> Buffer;
};
struct AlwaysReplaced {
  static bool
  is_redundant(const auto &, const auto &) {
    return false;
  }
};
template <> struct redundant_binding_trait<SRVBinding> : AlwaysReplaced {};
template <> struct redundant_binding_trait<UAVBinding> : AlwaysReplaced {};
template <> struct redundant_binding_trait<BufferBinding> : AlwaysReplaced {};
struct InputLayout {
  InputLayout *
  GetManagedInputLayout() {
    return this;
  }
  uint32_t
  input_slot_mask() {
    return 1;
  }
};
struct BoundShader {
  Shader shader;
  Shader *
  GetManagedShader() {
    return &shader;
  }
};
struct Target {
  WMTPixelFormat
  pixelFormat() {
    return WMTPixelFormatBGRA8Unorm;
  }
};

class Context {
public:
  struct Stage {
    BoundShader *Shader = nullptr;
    BindingSet<SRVBinding, 128> SRVs;
    BindingSet<BufferBinding, 14> ConstantBuffers;
  };
  struct Stages : std::array<Stage, 6> {
    Stage &
    operator[](PipelineStage stage) {
      return at(size_t(stage));
    }
  };
  struct {
    Stages ShaderStages;
    struct {
      BindingSet<UAVBinding, 64> UAVs;
      unsigned NumRTVs = 1;
      std::array<Target *, 8> RTVs{};
      Target *DSV = nullptr;
    } OutputMerger;
    struct {
      BindingSet<BufferBinding, 4> Targets;
    } StreamOutput;
    struct {
      Pointer<mullion::InputLayout> InputLayout;
      BindingSet<BufferBinding, 32> VertexBuffers;
      Pointer<D3D11ResourceCommon> IndexBuffer;
    } InputAssembler;
  } state_;

  // what the functions under test ask of the rest of the context
  static constexpr bool kDeferred = false;
  struct {
    WMT::Device
    GetMTLDevice() {
      WMT::Device device;
      device.handle = kDevice;
      return device;
    }
    uint64_t seq = 1;
    auto &
    GetMullionDevice() {
      return *this;
    }
    auto &
    queue() {
      return *this;
    }
    uint64_t
    CurrentSeqId() {
      return seq;
    }
  } device_, *device = &device_;
  struct {
    void
    Separate() {}
  } pass_planes_;
  uint32_t render_pass_width_ = 1920, render_pass_height_ = 1080, attached_planes_ = 0, omitted_planes_ = 0;
  uint32_t pass_scissors_ = 0, pass_viewports_ = 0, unrasterized_pass_samples_ = 0;
  uint64_t visibility_result_segments_ = 0, *allocated_encoder_argbuf_size_ = nullptr;
  bool promote_flush = false;
  void
  VisibilityQueryBoundary(bool) {}
  D3D11_DEVICE_CONTEXT_TYPE
  GetType() {
    return D3D11_DEVICE_CONTEXT_IMMEDIATE;
  }
  static D3D11ResourceCommon *
  GetResourceCommon(ID3D11Resource *resource) {
    return resource;
  }

  using Chunk = std::deque<std::function<void(ArgumentEncodingContext &)>>;
  Chunk recording;
  template <typename Fn>
  void
  EmitST(Fn &&fn) {
    auto shared = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));
    recording.push_back([shared](ArgumentEncodingContext &enc) { (*shared)(enc); });
  }
  template <typename Fn>
  void
  EmitOP(Fn &&fn) {
    EmitST(std::forward<Fn>(fn));
  }

  // a dynamic buffer of 16 bytes, whose next allocation a map takes
  bool
  GetDynamicBuffer(ID3D11Resource *, UINT *length, UINT *) {
    *length = 16;
    return true;
  }
  HRESULT
  MapResource(ID3D11Resource *resource, UINT, int, UINT, D3D11_MAPPED_SUBRESOURCE *) {
    WrittenInPass(resource);
    return S_OK;
  }
  std::pair<Rc<BufferAllocation>, uint32_t>
  GetDynamicBufferAllocation(bool) {
    return {};
  }

#define PART_PASS_ACCESS
#define PART_RENAMED_COPIES
#define PART_TEXTURE_UPLOADS
#include "d3d11_parts.hpp"
#undef PART_PASS_ACCESS
#undef PART_RENAMED_COPIES
#undef PART_TEXTURE_UPLOADS
  CommandBufferState cmdbuf_state = CommandBufferState::Idle;

  // SwitchToRenderEncoder
  void
  SwitchToRenderEncoder() {
    if (cmdbuf_state == CommandBufferState::RenderEncoderActive)
      return;
#define PART_CARRY_UPLOADS
#include "d3d11_parts.hpp"
#undef PART_CARRY_UPLOADS
    for (auto &stage : state_.ShaderStages) {
      stage.SRVs.set_dirty();
      stage.ConstantBuffers.set_dirty();
    }
    auto prelude = pass_prelude_ = std::make_shared<Prelude>();
    pass_seq_++;
    EmitST([prelude](ArgumentEncodingContext &enc) {
      if (!prelude->empty()) {
        enc.startBlitPass();
        for (auto &hoisted : *prelude)
          hoisted(enc);
        enc.endPass();
      }
      enc.startRenderPass();
    });
    cmdbuf_state = CommandBufferState::RenderEncoderActive;
  }

  template <PipelineStage stage>
  void
  Record() {
    if (auto bound = state_.ShaderStages[stage].Shader)
      RecordStageAccess<stage>(bound->shader);
  }
  // PreDraw's part in what stages use. `full`: a pass without room for the draw ends
  void
  Orders(bool full = false) {
    if (PreRasterAfterFragment<false>(nullptr))
      InvalidateCurrentPass(true);
    if (full)
      InvalidateCurrentPass(true);
    SwitchToRenderEncoder();
    Record<PipelineStage::Vertex>();
    Record<PipelineStage::Pixel>();
  }

  // encodes and submits chunks a while after they are recorded, and runs them a while after that
  struct Submitted {
    Chunk chunk;
    ArgumentEncodingContext enc;
  };
  std::deque<Submitted> recorded, running;
  Fixture *fixture = nullptr;
  Counts counts;
  bool apart = false;

  void
  Commit() {
    EXPECT(cmdbuf_state == CommandBufferState::Idle);
    recorded.push_back({std::move(recording), {}});
    recorded.back().enc.seq = device_.seq++;
    recording.clear();
  }
  void
  Encode() {
    if (recorded.empty())
      return;
    auto &submitted = recorded.front();
    for (auto &command : submitted.chunk)
      command(submitted.enc);
    submitted.chunk.clear();
    EXPECT(!submitted.enc.current);
    fixture->residency->Commit();
    running.push_back(std::move(submitted));
    recorded.pop_front();
  }
  void
  Run() {
    if (running.empty())
      return;
    running.front().enc.Execute(counts, apart);
    running.pop_front();
  }
  void
  Finish() {
    InvalidateCurrentPass(true);
    Commit();
    while (!recorded.empty())
      Encode();
    while (!running.empty())
      Run();
  }

  uint64_t uploads = 0;
  // UpdateTexture's choice for a texture. `x`, `y`, `width` and `height` in tiles
  void
  Update(ID3D11Resource &resource, Contents &contents, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    uint64_t number = ++uploads;
    for (auto row = y; row < y + height; row++)
      for (auto column = x; column < x + width; column++)
        contents[row * kTiles + column] = number;
    TextureUpdateCommand cmd{};
    cmd.pDst = &resource;
    cmd.DstOrigin = {x * kTile, y * kTile, 0};
    cmd.DstSize = {width * kTile, height * kTile, 1};
    cmd.EffectiveBytesPerRow = width * kTile * 4;
    cmd.EffectiveRows = height * kTile;
    auto dst = resource.texture;
    WMT::Buffer staging;
    auto hoisted = HoistedUpdate(&resource);
    if (!hoisted && pass_prelude_ && SnapshotUpdate(dst, cmd, staging, number))
      return;
    if (!hoisted)
      SwitchToBlitEncoder(CommandBufferState::UpdateBlitEncoderActive);
    auto upload = [=](ArgumentEncodingContext &enc) {
      CopyRowsToTexture(enc, cmd, dst, staging, number, cmd.EffectiveBytesPerRow, 0, [] {});
    };
    if (hoisted)
      AddPrelude(hoisted, std::move(upload));
    else
      EmitOP(std::move(upload));
  }

  // CopyTexture's choice for whole textures
  void
  Copy(ID3D11Resource &destination, ID3D11Resource &source) {
    auto hoisted = HoistedCopy(&destination, &source);
    if (!hoisted)
      SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
    auto copy = [dst = destination.texture, src = source.texture](ArgumentEncodingContext &enc) {
      auto from = enc.access(src, 0, 0, ResourceAccess::Read), to = enc.access(dst, 0, 0, ResourceAccess::Write);
      auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_texture>();
      cmd.type = WMTBlitCommandCopyTexture;
      cmd.src = from;
      cmd.dst = to;
    };
    if (hoisted)
      AddPrelude(hoisted, std::move(copy));
    else
      EmitOP(std::move(copy));
  }

  // BindUpscaledScene's read of the scene, between passes
  void
  Upscale(const Rc<Texture> &scene, const Contents &contents) {
    InvalidateCurrentPass();
    EmitOP([scene, contents](ArgumentEncodingContext &enc) {
      enc.startBlitPass();
      enc.current->reads.push_back({enc.access(scene, 0, 0, ResourceAccess::Read).handle, contents});
      enc.endPass();
    });
  }
};

} // namespace mullion

using mullion::BoundShader;
using mullion::Context;
using mullion::D3D11ResourceCommon;
using mullion::PipelineStage;

static BoundShader
Reads(uint64_t textures, uint64_t uavs = 0, int flags = 0) {
  mullion::ShaderReflection info;
  info.reflection.SRVSlotMaskLo = textures;
  info.reflection.UAVSlotMask = uavs;
  for (uint32_t slot = 0; slot < 64; slot++)
    if (uavs >> slot & 1)
      info.arguments.push_back({SM50BindingType::UAV, slot, MTL_SM50_SHADER_ARGUMENT_FLAG(flags), 0});
  return {mullion::Shader(std::move(info))};
}

// whether CreateDeviceTextureInternal lets a texture have snapshots
struct Description {
  uint32_t BindFlags = D3D11_BIND_SHADER_RESOURCE, CPUAccessFlags = 0, MiscFlags = 0;
};
static bool
Sampled(
    Description finalDesc, bool movable = true, bool single_subresource = true, bool defers = false, uint32_t flag = 0,
    WMTTextureType type = WMTTextureType2D
) {
  struct {
    bool private_sampled;
  } storage, *texture = &storage;
  struct {
    WMTTextureType type;
  } info{type};
  struct {
    uint32_t Flag;
  } format_desc{flag};
#define PART_PRIVATE_SAMPLED
#include "d3d11_parts.hpp"
#undef PART_PRIVATE_SAMPLED
  return texture->private_sampled;
}
// whether the draw that reads it can be the stretch of a 3D scene
static bool
Scene(uint32_t bind_flags) {
  struct {
    uint32_t flags;
    uint32_t
    bindFlags() {
      return flags;
    }
  } view{bind_flags}, *srv = &view;
  return
#define PART_SOURCE_RENDERED
#include "d3d11_parts.hpp"
#undef PART_SOURCE_RENDERED
      ;
}

struct Frame {
  Fixture fixture{64 << 20};
  Context context;
  mullion::Target target;
  struct Bound {
    std::unique_ptr<ID3D11Resource> resource;
    Contents contents;
    mullion::View view;
  };
  std::array<Bound, 4> textures;
  BoundShader pixel = Reads(0b1111);

  Frame() {
    context.fixture = &fixture;
    context.state_.OutputMerger.RTVs[0] = &target;
    context.state_.ShaderStages[PipelineStage::Pixel].Shader = &pixel;
    for (unsigned slot = 0; slot < textures.size(); slot++)
      Create(slot);
  }
  ~Frame() {
    context.Finish();
    for (auto &texture : textures)
      texture.resource.reset();
    fixture.residency->Commit();
    EXPECT(!context.uploads_);
    // the pool has the textures the application made, not the snapshots
    EXPECT(uint64_t(pooled) % kBytes == 0);
  }

  void
  Create(unsigned slot, uint32_t bind_flags = D3D11_BIND_SHADER_RESOURCE) {
    auto &bound = textures[slot];
    // the views of bindings hold the resource in Direct3D
    auto next = std::make_unique<ID3D11Resource>();
    next->texture = fixture.Create(fixture.Info(kSize));
    next->texture->private_sampled = Sampled({.BindFlags = bind_flags});
    // the initializer's upload comes before all that is recorded: a texture that work still names is not here again
    bound.contents.fill(++context.uploads);
    texels[Metal(next->texture)] = bound.contents;
    bool replaced;
    bound.view.resource_.pointer = next.get();
    context.state_.ShaderStages[PipelineStage::Pixel].SRVs.bind(slot, {&bound.view}, replaced);
    // the pass's lists hold addresses, which a new resource could get again
    context.InvalidateCurrentPass(true);
    bound.resource = std::move(next);
  }
  void
  Update(unsigned slot, uint32_t x, uint32_t y, uint32_t width = 1, uint32_t height = 1) {
    context.Update(*textures[slot].resource, textures[slot].contents, x, y, width, height);
  }
  void
  Draw() {
    context.SwitchToRenderEncoder();
    auto &stage = context.state_.ShaderStages[PipelineStage::Pixel];
    uint32_t slots = pixel.shader.reflection().SRVSlotMaskLo;
    if (stage.SRVs.any_dirty_masked(uint64_t(slots))) {
      context.Record<PipelineStage::Pixel>();
      std::array<Rc<Texture>, 4> bound;
      for (unsigned slot = 0; slot < 4; slot++)
        if (slots >> slot & 1)
          bound[slot] = textures[slot].resource->texture;
      context.EmitST([bound](mullion::ArgumentEncodingContext &enc) {
        for (unsigned slot = 0; slot < 4; slot++)
          enc.table[slot] = bound[slot] ? enc.access(bound[slot], 0, 0, ResourceAccess::Read).handle : 0;
      });
      stage.SRVs.clear_dirty();
    }
    std::array<Contents, 4> expected;
    for (unsigned slot = 0; slot < 4; slot++)
      expected[slot] = textures[slot].contents;
    context.EmitST([slots, expected](mullion::ArgumentEncodingContext &enc) {
      for (unsigned slot = 0; slot < 4; slot++)
        if (slots >> slot & 1)
          enc.current->reads.push_back({enc.table[slot], expected[slot]});
    });
  }
  void
  SetShader(uint32_t slots) {
    pixel = Reads(slots);
    context.state_.ShaderStages[PipelineStage::Pixel].SRVs.set_dirty();
  }
  void
  Submit() {
    context.InvalidateCurrentPass(true);
    context.Commit();
  }
};

// 500 draws with an upload between each two: passes of 4 with 3 snapshots, as many as the attachments' load pays for
static void
Passes() {
  Frame f;
  f.context.apart = true;
  f.context.render_pass_width_ = 1024;
  f.context.render_pass_height_ = 768;
  auto before = made;
  for (unsigned draw = 0; draw < 500; draw++) {
    if (draw)
      f.Update(0, draw % kTiles, draw / kTiles % kTiles);
    f.Draw();
  }
  f.context.Finish();
  EXPECT(made - before == 3);
  EXPECT(f.context.counts.renders == 125 && f.context.counts.full_copies == 3);

  // the budget is the chunk's: the next pass of it has none left, the next chunk has
  f.context.counts = {};
  for (unsigned chunk = 0; chunk < 2; chunk++) {
    for (unsigned pass = 0; pass < 2; pass++) {
      for (unsigned draw = 0; draw < 4; draw++) {
        if (draw)
          f.Update(0, draw, 0);
        f.Draw();
      }
      f.context.InvalidateCurrentPass(true);
    }
    f.Submit();
  }
  f.context.Finish();
  EXPECT(f.context.counts.renders == 2 * (1 + 4) && f.context.counts.full_copies == 2 * 3);
}

// a copy hoisted before a pass reads the texture whose uploads, with snapshots carried from the pass before, follow it
static void
CarriedCopy() {
  Frame f;
  f.context.apart = true;
  f.context.render_pass_width_ = 1024;
  f.context.render_pass_height_ = 768;
  f.SetShader(0b1);
  for (unsigned draw = 0; draw < 5; draw++) {
    if (draw)
      f.Update(0, draw, 0);
    f.Draw();
  }
  EXPECT(f.context.uploads_ && f.context.uploads_->ready == 3 && f.context.pass_prelude_->empty());
  f.context.Copy(*f.textures[1].resource, *f.textures[0].resource);
  f.textures[1].contents = f.textures[0].contents;
  EXPECT(f.context.pass_prelude_->size() == 1);
  f.Update(0, 5, 0);
  EXPECT(f.context.pass_prelude_->size() == 2);
  f.Draw();
  f.context.InvalidateCurrentPass(true);
  f.SetShader(0b11);
  f.Draw();
  f.context.Finish();
  EXPECT(f.context.counts.renders == 3 && f.context.counts.full_copies == 3 + 1);
}

// what a copy before the pass reads is written in another encoder: Metal 3 orders no commands within one
static void
CopiedSource() {
  // `snapshots`: whether the source can have them. `copied`: whether a copy writes it, or an upload
  auto renders = [](bool snapshots, bool copied) {
    Frame f;
    f.context.apart = true;
    if (!snapshots)
      f.Create(1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    f.SetShader(0b1);
    f.Draw();
    f.context.Copy(*f.textures[2].resource, *f.textures[1].resource);
    f.textures[2].contents = f.textures[1].contents;
    EXPECT(f.context.pass_prelude_->size() == 1);
    // another copy out of it still goes there
    f.context.Copy(*f.textures[3].resource, *f.textures[1].resource);
    f.textures[3].contents = f.textures[1].contents;
    EXPECT(f.context.pass_prelude_->size() == 2);
    if (copied) {
      f.context.Copy(*f.textures[1].resource, *f.textures[0].resource);
      f.textures[1].contents = f.textures[0].contents;
    } else {
      f.Update(1, 1, 1);
    }
    f.SetShader(0b1111);
    f.Draw();
    f.context.Finish();
    return f.context.counts.renders;
  };
  EXPECT(renders(false, false) == 2 && renders(false, true) == 2 && renders(true, true) == 2);
  EXPECT(renders(true, false) == 1);

  // the same of a copy into a renamed buffer, and nothing of one that is not renamed
  Context context;
  context.SwitchToRenderEncoder();
  ID3D11Resource renamed, source;
  EXPECT(!context.RenamedCopyDestination(&renamed, &source, 0, 8) && !context.IsInPass(source.immediate_passes_.used));
  EXPECT(context.RenamedCopyDestination(&renamed, &source, 0, 16));
  EXPECT(!context.HoistedUpdate(&source));
}

static unsigned
RendersOf(std::function<void(Frame &)> prepare, std::function<void(Frame &)> between) {
  Frame f;
  prepare(f);
  f.Draw();
  between(f);
  f.Draw();
  f.context.Finish();
  return f.context.counts.renders;
}
static void
Eligibility() {
  auto nothing = [](Frame &) {};
  auto update = [](Frame &f) { f.Update(0, 1, 1); };
  EXPECT(RendersOf(nothing, update) == 1);
  // overlapping regions and regions that cost more than the texture end the pass
  EXPECT(RendersOf(nothing, [&](Frame &f) { update(f), f.Draw(), f.Update(0, 1, 1, 2, 1); }) == 2);
  EXPECT(RendersOf(nothing, [&](Frame &f) { update(f), f.Draw(), f.Update(0, 2, 1); }) == 1);
  EXPECT(RendersOf(nothing, [](Frame &f) { f.Update(0, 0, 0, 8, 8); }) == 2);
  // attachments that load faster than a snapshot is made, among them planes the pass leaves out
  auto small = [](Frame &f) { f.context.render_pass_width_ = 512, f.context.render_pass_height_ = 511; };
  EXPECT(RendersOf(small, update) == 2);
  auto depth = [&](Frame &f) { small(f), f.context.state_.OutputMerger.DSV = &f.target; };
  EXPECT(RendersOf(depth, update) == 2);
  EXPECT(RendersOf([&](Frame &f) { depth(f), f.context.attached_planes_ = 1; }, update) == 1);
  // no memory to spare
  EXPECT(RendersOf(nothing, [&](Frame &f) { governing = true, update(f), governing = false; }) == 2);
  EXPECT(RendersOf(nothing, [&](Frame &f) { refused = true, update(f), refused = false; }) == 2);
  EXPECT(RendersOf(nothing, [&](Frame &f) { allocated = 1ull << 40, update(f), allocated = 0; }) == 2);
  // one texture of a pass has snapshots
  EXPECT(RendersOf(nothing, [&](Frame &f) { update(f), f.Draw(), f.Update(1, 0, 0); }) == 2);

  // a texture of one subresource the GPU alone uses, and only samples
  EXPECT(Sampled({}) && Sampled({}, true, true, false, MTL_DXGI_FORMAT_BACKBUFFER));
  EXPECT(!Sampled({.CPUAccessFlags = 1}) && !Sampled({.MiscFlags = 1}));
  EXPECT(!Sampled({}, false) && !Sampled({}, true, false) && !Sampled({}, true, true, true));
  EXPECT(!Sampled({}, true, true, false, MTL_DXGI_FORMAT_BC));
  EXPECT(!Sampled({}, true, true, false, 0, WMTTextureType3D));
  // so never the 3D scene MetalFX upscales, which the game renders to
  for (uint32_t flags = 0; flags < 0x400; flags++)
    EXPECT(!Scene(flags) || !Sampled({.BindFlags = flags}));
  EXPECT(Scene(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET));
  EXPECT(RendersOf([](Frame &f) { f.Create(0, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET); }, update) == 2);
}

// a texture released with snapshots of it in use goes to the pool with its own memory, once the GPU is done with it
static void
Pool() {
  Frame f;
  f.Draw();
  f.Update(0, 0, 0);
  f.Draw();
  auto handle = Metal(f.textures[0].resource->texture);
  f.Create(0);
  EXPECT(Metal(f.textures[0].resource->texture) != handle);
  f.context.Commit();
  f.context.Encode();
  EXPECT(!pooled);
  f.context.Run();
  // the snapshot is freed, and leaves the set at the next commit
  EXPECT(uint64_t(pooled) == kBytes);
  auto before = made;
  f.Create(1);
  EXPECT(Metal(f.textures[1].resource->texture) == handle && made == before);
  f.Draw();
}

// any order of what an application does: each draw checks what it samples as the GPU runs it
static void
Random(unsigned seed) {
  std::mt19937 random(seed);
  auto pick = [&](uint32_t count) { return random() % count; };
  Frame f;
  for (int step = 0; step < 6000; step++) {
    switch (pick(24)) {
    case 0: f.Create(pick(4), pick(4) ? D3D11_BIND_SHADER_RESOURCE : 0x28); break;
    case 1: f.Submit(); break;
    case 2: f.context.Encode(); break;
    case 3: f.context.Run(); break;
    case 4: f.SetShader(1 + pick(15)); break;
    case 5: {
      auto &scene = f.textures[pick(4)];
      f.context.Upscale(scene.resource->texture, scene.contents);
      break;
    }
    case 6:
      f.context.InvalidateCurrentPass(true);
      f.context.render_pass_width_ = 512 << pick(3);
      break;
    case 7:
      if (!pick(3))
        f.context.SwitchToBlitEncoder(Context::CommandBufferState::BlitEncoderActive);
      break;
    case 8: governing = !pick(8); break;
    case 9: {
      refused = true;
      f.Update(pick(4), pick(8), pick(8));
      refused = false;
      break;
    }
    case 10: f.Update(pick(4), pick(7), pick(7), 1 + pick(2), 1 + pick(2)); break;
    case 11:
    case 12:
    case 13:
    case 14: f.Update(0, pick(8), pick(8)); break;
    default: f.Draw();
    }
    while (f.context.recorded.size() > 3)
      f.context.Encode();
    while (f.context.running.size() > 2)
      f.context.Run();
  }
  governing = false;
}

// a pass's draws are ordered by what a stage writes, not by what two stages read
static void
StageOrder() {
  constexpr int kRead = MTL_SM50_SHADER_ARGUMENT_READ_ACCESS, kWrite = MTL_SM50_SHADER_ARGUMENT_WRITE_ACCESS,
                kCounter = kRead | MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER;
  EXPECT(Reads(0, 0b101, kRead).shader.uav_writes() == 0);
  EXPECT(Reads(0, 0b101, kWrite).shader.uav_writes() == 0b101);
  EXPECT(Reads(0, 1ull << 63, kCounter).shader.uav_writes() == 1ull << 63);

  // the passes of two draws, each of a vertex and a pixel shader that use the view so, or not at all
  auto passes = [](int first_vertex, int first_pixel, int vertex, int pixel, bool full = false) {
    Context context;
    D3D11ResourceCommon resource;
    mullion::View view{{&resource}};
    bool replaced;
    context.state_.OutputMerger.UAVs.bind(0, {&view}, replaced);
    auto draw = [&](int vertex, int pixel, bool full) {
      BoundShader vs = Reads(0, vertex != 0, vertex), ps = Reads(0, pixel != 0, pixel);
      context.state_.ShaderStages[PipelineStage::Vertex].Shader = &vs;
      context.state_.ShaderStages[PipelineStage::Pixel].Shader = &ps;
      context.Orders(full);
    };
    draw(first_vertex, first_pixel, full);
    // what a copy out of it, and an upload to it, before the pass may do
    D3D11ResourceCommon other;
    EXPECT(!context.HoistedUpdate(&resource) == !!(first_vertex | first_pixel));
    bool written = (first_vertex | first_pixel) & (kWrite | MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER);
    if (first_vertex | first_pixel)
      EXPECT(!context.HoistedCopy(&other, &resource) == written);
    draw(vertex, pixel, false);
    return context.pass_seq_;
  };
  EXPECT(passes(kRead, kRead, kRead, kRead) == 1);
  EXPECT(passes(0, kWrite, kRead, 0) == 2);
  EXPECT(passes(0, kCounter, kRead, 0) == 2);
  EXPECT(passes(0, kRead, kWrite, 0) == 2);
  EXPECT(passes(0, kRead, kCounter, 0) == 2);
  EXPECT(passes(kWrite, 0, kRead, kRead) == 1);
  EXPECT(passes(0, kWrite, 0, kWrite) == 1);
  // recorded in the pass that takes the draw, not in the one it finds full
  EXPECT(passes(0, kWrite, kRead, 0, true) == 2);

  // stream output into what a pixel shader sampled
  Context context;
  D3D11ResourceCommon resource;
  mullion::View view{{&resource}};
  bool replaced;
  BoundShader pixel = Reads(1);
  context.state_.ShaderStages[PipelineStage::Pixel].Shader = &pixel;
  context.state_.ShaderStages[PipelineStage::Pixel].SRVs.bind(0, {&view}, replaced);
  context.Orders();
  context.state_.StreamOutput.Targets.bind(0, {{&resource}}, replaced);
  context.Orders();
  EXPECT(context.pass_seq_ == 2);
}

int
main() {
  StageOrder();
  Passes();
  CarriedCopy();
  CopiedSource();
  Eligibility();
  Pool();
  for (unsigned seed = 0; seed < 40; seed++)
    Random(seed);
  std::printf("passed\n");
}
