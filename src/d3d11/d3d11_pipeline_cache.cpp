#include "d3d11_pipeline_cache.hpp"
#include "airconv_public.h"
#include "d3d11_device.hpp"
#include "d3d11_shader.hpp"
#include "d3d11_pipeline.hpp"
#include "d3d11_gw2_warm.hpp"
#include "mullion_shader_cache.hpp"
#include "mullion_stream_output.hpp"
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "mullion_tasks.hpp"
#include "log/log.hpp"
#include "sha1/sha1_util.hpp"
#include "util_env.hpp"
#include "util_md5.hpp"
#include "../d3d10/d3d10_shader.hpp"
#include <optional>
#include "../d3d10/d3d10_input_layout.hpp"
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <shared_mutex>
#include <unordered_set>

namespace mullion {

// d3d11_shader.cpp's: what every shader is converted with
SM50_SHADER_FLAG getGlobalShaderFlag(MTLD3D11Device *pDevice);

class MTLD3D11InputLayout final
    : public MTLD3D11DeviceChild<IMTLD3D11InputLayout> {
public:
  MTLD3D11InputLayout(MTLD3D11Device *device, ManagedInputLayout input_layout)
      : MTLD3D11DeviceChild<IMTLD3D11InputLayout>(device),
        input_layout(input_layout), d3d10(this) {}

  ~MTLD3D11InputLayout() {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11InputLayout) ||
        riid == __uuidof(IMTLD3D11InputLayout)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10DeviceChild) ||
        riid == __uuidof(ID3D10InputLayout)) {
      *ppvObject = ref(&d3d10);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D11InputLayout), riid)) {
      WARN("D3D311InputLayout: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  };

  ManagedInputLayout GetManagedInputLayout() override { return input_layout; }

private:
  ManagedInputLayout input_layout;
  MTLD3D10InputLayout d3d10;
};

// the compile this thread runs
static thread_local ThreadpoolWork *running_compile = nullptr;

template <> struct task_trait<ThreadpoolWork *> {
  ThreadpoolWork *run_task(ThreadpoolWork *task) {
    running_compile = task;
    return task->RunThreadpoolWork();
  }
  bool get_done(ThreadpoolWork *task) { return task->GetIsDone(); }
  void set_done(ThreadpoolWork *task) { task->SetIsDone(true); }
};

// a pipeline of a scheduler with lanes, as the context gets it: a thread that blocks on it moves its compile ahead of
// the others. `Statistics` is what its GetPipeline takes beside the result
template <typename Pipeline, typename Compiled, typename... Statistics> class DemandedPipeline final : public Pipeline {
public:
  DemandedPipeline(
      std::unique_ptr<Pipeline> &&made, std::vector<ThreadpoolWork *> &&shaders,
      task_scheduler<ThreadpoolWork *> &scheduler
  ) :
      pipeline(std::move(made)),
      shaders(std::move(shaders)),
      scheduler_(scheduler) {
    if constexpr (requires { this->description; })
      this->description = pipeline->description;
  }

  void
  GetPipeline(Compiled *compiled, Statistics... statistics) final {
    if (pipeline->GetIsDone())
      return pipeline->GetPipeline(compiled, statistics...);
    scheduler_.wait_for(pipeline.get(), [&] { pipeline->GetPipeline(compiled, statistics...); });
  }

  ThreadpoolWork *
  RunThreadpoolWork() final {
    return pipeline->RunThreadpoolWork();
  }
  bool
  GetIsDone() final {
    return pipeline->GetIsDone();
  }
  void
  SetIsDone(bool state) final {
    pipeline->SetIsDone(state);
  }

  // what the scheduler runs, and the converted shaders it waits for, in the order it asked for them
  const std::unique_ptr<Pipeline> pipeline;
  const std::vector<ThreadpoolWork *> shaders;
  // when the context first asked for it, from the device's creation on (MULLION_WARM)
  std::optional<uint32_t> used_ms;

private:
  task_scheduler<ThreadpoolWork *> &scheduler_;
};

using DemandedGraphicsPipeline = DemandedPipeline<MTLCompiledGraphicsPipeline, MTL_COMPILED_GRAPHICS_PIPELINE, bool>;

// a pipeline being made on this thread: its lane, and the converted shaders it asks for (CachedSM50Shader::get_shader)
struct PipelineRequest {
  explicit PipelineRequest(task_lane lane) : lane(lane), outer(std::exchange(current, this)) {}
  ~PipelineRequest() {
    current = outer;
  }
  PipelineRequest(const PipelineRequest &) = delete;

  const task_lane lane;
  PipelineRequest *const outer;
  std::vector<ThreadpoolWork *> shaders;

  static thread_local PipelineRequest *current;
};
thread_local PipelineRequest *PipelineRequest::current = nullptr;

// the process's recipes (MULLION_WARM) and their shaders' bytecode, in a store of their own beside the shader store. it
// is opened with the shader store's version, so another converter or macOS finds none. the devices' warm threads use it
class RecipeStore {
public:
  static RecipeStore &
  getInstance(uint32_t metal_version, uint32_t shader_flags) {
    static mullion::mutex mutex;
    static std::map<std::pair<uint32_t, uint32_t>, std::unique_ptr<RecipeStore>> stores;
    std::lock_guard<mullion::mutex> lock(mutex);
    auto &store = stores[{metal_version, shader_flags}];
    if (!store)
      store = std::make_unique<RecipeStore>(warm::Stamp{ShaderCacheVersion(), metal_version, shader_flags});
    return *store;
  }

  explicit RecipeStore(const warm::Stamp &stamp) : stamp_(stamp), book_(stamp) {
    // a folder of its own: the bridge removes the files of a store's older versions by their names, and DXMT's recipes
    // have this one
    auto stem = ShaderCacheDirectory() + "recipes/recipes_1.", path = stem + "db";
    writer_ = WMT::CacheWriter::alloc_init(path.c_str(), stamp.version);
    if (!writer_) {
      // a damaged file does not open, and as one of an older version it is removed
      WMTRemoveOtherVersions(stem.c_str(), str::format(stem, "v", stamp.version + 1, ".db").c_str());
      writer_ = WMT::CacheWriter::alloc_init(path.c_str(), stamp.version);
    }
    if (writer_)
      reader_ = WMT::CacheReader::alloc_init(path.c_str(), stamp.version);
    if (!reader_)
      WARN("MULLION_WARM: the recipes cannot be opened, none are kept");
    uint32_t damaged = 0;
    for (uint32_t page = 0; page < warm::kPages; page++)
      if (auto bytes = Read(PageKey(page)); !bytes.empty())
        damaged += !book_.Load(page, {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()});
    if (damaged)
      WARN("MULLION_WARM: ", damaged, " damaged pages of recipes are left out");
    if (auto bytes = Read(UnusedKey()); !bytes.empty())
      book_.LoadUnused({reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()});
    // before any shader is read or stored: what is known to be stored stays so for the process
    for (auto &shader : book_.Begin())
      if (writer_)
        writer_.set(ShaderKey(shader), {});
  }

  std::vector<warm::Recipe>
  Plan() {
    std::lock_guard<mullion::mutex> lock(mutex_);
    return book_.Plan();
  }

  // whether the shader's bytecode is known to be stored
  bool
  HasShader(const Sha1Digest &shader) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    return stored_.contains(shader);
  }

  // empty when it is not stored whole
  std::string
  ReadShader(const Sha1Digest &shader) {
    auto bytes = Read(ShaderKey(shader));
    if (bytes.empty() || Sha1HashState::compute(bytes.data(), bytes.size()) != shader)
      return {};
    std::lock_guard<mullion::mutex> lock(mutex_);
    stored_.insert(shader);
    return bytes;
  }

  void
  StoreShader(const Sha1Digest &shader, const std::string &bytes) {
    {
      std::lock_guard<mullion::mutex> lock(mutex_);
      if (!writer_ || !stored_.insert(shader).second)
        return;
    }
    Write(ShaderKey(shader), bytes.data(), bytes.size());
  }

  void
  Used(const warm::Recipe &recipe, uint32_t ms) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    book_.Used(recipe, ms);
  }

  void
  Save() {
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (auto bytes = book_.TakeUnused())
      Write(UnusedKey(), bytes->data(), bytes->size());
    for (auto &[page, bytes] : book_.TakeChanged())
      Write(PageKey(page), bytes.data(), bytes.size());
  }

