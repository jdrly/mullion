// contract: the recipe of an ordinary graphics or compute pipeline, recorded at a draw, gives that pipeline's
// description again from another process's objects: equal, with the same hash, and never one the draw would not have
// had. it survives the store and a seed whole; a seed that is damaged anywhere is refused; the sampler emulations a
// shader leaves out are computed anew by the build that replays, which builds nothing it would have to guess for
// (UnneededEmulations); index buffers don't split ordinary pipelines (FinalizeCurrentRenderPipeline); and a
// replay builds each recipe whose shaders it was given once, on the workers' bulk lane (d3d11_pipeline_replay.hpp).
// the device is a fake here, its scheduler, its blend states' comparison and the bridge's store are the real ones
#include "util_win32_compat.h"
// what the host's Direct3D headers leave out
constexpr unsigned D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT = 32, D3D11_CLIP_OR_CULL_DISTANCE_COUNT = 8;
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
DWORD GetCurrentThreadId();
#define THREAD_PRIORITY_BELOW_NORMAL -1
#define GetCurrentThread() nullptr
#define SetThreadPriority(thread, priority) (void)0
#include "../../src/d3d11/d3d11_pipeline_replay.cpp"
#include "mullion_tasks.hpp"
#include "../../src/winemetal/unix/mullion_recipes.h"
#include "stub_diag.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <thread>

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

using namespace mullion;
using namespace mullion::replay;
using namespace microsoft;

// the bridge: a journal is a recipe_store, data a string, and no object is counted
static std::string folder;
static recipe_store opened[1];
obj_handle_t
RecipeJournal_alloc_init(const char *path) {
  recipe_store_init(opened, path);
  return obj_handle_t(opened);
}
void
RecipeJournal_merge(obj_handle_t journal, const void *batch, uint64_t length) {
  EXPECT(recipe_store_merge(reinterpret_cast<recipe_store *>(journal), batch, length, 1));
}
static std::string rows;
obj_handle_t
RecipeJournal_load(obj_handle_t journal) {
  rows.clear();
  EXPECT(recipe_store_load(
      reinterpret_cast<recipe_store *>(journal),
      [](void *, const void *bytes, size_t size) { rows.append(static_cast<const char *>(bytes), size); }, nullptr
  ));
  return obj_handle_t(&rows);
}
uint64_t
DispatchData_getBytes(obj_handle_t, void *buffer, uint64_t size) {
  if (size)
    memcpy(buffer, rows.data(), std::min<uint64_t>(size, rows.size()));
  return rows.size();
}
bool
WMTStoreFlush(obj_handle_t) {
  return true;
}
void
NSObject_retain(obj_handle_t) {}
void
NSObject_release(obj_handle_t) {}
bool
WMTSetThreadQoS(uint32_t) {
  return true;
}
std::string
mullion::ShaderCacheDirectory() {
  return folder;
}
void
mullion::Logger::debug(const std::string &) {}

namespace mullion {
#define PART_SHADER
#include "d3d11_parts.hpp"
#undef PART_SHADER

class TestShader final : public Shader {
  ShaderIdentity identity_;

public:
  TestShader(const ShaderIdentity &identity, const MTL_SHADER_REFLECTION &reflection)
      : Shader(ShaderReflection{reflection, {}}), identity_(identity) {}
  sm50_shader_t handle() override { return nullptr; }
  CompiledShader *get_shader(ShaderVariant) override { return nullptr; }
  const ShaderIdentity &identity() override { return identity_; }
  void dump() override {}
  WMT::Reference<WMT::DispatchData> find_cached_variant(Sha1Digest &) override { return {}; }
  void update_cached_variant(Sha1Digest &, WMT::DispatchData) override {}
};

struct TestLayout final : InputLayout {
  MTL_INPUT_LAYOUT_DESC elements;
  uint32_t slots = 0;
  Sha1Digest digest{};
  explicit TestLayout(MTL_INPUT_LAYOUT_DESC made) : elements(std::move(made)) {
    for (auto &element : elements)
      slots |= 1u << element.Slot;
  }
  uint32_t input_slot_mask() override { return slots; }
  uint32_t
  input_layout_element(MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC **to) override {
    *to = elements.data();
    return uint32_t(elements.size());
  }
  Sha1Digest &sha1() override { return digest; }
};

static D3D11_BLEND_DESC1
Normalized(const D3D11_BLEND_DESC1 *pBlendStateDesc) {
#define PART_BLEND_STATE_NORMALIZED
#include "d3d11_parts.hpp"
#undef PART_BLEND_STATE_NORMALIZED
  return desc_normalized;
}

class MTLD3D11BlendState final : public IMTLD3D11BlendState {
  const D3D11_BLEND_DESC1 desc_;
  uint64_t target_words_[8], flags_word_;

public:
  explicit MTLD3D11BlendState(const D3D11_BLEND_DESC1 &desc) : desc_(Normalized(&desc)) {
#define PART_BLEND_STATE_WORDS
#include "d3d11_parts.hpp"
#undef PART_BLEND_STATE_WORDS
  }
#define PART_BLEND_STATE
#include "d3d11_parts.hpp"
#undef PART_BLEND_STATE
  HRESULT QueryInterface(REFIID, void **) override { return E_NOINTERFACE; }
  ULONG AddRef() override { return 1; }
  ULONG Release() override { return 1; }
  void GetDevice(ID3D11Device **) override {}
  HRESULT GetPrivateData(REFGUID, UINT *, void *) override { return E_NOTIMPL; }
  HRESULT SetPrivateData(REFGUID, UINT, const void *) override { return E_NOTIMPL; }
  HRESULT SetPrivateDataInterface(REFGUID, const IUnknown *) override { return E_NOTIMPL; }
  void GetDesc(D3D11_BLEND_DESC *) override {}
  void GetDesc1(D3D11_BLEND_DESC1 *desc) override { *desc = desc_; }
  bool IsDualSourceBlending() override { return false; }
  bool IsAlphaToCoverage() override { return desc_.AlphaToCoverageEnable; }
  std::array<SM50_SHADER_BLEND, 8>
  SetupMetalPipelineDescriptor(WMTRenderPipelineBlendInfo *, uint32_t, uint32_t) override {
    return {};
  }
};

template <> struct task_trait<ThreadpoolWork *> {
  ThreadpoolWork *run_task(ThreadpoolWork *task) { return task->RunThreadpoolWork(); }
  bool get_done(ThreadpoolWork *task) { return task->GetIsDone(); }
  void set_done(ThreadpoolWork *task) { task->SetIsDone(true); }
};
} // namespace mullion

