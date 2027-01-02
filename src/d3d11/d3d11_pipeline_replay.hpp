#pragma once

#include "d3d11_pipeline.hpp"
#include "util_sha256.hpp"
#include <deque>
#include <optional>
#include <string>
#include <unordered_set>

struct MULLION_PREWARM_PROGRESS;

// recipes: what the pipelines a game draws with are made of, without its shaders' bytecode. they are recorded at a
// pipeline's first draw in a session and kept in recipes_d3d11.db (unix/mullion_recipes.h) in the shader cache's
// folder, which outlives converters and macOS versions: a recipe holds only what the game asked for, and the
// pipeline's variants are derived again by the build that replays it. ordinary graphics
// pipelines and compute pipelines have one, those with a geometry, hull or domain shader or stream output don't
namespace mullion::replay {

// what the records below hold and mean. a seed of another schema is refused, and the store's rows, which have their
// sizes, are still read where they are of schema 1
constexpr uint32_t kRecipeSchema = 2;

// the samplers bound to the slots a shader uses, as far as its emulations depend on them (SamplerEmulation)
struct SamplerFacts {
  uint32_t used = 0;  // the slots the shader used when it was drawn
  uint32_t bound = 0; // of those, the ones with a sampler
  std::array<uint64_t, 16> metadata{}; // kSamplerFacts of SM50_SAMPLER_METADATA, 0 without one
  bool operator==(const SamplerFacts &) const = default;

  void bind(uint32_t slot, uint64_t sampler);
};

struct Recipe {
  // of a vertex and maybe a pixel shader, or of a compute shader alone
  ShaderIdentity shader;
  std::optional<ShaderIdentity> pixel;
  std::optional<std::pair<uint32_t, MTL_INPUT_LAYOUT_DESC>> layout; // its slot mask and elements
  D3D11_BLEND_DESC1 blend{};                                        // NormalizedBlend
  // those of MTL_GRAPHICS_PIPELINE_DESC's fields that an ordinary pipeline can vary
  uint32_t color_count = 0;
  std::array<uint32_t, 8> color_formats{};
  uint32_t depth_format = 0, stencil_format = 0;
  uint32_t topology = 0;
  uint32_t sample_count = 0;
  uint32_t sample_mask = 0;
  uint32_t clip_distances = 0;
  uint32_t gs_passthrough = 0;
  bool depth_unorm24 = false, rasterization = false;
  bool centered_samples = false, single_raster_sample = false, paired_samples = false;
  // which emulations the recording build could leave out, and which it did in `shader` and in `pixel`; and what it knew
  // of their samplers
  SM50_SHADER_FLAG known_emulations{}, unneeded_emulations{}, unneeded_pixel_emulations{};
  SamplerFacts samplers, pixel_samplers;

  bool compute() const;
};

// the pipeline's recipe, none where it has no ordinary pipeline's description. `samplers` are the vertex or compute
// shader's
std::optional<Recipe>
RecipeOf(const MTL_GRAPHICS_PIPELINE_DESC &desc, const SamplerFacts &samplers, const SamplerFacts &pixel_samplers);
Recipe RecipeOf(const MTL_COMPUTE_PIPELINE_DESC &desc, const SamplerFacts &samplers);

// the emulations that `shader` or `pixel` leaves out in the recipe's pipeline, by this build's reflection of it. none
// where the recipe doesn't know what this shader needs
std::optional<SM50_SHADER_FLAG>
UnneededEmulations(const Recipe &recipe, const MTL_SHADER_REFLECTION &shader, bool pixel);

// the description a draw or dispatch of the recipe has, from the device's objects for its parts. false where
// UnneededEmulations has none
bool Describe(const Recipe &recipe, ManagedShader vertex, ManagedShader pixel, ManagedInputLayout layout,
              IMTLD3D11BlendState *blend, MTL_GRAPHICS_PIPELINE_DESC &desc);
bool Describe(const Recipe &recipe, ManagedShader shader, MTL_COMPUTE_PIPELINE_DESC &desc);

// the recipe's name: the SHA-256 of its record without the samplers, which don't make another pipeline
Sha256Digest KeyOf(const Recipe &recipe);

// a recipe with the records it names, as the store takes and gives them (recipe_row)
std::string StoreBatch(const Recipe &recipe);
// the recipes of what the store gave, in its order. a row that is damaged, or names one that is missing, is left out
std::vector<Recipe> ReadStore(std::string_view rows);

// a seed: "MULLD11S", the schema, a mask of features (none yet), the shaders', layouts', blends' and recipes' tables
// (count, offset in the payload and size each), the payload's size and SHA-256, then the payload, the tables one after
// another. numbers are little-endian, and a recipe names its parts by their place in the tables
std::string WriteSeed(const std::vector<Recipe> &recipes);
// none unless the whole seed is valid
std::optional<std::vector<Recipe>> ReadSeed(std::string_view seed, const Sha256Digest &sha256);

// this program's recipes_d3d11.db, which the first recipe makes. without a shader cache, or where it can't be opened,
// nothing is kept
class RecipeStore {
public:
  static RecipeStore &getInstance();