private:
  struct Key {
    char kind[4];
    uint32_t metal_version, shader_flags, page;
    Sha1Digest shader;
  };
  // a key is its bytes, so none may be padding
  static_assert(sizeof(Key) == 4 + 3 * sizeof(uint32_t) + sizeof(Sha1Digest));

  Key
  PageKey(uint32_t page) const {
    return {{'P', 'A', 'G', 'E'}, stamp_.metal_version, stamp_.shader_flags, page, {}};
  }

  Key
  UnusedKey() const {
    return {{'U', 'N', 'S', 'D'}, stamp_.metal_version, stamp_.shader_flags, 0, {}};
  }

  // of this store alone: another's recipes do not tell whether these need it
  Key
  ShaderKey(const Sha1Digest &shader) const {
    return {{'D', 'X', 'B', 'C'}, stamp_.metal_version, stamp_.shader_flags, 0, shader};
  }

  std::string
  Read(const Key &key) {
    if (!reader_)
      return {};
    auto stored = reader_.get(key);
    if (!stored)
      return {};
    std::string bytes(stored.getBytes(nullptr, 0), '\0');
    stored.getBytes(bytes.data(), bytes.size());
    return bytes;
  }

  // the bridge writes each value whole or not at all, on a thread of its own
  void
  Write(const Key &key, const void *bytes, size_t size) {
    if (writer_)
      writer_.set(key, WMT::MakeDispatchData(const_cast<void *>(bytes), size));
  }

  const warm::Stamp stamp_;
  WMT::Reference<WMT::CacheWriter> writer_;
  WMT::Reference<WMT::CacheReader> reader_;
  mullion::mutex mutex_;
  warm::RecipeBook book_;
  std::unordered_set<Sha1Digest> stored_;
};

static D3D11_BLEND_DESC1
BlendDescOf(const warm::Recipe &recipe) {
  D3D11_BLEND_DESC1 desc = kDefaultBlendDesc;
  desc.AlphaToCoverageEnable = recipe.alpha_to_coverage;
  desc.IndependentBlendEnable = recipe.independent_blend;
  for (size_t i = 0; i < std::size(desc.RenderTarget); i++) {
    auto &target = desc.RenderTarget[i];
    target = kDefaultRenderTargetBlendDesc;
    if (i >= recipe.blends.size())
      continue;
    auto &from = recipe.blends[i];
    target = {
        .BlendEnable = BOOL(from.blend),
        .LogicOpEnable = BOOL(from.logic),
        .SrcBlend = D3D11_BLEND(from.source),
        .DestBlend = D3D11_BLEND(from.destination),
        .BlendOp = D3D11_BLEND_OP(from.operation),
        .SrcBlendAlpha = D3D11_BLEND(from.source_alpha),
        .DestBlendAlpha = D3D11_BLEND(from.destination_alpha),
        .BlendOpAlpha = D3D11_BLEND_OP(from.operation_alpha),
        .LogicOp = D3D11_LOGIC_OP(from.logic_operation),
        .RenderTargetWriteMask = UINT8(from.write_mask),
    };
  }
  return desc;
}