using Desc = MTL_GRAPHICS_PIPELINE_DESC;
static const std::hash<Desc> kHash;
static const std::equal_to<Desc> kEqual;

// a program's shaders by what they are made of
struct Bytecode {
  std::string bytes;
  uint32_t stage;
  MTL_SHADER_REFLECTION reflection{};
  ShaderIdentity
  identity() const {
    return {stage, uint32_t(bytes.size()), Sha1HashState::compute(bytes.data(), bytes.size()),
            Sha256(bytes.data(), bytes.size())};
  }
};
static std::vector<Bytecode> vertex, pixel, compute;

static void
MakeShaders() {
  for (int i = 0; i < 6; i++) {
    MTL_SHADER_REFLECTION reflection{};
    reflection.SamplerSlotMask = i % 2 ? 0x11 << i : 0;
    vertex.push_back({"vertex shader " + std::to_string(i), D3D10_SB_VERTEX_SHADER, reflection});
    compute.push_back({"compute shader " + std::to_string(i), D3D11_SB_COMPUTE_SHADER, reflection});
    Bytecode ps{"pixel shader " + std::to_string(i), D3D10_SB_PIXEL_SHADER};
    ps.reflection.PixelShader.ImplicitSamplers = 0x0f0f >> i;
    ps.reflection.PixelShader.BiasedSamplers = i % 2 ? 0 : 0x11 << i;
    ps.reflection.SamplerSlotMask =
        ps.reflection.PixelShader.ImplicitSamplers | ps.reflection.PixelShader.BiasedSamplers | (i % 3 ? 0 : 0x8000);
    pixel.push_back(ps);
  }
}

// a device's objects, each made once for what it is made of, and its pipelines, as PipelineCache keeps them
class TestDevice final : public PipelineReplay::Builder {
public:
  struct Pipeline final : ThreadpoolWork {
    std::atomic_bool done = false;
    std::atomic<unsigned> runs = 0;
    bool fails = false;
    ThreadpoolWork *
    RunThreadpoolWork() override {
      runs++;
      return this;
    }
    bool GetIsDone() override { return done; }
    void SetIsDone(bool state) override { done = state; }
  };
  std::map<std::string, std::unique_ptr<TestShader>> shaders;
  std::mutex shaders_mutex;
  std::unordered_map<MTL_INPUT_LAYOUT_DESC, std::unique_ptr<TestLayout>> layouts;
  std::vector<std::unique_ptr<MTLD3D11BlendState>> blends;
  std::mutex mutex;
  std::unordered_map<Desc, std::unique_ptr<Pipeline>> pipelines;
  std::unordered_map<MTL_COMPUTE_PIPELINE_DESC, std::unique_ptr<Pipeline>> compute_pipelines;
  std::vector<uint32_t> order; // the pipelines' sample masks as they were made
  uint32_t fails = 0;          // the sample mask of one that Metal refuses
  PipelineReplay replay{*this};
  task_scheduler<ThreadpoolWork *> scheduler;

  ManagedShader
  Shader(const Bytecode &code) {
    std::lock_guard lock(shaders_mutex);
    auto &shader = shaders[code.bytes];
    if (!shader)
      shader = std::make_unique<TestShader>(code.identity(), code.reflection);
    return shader.get();
  }
  ManagedInputLayout
  Layout(const MTL_INPUT_LAYOUT_DESC &elements) {
    auto &layout = layouts[elements];
    if (!layout)
      layout = std::make_unique<TestLayout>(elements);
    return layout.get();
  }
  IMTLD3D11BlendState *
  Blend(const D3D11_BLEND_DESC1 &desc) {
    return blends.emplace_back(std::make_unique<MTLD3D11BlendState>(desc)).get();
  }

  static const Bytecode *
  Find(const ShaderIdentity &identity) {
    for (auto *codes : {&vertex, &pixel, &compute})
      for (auto &code : *codes)
        if (code.identity() == identity)
          return &code;
    return nullptr;
  }
  ManagedShader
  Known(const ShaderIdentity &identity) {
    auto code = Find(identity);
    std::lock_guard lock(shaders_mutex);
    auto shader = code ? shaders.find(code->bytes) : shaders.end();
    return shader != shaders.end() ? shader->second.get() : nullptr;
  }
  bool HasShader(const ShaderIdentity &shader) override { return Known(shader); }
  bool
  AddShader(const void *bytecode, const ShaderIdentity &identity) override {
    auto code = Find(identity);
    EXPECT(code && !memcmp(code->bytes.data(), bytecode, identity.byte_length));
    return Shader(*code);
  }
  bool
  DescribeRecipe(const Recipe &recipe, Desc &desc) override {
    return Describe(recipe, Known(recipe.shader), recipe.pixel ? Known(*recipe.pixel) : nullptr,
                    recipe.layout ? Layout(recipe.layout->second) : nullptr, Blend(recipe.blend), desc);
  }
  ThreadpoolWork *
  BuildGraphics(Desc &desc) override {
    std::lock_guard lock(mutex);
    auto &pipeline = pipelines[desc];
    if (!pipeline) {
      pipeline = std::make_unique<Pipeline>();
      pipeline->fails = fails && desc.SampleMask == fails;
      order.push_back(desc.SampleMask);
      scheduler.submit_bulk(pipeline.get(), true);
    }
    return pipeline.get();
  }
  bool
  DescribeRecipe(const Recipe &recipe, MTL_COMPUTE_PIPELINE_DESC &desc) override {
    return Describe(recipe, Known(recipe.shader), desc);
  }
  ThreadpoolWork *
  BuildCompute(MTL_COMPUTE_PIPELINE_DESC &desc) override {
    std::lock_guard lock(mutex);
    auto &pipeline = compute_pipelines[desc];
    if (!pipeline) {
      pipeline = std::make_unique<Pipeline>();
      scheduler.submit_bulk(pipeline.get(), true);
    }
    return pipeline.get();
  }
  bool
  Succeeded(ThreadpoolWork *pipeline, bool) override {
    auto made = static_cast<Pipeline *>(pipeline);
    EXPECT(made->done && made->runs == 1);
    return !made->fails;
  }
  void SubmitReplay(ThreadpoolWork *work) override { scheduler.submit_bulk(work); }