  // queues the recipe to be stored, off this thread. a pipeline without one is only counted
  void record(const std::optional<Recipe> &recipe);
  uint32_t
  unrecorded() const {
    return unrecorded_;
  }
  std::vector<Recipe> load();
  bool flush();
  const std::string &
  path() const {
    return path_;
  }

  RecipeStore();

private:
  std::string path_;
  std::atomic<uint32_t> unrecorded_ = 0;
  WMT::Reference<WMT::RecipeJournal> journal_;
};

// builds recipes' pipelines through a device's pipeline cache, on its workers' bulk lane
class PipelineReplay {
public:
  // what the pipeline cache does for it
  class Builder {
  public:
    virtual bool HasShader(const ShaderIdentity &shader) = 0;
    virtual bool AddShader(const void *bytecode, const ShaderIdentity &shader) = 0;
    // the description of the recipe's pipeline: on the caller's thread, which holds the device
    virtual bool DescribeRecipe(const Recipe &recipe, MTL_GRAPHICS_PIPELINE_DESC &desc) = 0;
    virtual bool DescribeRecipe(const Recipe &recipe, MTL_COMPUTE_PIPELINE_DESC &desc) = 0;
    // on a worker: makes and queues the pipeline, or finds it
    virtual ThreadpoolWork *BuildGraphics(MTL_GRAPHICS_PIPELINE_DESC &desc) = 0;
    virtual ThreadpoolWork *BuildCompute(MTL_COMPUTE_PIPELINE_DESC &desc) = 0;
    // whether the pipeline, which is done, has a Metal pipeline
    virtual bool Succeeded(ThreadpoolWork *pipeline, bool compute) = 0;
    virtual void SubmitReplay(ThreadpoolWork *work) = 0;
  };

  explicit PipelineReplay(Builder &builder);
  ~PipelineReplay();

  HRESULT LoadSeed(const void *seed, uint64_t size, const Sha256Digest &sha256);
  HRESULT ProvideShader(const void *bytecode, uint64_t size);
  uint32_t Enqueue();
  void Progress(MULLION_PREWARM_PROGRESS &progress);
  void Cancel();

private:
  enum class State { Idle, Queued, Finished };
  struct Entry {
    Recipe recipe;
    State state = State::Idle;
  };
  class Task;

  void LoadStore();
  void Add(std::vector<Recipe> &&recipes);

  Builder &builder_;
  mullion::mutex mutex_;
  bool loaded_ = false;
  std::deque<Entry> entries_;
  std::unordered_set<std::string> keys_;
  std::unordered_map<Sha1Digest, ShaderIdentity> wanted_;
  // a worker still marks a task done after its last run, so they stay for as long as the workers
  std::vector<std::unique_ptr<Task>> tasks_;
  uint32_t pending_ = 0, built_ = 0, failed_ = 0, skipped_ = 0;
  std::atomic<size_t> cancelled_ = 0; // the tasks before this one are left out
};

} // namespace mullion::replay