// a recipe without the variants of its shaders. only for a pipeline that is warm::Recordable
static warm::Recipe
RecipeOf(const MTL_GRAPHICS_PIPELINE_DESC &desc) {
  // names every member, so that one more does not compile until recipes have it (and kRecipeSchema is raised)
  auto
      &[vertex, hull, domain, geometry, pixel, blend_state, layout, stream_output, targets, formats, depth_stencil,
        depth_unorm24, omit_stencil, topology, rasterization, samples, strip, index_format, sample_mask, centered,
        single, paired, clip_distances, gs_passthrough, input_primitive, pass_through, quad_lines, diamond_lines,
        depth_bias, forced, statistics, minmax] = desc;
  warm::Recipe recipe;
  recipe.vertex = vertex->sha1();
  if (pixel)
    recipe.pixel = pixel->sha1();
  if (layout) {
    MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC *elements;
    auto count = layout->input_layout_element(&elements);
    auto &kept = recipe.layout.emplace();
    for (auto &e : std::span(elements, count))
      kept.push_back({e.Index, e.Slot, e.Offset, e.Format, uint32_t(e.StepFunction), e.InstanceStepRate});
  }
  D3D11_BLEND_DESC1 blend;
  blend_state->GetDesc1(&blend);
  recipe.alpha_to_coverage = blend.AlphaToCoverageEnable;
  recipe.independent_blend = blend.IndependentBlendEnable;
  // those a pipeline takes of the state (IMTLD3D11BlendState::PipelineEqual), and the first, which tells of dual
  // source blending
  recipe.blends.clear();
  for (uint32_t i = 0; i < (blend.IndependentBlendEnable ? std::max(targets, 1u) : 1u); i++) {
    auto &t = blend.RenderTarget[i];
    recipe.blends.push_back(
        {uint32_t(t.BlendEnable), uint32_t(t.LogicOpEnable), t.SrcBlend, t.DestBlend, t.BlendOp, t.SrcBlendAlpha,
         t.DestBlendAlpha, t.BlendOpAlpha, t.LogicOp, t.RenderTargetWriteMask}
    );
  }
  recipe.formats.assign(formats, formats + targets);
  recipe.depth_stencil_format = depth_stencil;
  recipe.depth_unorm24 = depth_unorm24;
  recipe.omit_stencil = omit_stencil;
  recipe.topology_class = topology;
  recipe.rasterization = rasterization;
  recipe.sample_count = samples;
  recipe.strip_topology = strip;
  recipe.index_format = index_format;
  recipe.sample_mask = sample_mask;
  recipe.centered_samples = centered;
  recipe.single_raster_sample = single;
  recipe.paired_samples = paired;
  recipe.clip_distances = clip_distances;
  recipe.gs_passthrough = gs_passthrough;
  recipe.input_primitive = input_primitive;
  recipe.pass_through = pass_through;
  recipe.quad_lines = quad_lines;
  recipe.diamond_lines = diamond_lines;
  recipe.depth_bias = depth_bias;
  recipe.forced_samples = forced;
  recipe.pipeline_statistics = statistics;
  recipe.minmax_filtering = minmax;
  return recipe;
}

static MTL_GRAPHICS_PIPELINE_DESC
PipelineDescOf(
    const warm::Recipe &recipe, ManagedShader vertex, ManagedShader pixel, ManagedInputLayout layout,
    IMTLD3D11BlendState *blend
) {
  MTL_GRAPHICS_PIPELINE_DESC desc{};
  desc.VertexShader = vertex;
  desc.PixelShader = pixel;
  desc.InputLayout = layout;
  desc.BlendState = blend;
  desc.NumColorAttachments = recipe.formats.size();
  for (size_t i = 0; i < recipe.formats.size(); i++)
    desc.ColorAttachmentFormats[i] = WMTPixelFormat(recipe.formats[i]);
  desc.DepthStencilFormat = WMTPixelFormat(recipe.depth_stencil_format);
  desc.DepthUnorm24 = recipe.depth_unorm24;
  desc.OmitStencil = recipe.omit_stencil;
  desc.TopologyClass = WMTPrimitiveTopologyClass(recipe.topology_class);
  desc.RasterizationEnabled = recipe.rasterization;
  desc.SampleCount = recipe.sample_count;
  desc.GSStripTopology = recipe.strip_topology;
  desc.IndexBufferFormat = SM50_INDEX_BUFFER_FORMAT(recipe.index_format);
  desc.SampleMask = recipe.sample_mask;
  desc.CenteredSamples = recipe.centered_samples;
  desc.SingleRasterSample = recipe.single_raster_sample;
  desc.PairedSamples = recipe.paired_samples;
  desc.ClipDistances = recipe.clip_distances;
  desc.GSPassthrough = recipe.gs_passthrough;
  desc.InputPrimitive = recipe.input_primitive;
  desc.PassThrough = recipe.pass_through;
  desc.QuadLines = recipe.quad_lines;
  desc.DiamondLines = recipe.diamond_lines;
  desc.DepthBias = recipe.depth_bias;
  desc.ForcedSamples = recipe.forced_samples;
  desc.PipelineStatistics = recipe.pipeline_statistics;
  desc.PixelMinMaxFiltering = recipe.minmax_filtering;
  return desc;
}

// MULLION_WARM, off without a shader cache: what is made ahead comes from it
static warm::Mode
WarmMode() {
  static const warm::Mode mode = [] {
    auto asked = warm::ParseMode(env::getEnvVar("MULLION_WARM"));
    if (asked == warm::Mode::off || !ShaderCacheDirectory().empty())
      return asked;
    WARN("MULLION_WARM: off, there is no shader cache");
    return warm::Mode::off;
  }();
  return mode;
}

class PipelineCache : public MTLD3D11PipelineCacheBase {

  class CachedSM50Shader final : public Shader {
    PipelineCache *cache;
    // its conversion state (SM50Initialize), made of `bytecode_` when a variant is first converted and the bytecode
    // kept until then: a shader whose reflection and variants are stored is never parsed
    sm50_shader_t shader = nullptr;
    std::string bytecode_;
    mullion::mutex shader_mutex;
    Sha1Digest sha1_;
    ShaderReflection info_;
    std::unordered_map<ShaderVariant, std::unique_ptr<CompiledShader>> variants;
    // a pipeline asks for variants where it is made, and again where it is built
    mullion::mutex variants_mutex;
    // the bytecode until a recipe of the shader is stored, once (MULLION_WARM)
    std::optional<std::string> warm_bytecode_;
    bool warm_bytecode_taken_ = false;