  MULLION_PREWARM_PROGRESS
  Finish() {
    MULLION_PREWARM_PROGRESS progress{};
    for (int i = 0; i < 20000; i++) {
      replay.Progress(progress);
      if (!progress.Pending)
        return progress;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT(!"finished");
    return progress;
  }
};

static std::mt19937 random_{720};
static uint32_t
Below(uint32_t limit) {
  return random_() % limit;
}

static D3D11_BLEND_DESC1
RandomBlend() {
  D3D11_BLEND_DESC1 desc{};
  desc.AlphaToCoverageEnable = Below(4) ? 0 : 5;
  desc.IndependentBlendEnable = Below(2);
  bool logic = !desc.IndependentBlendEnable && !Below(3);
  // also what is left without effect differs
  for (auto &target : desc.RenderTarget) {
    auto factor = [] {
      static constexpr int kFactors[] = {1, 2, 5, 6, 11, 14, 16, 19};
      return D3D11_BLEND(kFactors[Below(8)]);
    };
    target = {logic ? 0 : BOOL(Below(3)), logic, factor(), factor(), D3D11_BLEND_OP(1 + Below(5)), factor(), factor(),
              D3D11_BLEND_OP(1 + Below(5)), D3D11_LOGIC_OP(Below(16)), UINT8(Below(2) ? 15 : Below(16))};
  }
  return desc;
}

static uint64_t
RandomSampler() {
  return uint64_t(Below(3)) << SM50_SAMPLER_METADATA_REDUCTION | uint64_t(Below(17)) << SM50_SAMPLER_METADATA_ANISOTROPY |
         (Below(2) ? Below(0x10000) : 0) | uint64_t(Below(8)) << SM50_SAMPLER_METADATA_COMPARE |
         uint64_t(Below(4)) << SM50_SAMPLER_METADATA_MIN_LINEAR |
         // the fields around them, which no recipe keeps
         1ull << SM50_SAMPLER_METADATA_MIP_LINEAR | 31ull << SM50_SAMPLER_METADATA_ADDRESS;
}

// binds samplers to half the slots of a stage, and gives what its shader leaves out with them
static SM50_SHADER_FLAG
RandomSamplers(ManagedShader shader, SamplerFacts &samplers) {
  if (!shader)
    return kSamplerEmulations;
  SamplerEmulation emulation;
  samplers.used = shader->reflection().SamplerSlotMask;
  for (uint32_t slot = 0; slot < 16; slot++)
    if (Below(2)) {
      auto metadata = RandomSampler();
      samplers.bind(slot, metadata);
      emulation.bind(slot, metadata);
    }
  return emulation.unneeded(shader->reflection(), shader->identity().stage == D3D10_SB_PIXEL_SHADER);
}

struct Drawn {
  Desc desc;
  SamplerFacts samplers, pixel_samplers;
};

// what InitializeGraphicsPipelineDesc can make of an ordinary draw
static Drawn
RandomDraw(TestDevice &device) {
  Desc desc{};
  desc.GSPassthrough = ~0u;
  desc.IndexBufferFormat = SM50_INDEX_BUFFER_FORMAT_NONE;
  desc.VertexShader = device.Shader(vertex[Below(vertex.size())]);
  desc.RasterizationEnabled = Below(8);
  if (desc.RasterizationEnabled && Below(6))
    desc.PixelShader = device.Shader(pixel[Below(pixel.size())]);
  if (Below(5)) {
    MTL_INPUT_LAYOUT_DESC elements;
    for (uint32_t i = 0, count = Below(4); i < count; i++) {
      static constexpr uint32_t kFormats[] = {1, 31, 42, 45, 55, 0x100, 0x101};
      elements.push_back({i, Below(3) ? 0 : Below(32), i * 12, kFormats[Below(7)], D3D11_INPUT_CLASSIFICATION(Below(2)),
                          Below(3)});
    }
    desc.InputLayout = device.Layout(elements);
  }
  desc.BlendState = device.Blend(RandomBlend());
  desc.NumColorAttachments = Below(9);
  for (uint32_t i = 0; i < desc.NumColorAttachments; i++) {
    static constexpr WMTPixelFormat kFormats[] = {WMTPixelFormatInvalid, WMTPixelFormatBGRA8Unorm,
                                                  WMTPixelFormatBGRX8Unorm, WMTPixelFormatBGRA4Unorm};
    desc.ColorAttachmentFormats[i] = kFormats[Below(4)];
  }
  desc.DepthFormat = Below(2) ? WMTPixelFormatDepth32Float_Stencil8 : WMTPixelFormatInvalid;
  desc.StencilFormat = Below(2) ? WMTPixelFormatDepth32Float_Stencil8 : WMTPixelFormatInvalid;
  desc.DepthUnorm24 = Below(2);
  desc.TopologyClass = WMTPrimitiveTopologyClass(Below(4));
  desc.SampleCount = uint8_t(1 << Below(4));
  desc.SampleMask = Below(2) ? ~0u : random_();
  desc.CenteredSamples = Below(2);
  desc.SingleRasterSample = Below(2);
  desc.PairedSamples = Below(2);
  desc.ClipDistances = Below(9);

  Drawn drawn;
  desc.UnneededVertexEmulations = RandomSamplers(desc.VertexShader, drawn.samplers);
  desc.UnneededGeometryEmulations = kSamplerEmulations;
  desc.UnneededPixelEmulations = RandomSamplers(desc.PixelShader, drawn.pixel_samplers);
  drawn.desc = desc;
  return drawn;
}

static std::optional<Recipe>
RecipeOf(const Drawn &drawn) {
  return RecipeOf(drawn.desc, drawn.samplers, drawn.pixel_samplers);
}

struct Dispatched {
  MTL_COMPUTE_PIPELINE_DESC desc;
  SamplerFacts samplers;
};

static Dispatched
RandomDispatch(ManagedShader shader) {
  Dispatched dispatched{};
  dispatched.desc = {shader, RandomSamplers(shader, dispatched.samplers)};
  return dispatched;
}

static bool
Same(const Recipe &a, const Recipe &b) {
  return StoreBatch(a) == StoreBatch(b);
}

static std::string
Name(const Recipe &recipe) {
  return AsString(KeyOf(recipe));
}

static std::optional<std::vector<Recipe>>
Read(const std::string &seed) {
  return ReadSeed(seed, Sha256(seed.data(), seed.size()));
}

static void
RoundTrip() {
  // the game's process draws, another one has objects of its own
  TestDevice game, helper;
  for (auto *codes : {&vertex, &pixel, &compute})
    for (auto &code : *codes)
      helper.Shader(code);
  std::vector<Drawn> draws;
  std::unordered_map<Desc, std::string> named;
  std::vector<Recipe> recipes;
  std::unordered_map<std::string, size_t> places;
  auto &store = RecipeStore::getInstance();
  EXPECT(store.path() == folder + "recipes_d3d11.db");
  // a prewarm without a recipe leaves nothing that looks like one that had some
  {
    TestDevice device;
    MULLION_PREWARM_PROGRESS progress{.Size = sizeof(progress)};
    device.replay.Progress(progress);
    EXPECT(!progress.Recipes && !device.replay.Enqueue() && store.flush() && access(store.path().c_str(), F_OK));
  }
  for (int i = 0; i < 1500; i++) {
    draws.push_back(RandomDraw(game));
    auto recipe = RecipeOf(draws.back());
    EXPECT(recipe && !recipe->compute());
    auto name = Name(*recipe);
    // a name is a pipeline's: the same one for equal descriptions and for no others
    auto [known, added] = named.emplace(draws.back().desc, name);
    EXPECT(known->second == name && added == places.emplace(name, recipes.size()).second);
    if (!added)
      continue;
    recipes.push_back(*recipe);
    store.record(recipe);
  }
  EXPECT(recipes.size() > 1000);
  for (auto &code : compute) {
    std::unordered_map<MTL_COMPUTE_PIPELINE_DESC, std::string> dispatched;
    for (int i = 0; i < 50; i++) {
      auto [desc, samplers] = RandomDispatch(game.Shader(code));
      auto recipe = RecipeOf(desc, samplers);
      EXPECT(recipe.compute() && recipe.shader == code.identity());
      MTL_COMPUTE_PIPELINE_DESC again{};
      EXPECT(game.DescribeRecipe(recipe, again) && again == desc);
      auto [known, added] = dispatched.emplace(desc, Name(recipe));
      EXPECT(known->second == Name(recipe) && added == places.emplace(Name(recipe), recipes.size()).second);
      if (!added)
        continue;
      recipes.push_back(recipe);
      store.record(recipe);
    }
    // a minimum, a point comparison, both or none, where it has a sampler
    EXPECT(dispatched.size() == (code.reflection.SamplerSlotMask ? 4 : 1));
  }
  EXPECT(!store.unrecorded());

  auto stored = store.load();
  auto seeded = Read(WriteSeed(recipes));
  EXPECT(stored.size() == recipes.size() && seeded && seeded->size() == recipes.size());
  for (size_t i = 0; i < recipes.size(); i++)
    EXPECT(Same((*seeded)[i], recipes[i]));
  EXPECT(WriteSeed(*seeded) == WriteSeed(recipes));
  std::set<std::string> seen;
  for (auto &recipe : stored) {
    auto name = Name(recipe);
    EXPECT(places.contains(name) && seen.insert(name).second && Same(recipe, recipes[places[name]]));
  }

  for (auto &draw : draws) {
    auto &recipe = recipes[places[Name(*RecipeOf(draw))]];
    // the game asks for the pipeline that was replayed in its own process
    Desc again{};
    EXPECT(game.DescribeRecipe(recipe, again));
    EXPECT(kEqual(again, draw.desc) && kHash(again) == kHash(draw.desc));
    // and another process's description is the same but for whose objects it names
    Desc other{};
    EXPECT(helper.DescribeRecipe(recipe, other));
    auto back = RecipeOf(other, recipe.samplers, recipe.pixel_samplers);
    EXPECT(back && Same(*back, recipe));
    EXPECT(!other.InputLayout == !draw.desc.InputLayout && !other.PixelShader == !draw.desc.PixelShader);
  }

  // whether anything is rasterized reaches the hash as it does the comparison
  auto on = draws[0].desc, off = on;
  off.RasterizationEnabled = !on.RasterizationEnabled;
  EXPECT(!kEqual(on, off) && kHash(on) != kHash(off));
}

static void
OthersHaveNone() {
  TestDevice device;
  Drawn draw;
  do
    draw = RandomDraw(device);
  while (!draw.desc.PixelShader);
  EXPECT(RecipeOf(draw));
  auto none = [&](auto change) {
    auto changed = draw;
    change(changed.desc);
    return !RecipeOf(changed);
  };
  auto shader = draw.desc.VertexShader;
  EXPECT(none([&](Desc &d) { d.HullShader = shader; }) && none([&](Desc &d) { d.DomainShader = shader; }));
  EXPECT(none([&](Desc &d) { d.GeometryShader = shader; }) && none([&](Desc &d) { d.GSPassthrough = 0; }));
  EXPECT(none([](Desc &d) { d.SOLayout = reinterpret_cast<IMTLD3D11StreamOutputLayout *>(8); }));
  EXPECT(none([](Desc &d) { d.IndexBufferFormat = SM50_INDEX_BUFFER_FORMAT_UINT16; }));
  EXPECT(none([](Desc &d) { d.PipelineStatistics = true; }) && none([](Desc &d) { d.ForcedSamples = 4; }));
  EXPECT(none([](Desc &d) { d.PassThrough = true; }) && none([](Desc &d) { d.InputPrimitive = 1; }));
  EXPECT(none([](Desc &d) { d.QuadLines = true; }) && none([](Desc &d) { d.DiamondLines = true; }));
  EXPECT(none([](Desc &d) { d.DepthBias = true; }) && none([](Desc &d) { d.GSStripTopology = true; }));
}

// the replaying build's converter reflects the shader anew, and can use slots or have emulations the recording one
// knew nothing of
static void
Emulations() {
  constexpr auto kMinMax = SM50_SHADER_FLAG_NO_MINMAX_FILTER, kBiased = SM50_SHADER_FLAG_NO_ANISO_BIAS,
                 kPoint = SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO;
  constexpr auto without = [](SM50_SHADER_FLAG needed) { return SM50_SHADER_FLAG(kSamplerEmulations & ~needed); };
  auto metadata = [](uint64_t reduction, uint64_t anisotropy, uint16_t bias, uint64_t compare = 0) {
    return reduction << SM50_SAMPLER_METADATA_REDUCTION | anisotropy << SM50_SAMPLER_METADATA_ANISOTROPY | bias |
           compare << SM50_SAMPLER_METADATA_COMPARE;
  };
  auto shader = [](uint32_t implicit, uint32_t biased, uint32_t others = 0) {
    MTL_SHADER_REFLECTION ps{};
    ps.SamplerSlotMask = implicit | biased | others;
    ps.PixelShader.ImplicitSamplers = implicit;
    ps.PixelShader.BiasedSamplers = biased;
    return ps;
  };
  Recipe recipe;
  recipe.known_emulations = kSamplerEmulations;
  recipe.pixel_samplers.used = 0b1111;
  recipe.pixel_samplers.bind(0, metadata(0, 16, 0));
  recipe.pixel_samplers.bind(1, metadata(1, 1, 5));
  recipe.pixel_samplers.bind(3, metadata(0, 1, 0, WMTCompareFunctionNotEqual));
  recipe.pixel_samplers.bind(5, metadata(1, 16, 5)); // no slot of the shader's
  EXPECT(recipe.pixel_samplers.bound == 0b1011 && !recipe.pixel_samplers.metadata[5]);

  auto unneeded = [&](const MTL_SHADER_REFLECTION &ps) { return UnneededEmulations(recipe, ps, true); };
  EXPECT(unneeded(shader(0b001, 0)) == kSamplerEmulations);
  // what the recording build computed doesn't count: this one finds the shader's own bias in slot 0
  EXPECT(unneeded(shader(0, 0b001)) == without(kBiased));
  EXPECT(unneeded(shader(0b011, 0)) == without(kMinMax));
  EXPECT(unneeded(shader(0b1000, 0)) == without(kPoint));
  EXPECT(unneeded(shader(0b1010, 0b001)) == SM50_SHADER_FLAG(0));
  // a slot that had no sampler needs nothing
  EXPECT(unneeded(shader(0b100, 0b100)) == kSamplerEmulations);
  // one the recording build didn't look at can need any
  EXPECT(!unneeded(shader(0b10000, 0)) && !unneeded(shader(0, 0, 0b10000)));
  // the vertex shader's are its own
  EXPECT(!UnneededEmulations(recipe, shader(0, 0, 0b010), false));
  EXPECT(UnneededEmulations(recipe, shader(0, 0), false) == kSamplerEmulations);
  std::swap(recipe.samplers, recipe.pixel_samplers);
  EXPECT(UnneededEmulations(recipe, shader(0, 0, 0b1010), false) == kBiased && !unneeded(shader(0, 0, 0b010)));
  std::swap(recipe.samplers, recipe.pixel_samplers);

  // the recording build had no such emulation: only a shader that can't need it is known
  recipe.known_emulations = SM50_SHADER_FLAG(kMinMax | kPoint);
  EXPECT(!unneeded(shader(0b001, 0)) && !unneeded(shader(0, 0b100)));
  EXPECT(unneeded(shader(0, 0, 0b001)) == kSamplerEmulations && unneeded(shader(0, 0, 0b010)) == without(kMinMax));
  recipe.known_emulations = SM50_SHADER_FLAG(kMinMax | kBiased);
  EXPECT(!unneeded(shader(0, 0, 0b001)));
  EXPECT(unneeded(shader(0, 0)) == kSamplerEmulations);

  // which bits a record knows survives it; its facts are no part of its name, what they led to is
  TestDevice device;
  Drawn draw;
  do
    draw = RandomDraw(device);
  while (!draw.desc.PixelShader || draw.desc.UnneededPixelEmulations != kSamplerEmulations ||
         draw.desc.UnneededVertexEmulations != kSamplerEmulations || !draw.samplers.bound);
  auto recorded = *RecipeOf(draw);
  recorded.known_emulations = recorded.unneeded_emulations = recorded.unneeded_pixel_emulations = kMinMax;
  auto read = Read(WriteSeed({recorded}));
  EXPECT(read && (*read)[0].known_emulations == kMinMax && Same((*read)[0], recorded));
  Desc desc;
  EXPECT(!device.DescribeRecipe(recorded, desc));
  auto facts = recorded, flags = recorded, pixel_flags = recorded;
  facts.samplers = facts.pixel_samplers = {};
  flags.unneeded_emulations = {};
  pixel_flags.unneeded_pixel_emulations = {};
  EXPECT(Name(facts) == Name(recorded) && Name(flags) != Name(recorded));
  EXPECT(Name(pixel_flags) != Name(recorded) && Name(pixel_flags) != Name(flags));
}

// a row of schema 1, whose builds left nothing out of a vertex shader and kept less of the pixel shader's samplers
static void
FirstSchema() {
  TestDevice device;
  Drawn draw;
  do
    draw = RandomDraw(device);
  while (!draw.desc.PixelShader);
  auto recipe = *RecipeOf(draw);
  recipe.known_emulations = SM50_SHADER_FLAG(SM50_SHADER_FLAG_NO_MINMAX_FILTER | SM50_SHADER_FLAG_NO_ANISO_BIAS);
  recipe.unneeded_pixel_emulations = SM50_SHADER_FLAG(recipe.unneeded_pixel_emulations & recipe.known_emulations);
  recipe.unneeded_emulations = {};
  recipe.samplers = {};
  for (auto &metadata : recipe.pixel_samplers.metadata)
    metadata &= kReduction | kAnisotropy | kBias;
  auto rows = StoreBatch(recipe);
  size_t last = 0, size = 0;
  for (size_t at = 0; at < rows.size(); at += sizeof(recipe_row) + size) {
    last = at;
    size = Reader{std::string_view(rows).substr(at + offsetof(recipe_row, size))}.u32();
  }
  constexpr size_t kAdded = 2 * 4 + 16 * 4;
  EXPECT(size == 281 + kAdded && rows.substr(rows.size() - kAdded) == std::string(kAdded, '\0'));
  rows.resize(rows.size() - kAdded);
  Writer row;
  row.u32(uint32_t(size - kAdded));
  rows.replace(last + offsetof(recipe_row, size), 4, row.bytes);
  auto read = ReadStore(rows);
  EXPECT(read.size() == 1 && Same(read[0], recipe));
  // it is built where neither shader has a sampler
  Desc desc;
  EXPECT(device.DescribeRecipe(read[0], desc) ==
         !(draw.desc.VertexShader->reflection().SamplerSlotMask | draw.desc.PixelShader->reflection().SamplerSlotMask));
}

static void
Seeds() {
  TestDevice device;
  auto [dispatch_desc, dispatch_samplers] = RandomDispatch(device.Shader(compute[1]));
  std::vector<Recipe> recipes{RecipeOf(dispatch_desc, dispatch_samplers)};
  while (recipes.size() < 6)
    if (auto draw = RandomDraw(device); draw.desc.PixelShader && draw.desc.InputLayout)
      recipes.push_back(*RecipeOf(draw));
  const auto seed = WriteSeed(recipes);
  EXPECT(seed.starts_with("MULLD11S") && Read(seed));
  EXPECT(Read(WriteSeed({})) && Read(WriteSeed({}))->empty());

  // makes a changed seed's inner digest right again, so that what it says is looked at
  auto sealed = [](std::string changed) {
    auto digest = Sha256(changed.data() + kSeedHeader, changed.size() - kSeedHeader);
    memcpy(changed.data() + kSeedHeader - digest.size(), digest.data(), digest.size());
    return changed;
  };
  EXPECT(sealed(seed) == seed);
  auto digest = Sha256(seed.data(), seed.size());
  size_t accepted = 0;
  for (size_t i = 0; i < seed.size(); i++) {
    auto changed = seed;
    changed[i] ^= char(1 << Below(8));
    EXPECT(!ReadSeed(changed, digest) && !Read(changed));
    // with right digests it is another seed, or none
    if (auto read = Read(sealed(changed)))
      EXPECT(WriteSeed(*read).size() <= changed.size() && ++accepted);
    if (i < kSeedHeader - digest.size())
      EXPECT(!Read(sealed(changed)));
  }
  EXPECT(accepted > 0 && accepted < seed.size());
  for (size_t size = 0; size < seed.size(); size++) {
    EXPECT(!Read(seed.substr(0, size)));
    if (size >= kSeedHeader)
      EXPECT(!Read(sealed(seed.substr(0, size))));
  }
  EXPECT(!Read(seed + '\0') && !Read(sealed(seed + '\0')));

  // what a record says must be what a draw can have
  auto refused = [&](auto change) {
    auto recipe = recipes[1];
    change(recipe);
    return !Read(WriteSeed({recipe}));
  };
  EXPECT(!refused([](Recipe &) {}));
  EXPECT(refused([](Recipe &r) { r.shader.stage = D3D10_SB_PIXEL_SHADER; }));
  EXPECT(refused([](Recipe &r) { r.shader.stage = D3D11_SB_HULL_SHADER; }));
  EXPECT(refused([](Recipe &r) { r.shader.stage = D3D11_SB_COMPUTE_SHADER; }));
  EXPECT(refused([](Recipe &r) { r.pixel->stage = D3D10_SB_VERTEX_SHADER; }));
  EXPECT(refused([](Recipe &r) { r.shader.byte_length = 0; }));
  EXPECT(refused([](Recipe &r) { r.rasterization = false; }));
  EXPECT(refused([](Recipe &r) { r.color_count = 9; }));
  EXPECT(refused([](Recipe &r) { r.color_count = 1, r.color_formats[1] = WMTPixelFormatBGRA8Unorm; }));
  EXPECT(refused([](Recipe &r) { r.color_count = 1, r.color_formats[0] = 1u << 24; }));
  EXPECT(refused([](Recipe &r) { r.depth_format = WMTPixelFormatBGRA8Unorm; }));
  EXPECT(refused([](Recipe &r) { r.topology = 4; }));
  EXPECT(refused([](Recipe &r) { r.sample_count = 0; }) && refused([](Recipe &r) { r.sample_count = 3; }));
  EXPECT(refused([](Recipe &r) { r.clip_distances = 9; }) && refused([](Recipe &r) { r.gs_passthrough = 0; }));
  EXPECT(refused([](Recipe &r) { r.blend.RenderTarget[0].RenderTargetWriteMask = 16; }));
  EXPECT(refused([](Recipe &r) { r.blend.RenderTarget[7].RenderTargetWriteMask = 1, r.color_count = 1; }));
  EXPECT(refused([](Recipe &r) { r.blend.RenderTarget[0].BlendEnable = 1, r.blend.RenderTarget[0].SrcBlend = {}; }));
  EXPECT(refused([](Recipe &r) { r.layout->first ^= 1u << 31; }));
  // the attribute formats no DXGI format has, which the converter can't read
  for (uint32_t format = 0; format <= 0x102; format++) {
    static const std::set<uint32_t> kNone{0, 2, 5, 8, 11, 14, 17, 20, 23, 26, 43, 44, 0x102};
    EXPECT(refused([&](Recipe &r) { r.layout = {1, {{0, 0, 0, format, D3D11_INPUT_PER_VERTEX_DATA, 0}}}; }) ==
           (kNone.contains(format) || (format > 55 && format < 0x100)));
  }
  EXPECT(refused([](Recipe &r) { r.layout = {1, {{32, 0, 0, 1, D3D11_INPUT_PER_VERTEX_DATA, 0}}}; }));
  for (auto samplers : {&Recipe::samplers, &Recipe::pixel_samplers}) {
    EXPECT(refused([&](Recipe &r) { (r.*samplers).bound = ~(r.*samplers).used & 0xffff; }));
    EXPECT(refused([&](Recipe &r) { r.*samplers = {.used = 1, .bound = 0, .metadata = {1}}; }));
    EXPECT(refused([&](Recipe &r) { r.*samplers = {.used = 1, .bound = 1, .metadata = {kReduction}}; }));
  }
  EXPECT(refused([](Recipe &r) { r.known_emulations = {}, r.unneeded_emulations = kSamplerEmulations; }));
  EXPECT(refused([](Recipe &r) { r.known_emulations = {}, r.unneeded_pixel_emulations = kSamplerEmulations; }));
  auto dispatch = recipes[0];
  EXPECT(Read(WriteSeed({dispatch})));
  dispatch.sample_mask = 1;
  EXPECT(!Read(WriteSeed({dispatch})));
  dispatch = recipes[0];
  dispatch.pixel_samplers.used = 1;
  EXPECT(!Read(WriteSeed({dispatch})));

  // the store's rows, too, are left out one by one
  auto batch = StoreBatch(recipes[1]);
  EXPECT(ReadStore(batch).size() == 1);
  for (size_t i = 0; i < batch.size(); i++) {
    auto changed = batch + StoreBatch(recipes[0]);
    changed[i] ^= char(1 << Below(8));
    for (auto &read : ReadStore(changed))
      EXPECT(Same(read, recipes[0]) || Name(read) == Name(recipes[1]));
  }
}

static void
Replay() {
  // this session's recipes are the store's, which RoundTrip filled, and a seed's
  TestDevice device;
  MULLION_PREWARM_PROGRESS progress{.Size = sizeof(progress)};
  device.replay.Progress(progress);
  const auto stored = progress.Recipes;
  EXPECT(stored > 1000 && !progress.KnownShaders && !progress.Pending && progress.Size == sizeof(progress));
  EXPECT(progress.WantedShaders == vertex.size() + pixel.size() + compute.size());

  TestDevice other;
  Drawn draw;
  do
    draw = RandomDraw(other);
  while (!draw.desc.PixelShader);
  Bytecode late{"a shader the seed alone names", D3D10_SB_VERTEX_SHADER};
  vertex.push_back(late);
  std::vector<Recipe> recipes;
  for (uint32_t i = 0; i < 40; i++) {
    draw.desc.VertexShader = other.Shader(vertex.back());
    draw.desc.SampleMask = 1000 + i;
    recipes.push_back(*RecipeOf(draw));
  }
  // one of them no build could describe
  auto unknown = recipes[0];
  unknown.sample_mask = 999;
  unknown.known_emulations = unknown.unneeded_emulations = unknown.unneeded_pixel_emulations = {};
  recipes.push_back(unknown);
  device.fails = 1007;

  auto seed = WriteSeed(recipes);
  auto digest = Sha256(seed.data(), seed.size());
  EXPECT(device.replay.LoadSeed(nullptr, 0, digest) == E_INVALIDARG);
  EXPECT(device.replay.LoadSeed(seed.data(), seed.size() - 1, digest) == E_INVALIDARG);
  EXPECT(device.replay.LoadSeed(seed.data(), (64ull << 20) + 1, digest) == E_INVALIDARG);
  device.replay.Progress(progress);
  EXPECT(progress.Recipes == stored);
  EXPECT(device.replay.LoadSeed(seed.data(), seed.size(), digest) == S_OK);
  EXPECT(device.replay.LoadSeed(seed.data(), seed.size(), digest) == S_OK);
  device.replay.Progress(progress);
  EXPECT(progress.Recipes == stored + recipes.size());

  // nothing is built before its shaders are there, and only what is wanted is taken
  auto provide = [&](const Bytecode &code) { return device.replay.ProvideShader(code.bytes.data(), code.bytes.size()); };
  EXPECT(!device.replay.Enqueue());
  EXPECT(device.replay.ProvideShader(nullptr, 4) == E_INVALIDARG && device.replay.ProvideShader("", 0) == E_INVALIDARG);
  EXPECT(provide({"no recipe's", D3D10_SB_VERTEX_SHADER}) == S_FALSE);
  EXPECT(provide(late) == S_OK && provide(late) == S_FALSE);
  EXPECT(!device.replay.Enqueue());
  // the seed's need one pixel shader more
  EXPECT(provide(*TestDevice::Find(*recipes[0].pixel)) == S_OK);
  auto queued = device.replay.Enqueue();
  EXPECT(queued == 40 && !device.replay.Enqueue());
  progress = device.Finish();
  EXPECT(progress.Built == 39 && progress.Failed == 1 && progress.Skipped == 1 && progress.KnownShaders == 2);
  EXPECT(device.pipelines.size() == 40);
  // a draw of the game finds its pipeline
  draw.desc.SampleMask = 1020;
  auto recipe = *RecipeOf(draw);
  Desc desc{};
  EXPECT(device.DescribeRecipe(recipe, desc) && device.pipelines.contains(desc));
  // what was only replayed isn't stored
  EXPECT(RecipeStore::getInstance().load().size() == stored);

  // all others, from two threads that give shaders
  std::thread half([&] {
    for (auto &code : vertex)
      provide(code);
  });
  for (auto *codes : {&pixel, &compute})
    for (auto &code : *codes)
      provide(code);
  half.join();
  // some are cancelled and queued again: every one is built once
  queued = device.replay.Enqueue();
  EXPECT(queued == stored);
  device.replay.Cancel();
  progress = device.Finish();
  auto again = device.replay.Enqueue();
  EXPECT(progress.Built + progress.Failed + again == stored + 40);
  progress = device.Finish();
  EXPECT(progress.Built == stored + 39 && progress.Failed == 1 && progress.Skipped == 1);
  EXPECT(progress.KnownShaders == progress.WantedShaders && !device.replay.Enqueue());
  EXPECT(device.pipelines.size() + device.compute_pipelines.size() == stored + 40);
  vertex.pop_back();
}

// the context's functions for an ordinary draw, whose parts are fakes that note what they are asked
namespace context {
enum class PipelineStage { Vertex, Pixel, Geometry, Hull };
enum class DrawCallStatus { Ordinary, Geometry, Tessellation, Invalid };
enum class CommandBufferState { Idle, RenderPipelineReady };
struct Dirty {
  void set_dirty() {}
};
struct TestSampler {
  uint64_t metadata;
  TestSampler *sampler() { return this; }
};
struct Entry {
  TestSampler *Sampler;
};

struct Context {
  struct Encoder {
    bool statistics_separate_rasterization;
    WMT::RenderPipelineState last_pso;
  };
  struct ArgumentEncodingContext {
    Encoder encoder;
    wmtcmd_render_setpso command;
    bool pipelineStatisticsActive() { return false; }
    Encoder *currentRenderEncoder() { return &encoder; }
    template <typename Command>
    Command &
    encodeRenderCommand() {
      return command;
    }
  } encoding;
  struct Pipeline final : MTLCompiledGraphicsPipeline {
    bool built = true;
    Desc desc;
    void
    GetPipeline(MTL_COMPILED_GRAPHICS_PIPELINE *to, bool = false) override {
      *to = {};
      if (built)
        to->PipelineState.handle = 1;
    }
    ThreadpoolWork *RunThreadpoolWork() override { return this; }
    bool GetIsDone() override { return true; }
    void SetIsDone(bool) override {}
  };
  using MTLCompiledGraphicsPipeline = Pipeline;
  struct FakeDevice {
    std::vector<Drawn> recorded;
    void
    RecordRecipe(const Desc &desc, const SamplerFacts &samplers, const SamplerFacts &pixel_samplers) {
      recorded.push_back({desc, samplers, pixel_samplers});
    }
  } made, *device = &made;
  struct Samplers : std::vector<std::pair<uint32_t, Entry>> {
    void set_dirty() {}
  };
  struct StageState {
    ManagedShader Shader = nullptr;
    context::Context::Samplers Samplers;
    SamplerEmulation Emulation;
    Dirty ConstantBuffers, SRVs;
  };
  struct {
    std::map<PipelineStage, StageState> ShaderStages;
    struct {
      bool IndexBuffer = true;
      Dirty VertexBuffers;
    } InputAssembler;
  } state_;
  CommandBufferState cmdbuf_state{}, previous_render_pipeline_state{};
  bool so_raster_pass_ = false, stream_output = false, passes_through = false;
  Desc drawn{};
  std::unordered_map<Desc, std::unique_ptr<Pipeline>> pipelines;
  bool builds = true;