  public:
    // `shader_transferred`: its state, or null with the `bytecode` it is made of when first needed
    CachedSM50Shader(PipelineCache *cache, sm50_shader_t shader_transferred, std::string_view bytecode,
                     const Sha1Digest &hash, ShaderReflection &&info)
        : cache(cache), shader(shader_transferred), bytecode_(bytecode), sha1_(hash), info_(std::move(info)) {}

    ~CachedSM50Shader() {
      if (shader) {
        SM50Destroy(shader);
        shader = nullptr;
      }
    };

    CachedSM50Shader(CachedSM50Shader &&moved) = delete;
    CachedSM50Shader(const CachedSM50Shader &copy) = delete;

    virtual sm50_shader_t handle() {
      std::lock_guard<mullion::mutex> lock(shader_mutex);
      if (!shader && !bytecode_.empty()) {
        sm50_error_t err = nullptr;
        MTL_SHADER_REFLECTION reflection;
        if (SM50Initialize(bytecode_.data(), bytecode_.size(), &shader, &reflection, &err)) {
          ERR("Failed to initialize shader ", sha1_.string(), ": ", SM50GetErrorMessageString(err));
          SM50FreeError(err);
          shader = nullptr;
        }
        std::string().swap(bytecode_);
      }
      return shader;
    };
    virtual MTL_SHADER_REFLECTION &reflection() { return info_.reflection; }
    virtual MTL_SM50_SHADER_ARGUMENT *constant_buffers_info() {
      return info_.arguments.data();
    };
    virtual MTL_SM50_SHADER_ARGUMENT *arguments_info() {
      return info_.arguments.data() + info_.reflection.NumConstantBuffers;
    };
    virtual CompiledShader *get_shader(ShaderVariant variant) {
      std::lock_guard<mullion::mutex> lock(variants_mutex);
      auto c = variants.insert({variant, nullptr});
      if (c.second) {
        c.first->second = std::visit(
            [=, this](auto var) {
              return CreateVariantShader(cache->device, this, var);
            },
            variant);
        if (!cache->scheduler_.lanes())
          cache->scheduler_.submit(c.first->second.get());
        else
          cache->scheduler_.submit(
              c.first->second.get(), PipelineRequest::current ? PipelineRequest::current->lane : task_lane::normal, {}
          );
      }
      if (cache->scheduler_.lanes() && PipelineRequest::current)
        PipelineRequest::current->shaders.push_back(c.first->second.get());
      return c.first->second.get();
    }

    void
    KeepWarmBytecode(std::string_view bytecode) {
      std::lock_guard<mullion::mutex> lock(shader_mutex);
      if (!warm_bytecode_ && !warm_bytecode_taken_)
        warm_bytecode_ = bytecode;
    }

    std::string
    TakeWarmBytecode() {
      std::lock_guard<mullion::mutex> lock(shader_mutex);
      warm_bytecode_taken_ = true;
      auto taken = std::exchange(warm_bytecode_, std::nullopt);
      return taken ? std::move(*taken) : std::string();
    }

    virtual const Sha1Digest &sha1() { return sha1_; };

#ifdef MULLION_DEBUG
    void *bytecode;
    size_t bytecode_length;

    virtual void dump() {
      std::fstream dump_out;
      dump_out.open("shader_dump_" + sha1_.string() + ".cso",
                    std::ios::out | std::ios::binary);
      if (dump_out) {
        dump_out.write((char *)bytecode, bytecode_length);
      }
      dump_out.close();
      WARN("shader dumped to ./shader_dump_" + sha1_.string() + ".cso");
    }
#else
    virtual void dump() {}
#endif

    virtual WMT::Reference<WMT::DispatchData> find_cached_variant(Sha1Digest &variant_digest) final {
      if (cache->warm_mode_ != warm::Mode::off && running_compile) {
        std::lock_guard<mullion::mutex> lock(cache->variant_digests_mutex_);
        cache->variant_digests_.insert({running_compile, variant_digest});
      }
      auto reader = cache->scache_.getReader();
      if (reader)
        return reader.get(std::make_pair(sha1_, variant_digest));
      return {};
    };
    virtual void update_cached_variant(Sha1Digest &variant_digest, WMT::DispatchData data) final {
      auto writer = cache->scache_.getWriter();
      if (writer)
        writer.set(std::make_pair(sha1_, variant_digest), data);
    }
  };

  class CachedInputLayout final : public InputLayout {
  private:
  public:
    CachedInputLayout(
        std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> &&attributes,
        uint32_t input_slot_mask)
        : attributes_(std::move(attributes)), input_slot_mask_(input_slot_mask) {
      Sha1HashState h;
      h.update(input_slot_mask);
      h.update(attributes_.size());
      for (auto &el : attributes_) {
        h.update(el);
      }
      sha1_ = h.final();
    }

    virtual uint32_t input_slot_mask() final { return input_slot_mask_; }

    virtual uint32_t input_layout_element(
        MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC **ppElements) final {
      *ppElements = attributes_.data();
      return attributes_.size();
    }

    virtual Sha1Digest &sha1() final { return sha1_; }

    std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> attributes_;
    Sha1Digest sha1_;
    uint32_t input_slot_mask_;
  };

  ShaderCache& scache_;

  MTLD3D11Device *device;
  StateObjectCache<D3D11_BLEND_DESC1, IMTLD3D11BlendState> blend_states;

  std::unordered_map<MTL_INPUT_LAYOUT_DESC, std::unique_ptr<CachedInputLayout>> input_layouts;
  mullion::mutex mutex_ia_;

  StateObjectCache<MTL_STREAM_OUTPUT_DESC, IMTLD3D11StreamOutputLayout>
      so_layouts;
  mullion::mutex mutex_so_;

  std::unordered_map<Sha1Digest, std::unique_ptr<CachedSM50Shader>> shaders_;
  std::shared_mutex mutex_shares;

  std::unordered_map<MTL_GRAPHICS_PIPELINE_DESC, std::unique_ptr<MTLCompiledGraphicsPipeline>> pipelines_;
  mullion::mutex mutex_;

  std::unordered_map<MTL_GRAPHICS_PIPELINE_DESC, std::unique_ptr<MTLCompiledGeometryPipeline>> pipelines_gs_;
  mullion::mutex mutex_gs_;

  std::unordered_map<MTL_GRAPHICS_PIPELINE_DESC, std::unique_ptr<MTLCompiledTessellationMeshPipeline>> pipelines_ts_;
  mullion::mutex mutex_ts_;

  std::unordered_map<ManagedShader, std::unique_ptr<MTLCompiledComputePipeline>> pipelines_cs_;
  mullion::mutex mutex_cs_;

  const warm::Mode warm_mode_ = WarmMode();
  const std::chrono::steady_clock::time_point created_ = std::chrono::steady_clock::now();
  // a converted shader's key in the shader cache, by its compile
  std::unordered_map<ThreadpoolWork *, Sha1Digest> variant_digests_;
  mullion::mutex variant_digests_mutex_;
  // the pipelines this session draws with that its recipes do not have yet, under mutex_
  std::vector<DemandedGraphicsPipeline *> used_pipelines_;

  // the thread that makes the recipes' pipelines ahead, and then stores those of the pipelines the program draws with
  mullion::thread warm_thread_;
  mullion::mutex warm_mutex_;
  mullion::condition_variable warm_cond_;
  std::atomic<bool> warm_stop_ = false;
  // it waits for a call of the application's: at first to begin, so that a device that only probes reads nothing, and
  // then for the recipes' blend states
  std::atomic<bool> warm_waits_ = true;
  std::unordered_map<D3D11_BLEND_DESC1, IMTLD3D11BlendState *> warm_blends_;
  bool warm_blends_made_ = false;

  // how often recipes are stored: what a program that is killed loses
  static constexpr auto kRecipeInterval = std::chrono::seconds(10);

  // warming needs the lanes too: a draw that waits is not to wait for what no draw does
  task_scheduler<ThreadpoolWork *> scheduler_{task_scheduler_options{
      .lanes = warm_mode_ != warm::Mode::off || d3d11_stats::EnvSwitch("MULLION_COMPILE_DEMAND"),
      .warm_workers = warm_mode_ != warm::Mode::off ? warm::kWarmWorkers : 0,
  }};

  // submits a pipeline just made within `request`
  template <typename Compiled, typename... Statistics, typename Pipeline>
  void
  SubmitPipeline(std::unique_ptr<Pipeline> &pipeline, PipelineRequest &request) {
    if (!scheduler_.lanes())
      return scheduler_.submit(pipeline.get());
    scheduler_.submit(pipeline.get(), request.lane, request.shaders);
    pipeline = std::make_unique<DemandedPipeline<Pipeline, Compiled, Statistics...>>(
        std::move(pipeline), std::move(request.shaders), scheduler_
    );
  }

  // the application is in a call, and so holds the device. a blend state holds it too while its maker has it, and the
  // warm thread is not to: it could release the device last, and would end itself
  void
  ApplicationCalled() {
    if (warm_mode_ == warm::Mode::off || !warm_waits_.load(std::memory_order_acquire))
      return;
    std::lock_guard<mullion::mutex> lock(warm_mutex_);
    if (!warm_waits_.exchange(false))
      return;
    if (!warm_thread_.joinable()) {
      warm_thread_ = mullion::thread([this]() { WarmThread(); });
      return;
    }
    // the cache keeps them once they are released
    for (auto &[desc, state] : warm_blends_)
      if (SUCCEEDED(blend_states.CreateStateObject(&desc, &state)))
        state->Release();
    warm_blends_made_ = true;
    warm_cond_.notify_all();
  }

  void
  WarmThread() {
    env::setThreadName("mullion-warm");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    qos::Background();
    auto &store = RecipeStore::getInstance(device->GetMullionDevice().metalVersion(), getGlobalShaderFlag(device));
    auto plan = store.Plan();
    std::unique_lock<mullion::mutex> lock(warm_mutex_);
    if (!plan.empty()) {
      for (auto &recipe : plan)
        warm_blends_.insert({BlendDescOf(recipe), nullptr});
      warm_waits_.store(true, std::memory_order_release);
    }
    while (!warm_stop_.load()) {
      const bool warm = !plan.empty() && warm_blends_made_;
      if (!warm && warm_cond_.wait_for(lock, kRecipeInterval) == std::cv_status::no_timeout)
        continue;
      lock.unlock();
      if (warm)
        Warm(store, std::exchange(plan, {}));
      StoreUsed(store);
      lock.lock();
    }
    lock.unlock();
    StoreUsed(store);
  }

  void
  Warm(RecipeStore &store, std::vector<warm::Recipe> plan) {
    size_t made = 0, there = 0, lost = 0, unconverted = 0;
    for (auto &recipe : plan) {
      if (warm_stop_.load())
        return;
      auto pool = WMT::MakeAutoreleasePool();
      // asked first, so that a shader nothing is made of is not made either
      if (warm_mode_ == warm::Mode::cache && !(IsConverted(recipe.vertex, recipe.vertex_variant) &&
                                               (!recipe.pixel || IsConverted(*recipe.pixel, recipe.pixel_variant)))) {
        unconverted++;
        continue;
      }
      auto vertex = WarmShader(store, recipe.vertex);
      auto pixel = recipe.pixel ? WarmShader(store, *recipe.pixel) : nullptr;
      auto blend = warm_blends_.at(BlendDescOf(recipe));
      if (!vertex || (recipe.pixel && !pixel) || !blend) {
        lost++;
        continue;
      }
      ManagedInputLayout layout = nullptr;
      if (recipe.layout) {
        std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> elements;
        for (auto &e : *recipe.layout)
          elements.push_back(
              {e.index, e.slot, e.offset, e.format, D3D11_INPUT_CLASSIFICATION(e.step_function), e.step_rate}
          );
        std::lock_guard<mullion::mutex> lock(mutex_ia_);
        layout = GetInputLayout(std::move(elements));
      }
      auto desc = PipelineDescOf(recipe, vertex, pixel, layout, blend);
      std::lock_guard<mullion::mutex> lock(mutex_);
      if (pipelines_.contains(desc)) {
        there++;
        continue;
      }
      MakeGraphicsPipeline(&desc, task_lane::warm);
      made++;
    }
    Logger::info(
        str::format(
            "MULLION_WARM: ", plan.size(), " recipes, ", made, " pipelines made ahead, ", there, " there already, ",
            unconverted, " not converted, ", lost, " without their shaders"
        )
    );
  }