  template <PipelineStage Type>
  ManagedShader
  GetManagedShader() {
    return state_.ShaderStages[Type].Shader;
  }
  bool StreamOutputLayout() { return stream_output; }
  bool PassesPrimitivesThrough() { return passes_through; }
  bool SwitchToRenderEncoder() { return true; }
  template <bool IndexedDraw> DrawCallStatus FinalizeTessellationRenderPipeline() { return DrawCallStatus::Tessellation; }
  template <bool IndexedDraw> DrawCallStatus FinalizeGeometryRenderPipeline() { return DrawCallStatus::Geometry; }
  template <bool IndexedDraw>
  void
  InitializeGraphicsPipelineDesc(Desc &desc) {
    desc = drawn;
    desc.UnneededVertexEmulations = UnneededSamplerEmulations<PipelineStage::Vertex>();
    desc.UnneededPixelEmulations = UnneededSamplerEmulations<PipelineStage::Pixel>();
    desc.IndexBufferFormat = IndexedDraw ? SM50_INDEX_BUFFER_FORMAT_UINT32 : SM50_INDEX_BUFFER_FORMAT_NONE;
  }
  Pipeline *
  RecentGraphicsPipeline(Desc &desc) {
    auto [place, added] = pipelines.try_emplace(desc);
    if (added) {
      place->second = std::make_unique<Pipeline>();
      place->second->description = &place->first;
      place->second->built = builds;
    }
    return place->second.get();
  }
  template <typename Call>
  void
  EmitST(Call &&call) {
    call(encoding);
  }
#define PART_ORDINARY_PIPELINE
#include "d3d11_parts.hpp"
#undef PART_ORDINARY_PIPELINE
};

static void
Draws() {
  TestDevice device;
  Context context;
  auto draw = [&](bool indexed) {
    context.cmdbuf_state = {};
    return indexed ? context.FinalizeCurrentRenderPipeline<true>() : context.FinalizeCurrentRenderPipeline<false>();
  };
  EXPECT(draw(false) == DrawCallStatus::Invalid);
  do
    context.drawn = RandomDraw(device).desc;
  while (!context.drawn.PixelShader);
  context.state_.ShaderStages[PipelineStage::Vertex].Shader = context.drawn.VertexShader;
  context.state_.ShaderStages[PipelineStage::Pixel].Shader = context.drawn.PixelShader;
  TestSampler samplers[2][16];
  for (auto type : {PipelineStage::Vertex, PipelineStage::Pixel})
    for (uint32_t slot = type == PipelineStage::Pixel; slot < 16; slot += 2) {
      auto &sampler = samplers[type == PipelineStage::Pixel][slot];
      sampler.metadata = RandomSampler();
      context.state_.ShaderStages[type].Samplers.push_back({slot, {&sampler}});
      context.state_.ShaderStages[type].Emulation.bind(slot, sampler.metadata);
    }
  // with and without an index buffer it is one pipeline, recorded once, at its first draw
  EXPECT(draw(true) == DrawCallStatus::Ordinary && draw(false) == DrawCallStatus::Ordinary);
  EXPECT(draw(true) == DrawCallStatus::Ordinary);
  EXPECT(context.pipelines.size() == 1 && context.made.recorded.size() == 1);
  auto &[desc, facts, pixel_facts] = context.made.recorded[0];
  EXPECT(desc.IndexBufferFormat == SM50_INDEX_BUFFER_FORMAT_NONE);
  // from what the context took of the samplers the emulations come out as it computed them
  auto recipe = RecipeOf(context.made.recorded[0]);
  EXPECT(recipe && facts.bound == (facts.used & 0x5555) && pixel_facts.bound == (pixel_facts.used & 0xaaaa));
  EXPECT(facts.used == desc.VertexShader->reflection().SamplerSlotMask &&
         pixel_facts.used == desc.PixelShader->reflection().SamplerSlotMask);
  EXPECT(UnneededEmulations(*recipe, desc.VertexShader->reflection(), false) == desc.UnneededVertexEmulations);
  EXPECT(UnneededEmulations(*recipe, desc.PixelShader->reflection(), true) == desc.UnneededPixelEmulations);

  // one that couldn't be built has no recipe
  context.builds = false;
  context.drawn.SampleMask ^= 1;
  EXPECT(draw(true) == DrawCallStatus::Ordinary && context.made.recorded.size() == 1);

  // the others go their own ways, before any of this
  context.state_.InputAssembler.IndexBuffer = false;
  EXPECT(draw(true) == DrawCallStatus::Geometry && draw(false) == DrawCallStatus::Ordinary);
  context.passes_through = true;
  EXPECT(draw(false) == DrawCallStatus::Geometry);
  context.state_.ShaderStages[PipelineStage::Hull].Shader = context.drawn.VertexShader;
  EXPECT(draw(false) == DrawCallStatus::Tessellation && context.pipelines.size() == 2);
}
} // namespace context

int
main() {
  char made[] = "/tmp/pipeline_replay.XXXXXX";
  EXPECT(mkdtemp(made));
  folder = std::string(made) + "/";
  MakeShaders();
  RoundTrip();
  OthersHaveNone();
  Emulations();
  FirstSchema();
  Seeds();
  Replay();
  context::Draws();
  // this process still has it open
  EXPECT(!remove_unused_store(RecipeStore::getInstance().path().c_str()));
  recipe_store_close(opened);
  for (auto suffix : {"", "-wal", "-shm"})
    unlink((RecipeStore::getInstance().path() + suffix).c_str());
  EXPECT(!rmdir(made));
  std::printf("passed\n");
}