  // whether the shader cache has the shader's variant (CachedSM50Shader::update_cached_variant)
  bool
  IsConverted(const Sha1Digest &sha1, const Sha1Digest &variant) {
    auto reader = scache_.getReader();
    return reader && reader.get(std::make_pair(sha1, variant));
  }

  CachedSM50Shader *
  WarmShader(RecipeStore &store, const Sha1Digest &sha1) {
    if (store.HasShader(sha1)) {
      std::shared_lock<std::shared_mutex> lock(mutex_shares);
      if (auto found = shaders_.find(sha1); found != shaders_.end())
        return found->second.get();
    }
    auto bytecode = store.ReadShader(sha1);
    auto shader = bytecode.empty() ? nullptr : MakeShader(bytecode.data(), bytecode.size());
    if (shader)
      shader->TakeWarmBytecode();
    return shader;
  }

  // the recipes of the pipelines used since, once they are compiled. one Metal refused is none
  void
  StoreUsed(RecipeStore &store) {
    std::vector<DemandedGraphicsPipeline *> used, unfinished;
    {
      std::lock_guard<mullion::mutex> lock(mutex_);
      used.swap(used_pipelines_);
    }
    for (auto pipeline : used) {
      if (!pipeline->GetIsDone()) {
        unfinished.push_back(pipeline);
        continue;
      }
      MTL_COMPILED_GRAPHICS_PIPELINE compiled{};
      pipeline->GetPipeline(&compiled, false);
      if (!compiled.PipelineState)
        continue;
      auto &desc = *pipeline->description;
      auto recipe = RecipeOf(desc);
      if (!StoreShader(store, desc.VertexShader) || (desc.PixelShader && !StoreShader(store, desc.PixelShader)))
        continue;
      {
        std::lock_guard<mullion::mutex> lock(variant_digests_mutex_);
        recipe.vertex_variant = variant_digests_.at(pipeline->shaders[0]);
        if (desc.PixelShader)
          recipe.pixel_variant = variant_digests_.at(pipeline->shaders[1]);
      }
      store.Used(recipe, *pipeline->used_ms);
    }
    store.Save();
    if (unfinished.empty())
      return;
    std::lock_guard<mullion::mutex> lock(mutex_);
    used_pipelines_.insert(used_pipelines_.end(), unfinished.begin(), unfinished.end());
  }

  bool
  StoreShader(RecipeStore &store, ManagedShader shader) {
    auto bytecode = static_cast<CachedSM50Shader *>(shader)->TakeWarmBytecode();
    if (!bytecode.empty())
      store.StoreShader(shader->sha1(), bytecode);
    return store.HasShader(shader->sha1());
  }

  CachedSM50Shader *CreateShader(const void *pBytecode,
                                 uint32_t BytecodeLength) {
    ApplicationCalled();
    return MakeShader(pBytecode, BytecodeLength);
  }

  CachedSM50Shader *
  MakeShader(const void *pBytecode, uint32_t BytecodeLength) {
    auto sha1 = Sha1HashState::compute(pBytecode, BytecodeLength);
    {
      std::shared_lock<std::shared_mutex> lock(mutex_shares);
      auto result = shaders_.find(sha1);
      if (result != shaders_.end()) {
        return shaders_.at(sha1).get();
      }
    }
    // the reflection of a shader seen in an earlier process leaves its bytecode unparsed, until a variant of it has to
    // be converted
    ShaderReflection info;
    sm50_shader_t sm50 = nullptr;
    if (!scache_.getReflection(sha1, info)) {
      sm50_error_t err;
      MTL_SHADER_REFLECTION reflection;
      if (SM50Initialize(pBytecode, BytecodeLength, &sm50, &reflection, &err)) {
        ERR("Failed to initialize shader: ", SM50GetErrorMessageString(err));
        SM50FreeError(err);
        return nullptr;
      }
      info = ReadShaderReflection(sm50, reflection);
      scache_.setReflection(sha1, info);
    }
    auto shader = std::make_unique<CachedSM50Shader>(
        this, sm50, sm50 ? std::string_view() : std::string_view((const char *)pBytecode, BytecodeLength), sha1,
        std::move(info)
    );
    {
      std::unique_lock<std::shared_mutex> lock(mutex_shares);
      auto result = shaders_.find(sha1);
      if (result != shaders_.end()) {
        return shaders_.at(sha1).get();
      }
#ifdef MULLION_DEBUG
      shader->bytecode = malloc(BytecodeLength);
      shader->bytecode_length = BytecodeLength;
      memcpy(shader->bytecode, pBytecode, BytecodeLength);
#endif
      return shaders_.emplace(sha1, std::move(shader)).first->second.get();
    }
  }

  // the stage a container's code is of, which each Create call takes its own of (Wine's test_stream_output has a
  // geometry shader made of vertex bytecode refused on Windows)
  std::optional<microsoft::D3D10_SB_TOKENIZED_PROGRAM_TYPE>
  Stage(const void *pBytecode, uint32_t BytecodeLength) {
    using namespace microsoft;
    CDXBCParser parser;
    // Direct3D refuses a container that is not what its hash says before it reads anything else of it
    if (FAILED(parser.ReadDXBC(pBytecode, BytecodeLength)) ||
        memcmp(parser.GetHash(), md5::hashDxbcBinary(pBytecode, BytecodeLength).data.data(), sizeof(DXBCHash)))
      return {};
    auto code = parser.FindNextMatchingBlob(DXBC_GenericShaderEx);
    if (code == DXBC_BLOB_NOT_FOUND)
      code = parser.FindNextMatchingBlob(DXBC_GenericShader);
    if (code == DXBC_BLOB_NOT_FOUND)
      return {};
    auto token = *(const uint32_t *)parser.GetBlob(code);
    auto stage = DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(token);
    auto major = DECODE_D3D10_SB_TOKENIZED_PROGRAM_MAJOR_VERSION(token);
    auto minor = DECODE_D3D10_SB_TOKENIZED_PROGRAM_MINOR_VERSION(token);
    // Microsoft Learn, Specifying Compiler Targets: SM4.0/4.1/5.0 require FL10.0/10.1/11.0; FL9 uses level_9 code
    if (major < 4 || major > 5 || minor > (major == 4 ? 1u : 0u) ||
        (major < 5 && (stage == D3D11_SB_HULL_SHADER || stage == D3D11_SB_DOMAIN_SHADER)))
      return {};
    auto minimum = major == 5 ? D3D_FEATURE_LEVEL_11_0
                   : minor    ? D3D_FEATURE_LEVEL_10_1
                   : (stage == D3D10_SB_VERTEX_SHADER || stage == D3D10_SB_PIXEL_SHADER) &&
                           parser.FindNextMatchingBlob(DXBC_FeatureLevel9Shader) != DXBC_BLOB_NOT_FOUND
                       ? D3D_FEATURE_LEVEL_9_1
                       : D3D_FEATURE_LEVEL_10_0;
    if (device->GetFeatureLevel() < minimum)
      return {};
    return stage;
  }

  virtual HRESULT AddVertexShader(const void *pBytecode,
                                  uint32_t BytecodeLength,
                                  ID3D11VertexShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D10_SB_VERTEX_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (warm_mode_ != warm::Mode::off)
      managed_shader->KeepWarmBytecode({static_cast<const char *>(pBytecode), BytecodeLength});
    if (!ppShader)
      return S_FALSE;
    *ppShader =
        ref(new TShaderBase<ID3D11VertexShader, MTLD3D10VertexShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddPixelShader(const void *pBytecode, uint32_t BytecodeLength,
                                 ID3D11PixelShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D10_SB_PIXEL_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    // SV_InnerCoverage needs conservative rasterization tier 3, which D3D11 here does not report
    // (ConservativeRasterizationTier): a shader the device cannot run is refused
    if (!managed_shader || managed_shader->reflection().PixelShader.InnerCoverage) {
      return E_INVALIDARG;
    }
    if (warm_mode_ != warm::Mode::off)
      managed_shader->KeepWarmBytecode({static_cast<const char *>(pBytecode), BytecodeLength});
    if (!ppShader)
      return S_FALSE;
    *ppShader = ref(new TShaderBase<ID3D11PixelShader, MTLD3D10PixelShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddHullShader(const void *pBytecode, uint32_t BytecodeLength,
                                ID3D11HullShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D11_SB_HULL_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader = ref(new TShaderBase<ID3D11HullShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddDomainShader(const void *pBytecode,
                                  uint32_t BytecodeLength,
                                  ID3D11DomainShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D11_SB_DOMAIN_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader =
        ref(new TShaderBase<ID3D11DomainShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddGeometryShader(const void *pBytecode,
                                    uint32_t BytecodeLength,
                                    ID3D11GeometryShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D10_SB_GEOMETRY_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader =
        ref(new TShaderBase<ID3D11GeometryShader, MTLD3D10GeometryShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddComputeShader(const void *pBytecode,
                                   uint32_t BytecodeLength,
                                   ID3D11ComputeShader **ppShader) override {
    if (Stage(pBytecode, BytecodeLength) != microsoft::D3D11_SB_COMPUTE_SHADER)
      return E_INVALIDARG;
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_INVALIDARG;
    }
    if (!ppShader)
      return S_FALSE;
    *ppShader =
        ref(new TShaderBase<ID3D11ComputeShader>(device, managed_shader));
    return S_OK;
  }

  HRESULT AddInputLayout(const void *pShaderBytecodeWithInputSignature,
                         const D3D11_INPUT_ELEMENT_DESC *pInputElementDesc,
                         UINT NumElements,
                         IMTLD3D11InputLayout **ppInputLayout) override {
    ApplicationCalled();
    std::lock_guard<mullion::mutex> lock(mutex_ia_);
    std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> buffer(NumElements);
    uint32_t num_metal_ia_elements;
    HRESULT hr;
    if (FAILED(hr = ExtractMTLInputLayoutElements(
            device, pShaderBytecodeWithInputSignature, pInputElementDesc,
            NumElements, buffer.data(), &num_metal_ia_elements))) {
      return hr;
    }
    if (!ppInputLayout)
      return S_FALSE;
    buffer.resize(num_metal_ia_elements);
    *ppInputLayout = ref(new MTLD3D11InputLayout(device, GetInputLayout(std::move(buffer))));
    return hr;
  }

  // under mutex_ia_
  ManagedInputLayout
  GetInputLayout(std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> &&buffer) {
    auto it = input_layouts.find(buffer);
    if (it == input_layouts.end()) {
      uint32_t input_slot_mask = 0;
      for (auto &element : buffer) {
        input_slot_mask |= 1u << element.Slot;
      }
      auto layout = std::make_unique<CachedInputLayout>(std::vector(buffer), input_slot_mask);
      it = input_layouts.emplace(std::move(buffer), std::move(layout)).first;
    }
    return it->second.get();
  }

  HRESULT
  AddStreamOutputLayout(const void *pShaderBytecode, UINT BytecodeLength, UINT NumEntries,
                        const D3D11_SO_DECLARATION_ENTRY *pEntries,
                        UINT NumStrides, const UINT *pStrides,
                        UINT RasterizedStream,
                        IMTLD3D11StreamOutputLayout **ppSOLayout) override {
    using namespace microsoft;
    MTL_STREAM_OUTPUT_DESC desc{};
    // the bytecode is the geometry shader, or the stage whose output goes out without one
    auto stage = Stage(pShaderBytecode, BytecodeLength);
    if (!stage || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_0)
      return E_INVALIDARG;
    if (*stage == D3D10_SB_GEOMETRY_SHADER && !(desc.GeometryShader = CreateShader(pShaderBytecode, BytecodeLength)))
      return E_INVALIDARG;
    if (HRESULT hr = ExtractStreamOutputElements(
            pShaderBytecode, std::span(pEntries, NumEntries), std::span(pStrides, NumStrides), desc.Elements
        );
        FAILED(hr))
      return hr;
    for (unsigned i = 0; i < std::min<UINT>(NumStrides, std::size(desc.Strides)); i++)
      desc.Strides[i] = pStrides[i];
    // a slot without a stride takes what its elements, each a component, take
    for (auto &element : desc.Elements)
      if (element.output_slot >= NumStrides)
        desc.Strides[element.output_slot] =
            std::max<uint32_t>(desc.Strides[element.output_slot], element.offset + sizeof(uint32_t));
    desc.RasterizedStream = RasterizedStream;
    std::lock_guard<mullion::mutex> lock(mutex_so_);
    return so_layouts.CreateStateObject(&desc, ppSOLayout);
  };

  HRESULT AddBlendState(const D3D11_BLEND_DESC1 *pBlendDesc,
                        IMTLD3D11BlendState **ppBlendState) override {
    ApplicationCalled();
    return blend_states.CreateStateObject(pBlendDesc, ppBlendState);
  }

  void GetGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc,
                           MTLCompiledGraphicsPipeline **ppPipeline) override {
    std::lock_guard<mullion::mutex> lock(mutex_);

    auto iter = pipelines_.find(*pDesc);
    *ppPipeline = iter != pipelines_.end() ? iter->second.get() : MakeGraphicsPipeline(pDesc, task_lane::normal);
    if (warm_mode_ == warm::Mode::off || !warm::Recordable(*pDesc))
      return;
    auto pipeline = static_cast<DemandedGraphicsPipeline *>(*ppPipeline);
    if (pipeline->used_ms)
      return;
    pipeline->used_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - created_).count();
    used_pipelines_.push_back(pipeline);
    // it may be among those made ahead, and not have its turn yet
    if (!pipeline->GetIsDone())
      scheduler_.raise(pipeline->pipeline.get(), task_lane::normal);
  }

  // one that is not there yet, under mutex_
  MTLCompiledGraphicsPipeline *
  MakeGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc, task_lane lane) {
    PipelineRequest request(lane);
    auto [iter, inserted] = pipelines_.insert({*pDesc, CreateGraphicsPipeline(device, pDesc)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated graphics pipeline");
    } else {
      iter->second->description = &iter->first;
      SubmitPipeline<MTL_COMPILED_GRAPHICS_PIPELINE, bool>(iter->second, request);
    }
    return iter->second.get();
  }

  void GetGeometryPipeline(
      MTL_GRAPHICS_PIPELINE_DESC *pDesc,
      MTLCompiledGeometryPipeline **ppPipeline) override {
    std::lock_guard<mullion::mutex> lock(mutex_gs_);

    if (auto iter = pipelines_gs_.find(*pDesc); iter != pipelines_gs_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    PipelineRequest request(task_lane::normal);
    auto [iter, inserted] = pipelines_gs_.insert({*pDesc, CreateGeometryPipeline(device, pDesc)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated geometry pipeline");
    } else {
      iter->second->description = &iter->first;
      SubmitPipeline<MTL_COMPILED_GRAPHICS_PIPELINE, bool>(iter->second, request);
    }
    *ppPipeline = iter->second.get();
  }

  void GetTessellationPipeline(MTL_GRAPHICS_PIPELINE_DESC * pDesc,
                                   MTLCompiledTessellationMeshPipeline *
                                       *ppPipeline) override {
    std::lock_guard<mullion::mutex> lock(mutex_ts_);

    if (auto iter = pipelines_ts_.find(*pDesc); iter != pipelines_ts_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    PipelineRequest request(task_lane::normal);
    auto [iter, inserted] = pipelines_ts_.insert({*pDesc, CreateTessellationMeshPipeline(device, pDesc)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated tessellation pipeline");
    } else {
      iter->second->description = &iter->first;
      SubmitPipeline<MTL_COMPILED_TESSELLATION_MESH_PIPELINE, bool>(iter->second, request);
    }
    *ppPipeline = iter->second.get();
  }

  void GetComputePipeline(MTL_COMPUTE_PIPELINE_DESC *pDesc,
                                  MTLCompiledComputePipeline **ppPipeline) override {
   std::lock_guard<mullion::mutex> lock(mutex_cs_);

    if (auto iter = pipelines_cs_.find(pDesc->ComputeShader); iter != pipelines_cs_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    PipelineRequest request(task_lane::normal);
    auto [iter, inserted] = pipelines_cs_.insert({pDesc->ComputeShader, CreateComputePipeline(device, pDesc->ComputeShader)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated compute pipeline");
    } else {
      SubmitPipeline<MTL_COMPILED_COMPUTE_PIPELINE>(iter->second, request);
    }
    *ppPipeline = iter->second.get();
  }

public:
  PipelineCache(MTLD3D11Device *pDevice) :
      scache_(ShaderCache::getInstance(pDevice->GetMullionDevice().metalVersion())),
      device(pDevice),
      blend_states(pDevice),
      so_layouts(pDevice) {};

  ~PipelineCache() {
    if (!warm_thread_.joinable())
      return;
    // it has ended with the process, as the scheduler's workers have, one perhaps with a lock held
    if (this_thread::isInModuleDetachment()) {
      warm_thread_.detach();
      return;
    }
    {
      std::lock_guard<mullion::mutex> lock(warm_mutex_);
      warm_stop_.store(true);
    }
    warm_cond_.notify_all();
    warm_thread_.join();
  }
};

std::unique_ptr<MTLD3D11PipelineCacheBase>
InitializePipelineCache(MTLD3D11Device *device) {
  return std::make_unique<PipelineCache>(device);
}

}; // namespace mullion