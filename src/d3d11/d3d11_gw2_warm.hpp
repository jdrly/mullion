#pragma once

#include "sha1/sha1_util.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// what MULLION_WARM keeps of the pipelines a program draws with, so that its next session can make them before it asks
// (PipelineCache's warm thread). here is what needs neither Direct3D nor Metal: the recipes and how they are stored
namespace mullion::warm {

// MULLION_WARM. all: every recipe's pipeline is made ahead. cache: only those whose shaders the shader cache holds
// converted, so that nothing is converted ahead. anything else is off
enum class Mode : uint8_t { off, cache, all };

inline Mode
ParseMode(std::string_view value) {
  return value == "all" ? Mode::all : value == "cache" ? Mode::cache : Mode::off;
}

// how many compiles nothing waits for run at once
constexpr unsigned kWarmWorkers = 2;
// how many recipes are kept, and made ahead
constexpr uint32_t kRecipeCap = 16384;
// they are stored in pages of this many: each is written whole, so a session writes those it changed, and a damaged
// one loses its own recipes alone
constexpr uint32_t kPageRecipes = 64;
constexpr uint32_t kPages = kRecipeCap / kPageRecipes;
// raised with any change to a page's layout or to what a recipe's fields mean
constexpr uint32_t kRecipeSchema = 2;

constexpr uint32_t kMaxTargets = 8;   // D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT
constexpr uint32_t kMaxElements = 32; // D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT

// MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC
struct InputElement {
  uint32_t index = 0, slot = 0, offset = 0, format = 0, step_function = 0, step_rate = 0;
  bool operator==(const InputElement &) const = default;
};

// D3D11_RENDER_TARGET_BLEND_DESC1
struct BlendTarget {
  uint32_t blend = 0, logic = 0, source = 0, destination = 0, operation = 0, source_alpha = 0, destination_alpha = 0,
           operation_alpha = 0, logic_operation = 0, write_mask = 0;
  bool operator==(const BlendTarget &) const = default;
};

// what a pipeline without hull, domain and geometry shader and without stream output is made of
// (MTL_GRAPHICS_PIPELINE_DESC), by content: its shaders by their bytecode's SHA-1
struct Recipe {
  Sha1Digest vertex{};
  std::optional<Sha1Digest> pixel;
  std::optional<std::vector<InputElement>> layout;
  uint32_t alpha_to_coverage = 0;
  // one for all targets, or one for each of `formats` and at least one
  uint32_t independent_blend = 0;
  std::vector<BlendTarget> blends{1};
  std::vector<uint32_t> formats;
  uint32_t depth_stencil_format = 0;
  uint32_t depth_unorm24 = 0;
  uint32_t omit_stencil = 0;
  uint32_t topology_class = 0;
  uint32_t rasterization = 0;
  uint32_t sample_count = 0;
  uint32_t strip_topology = 0;
  uint32_t index_format = 0;
  uint32_t sample_mask = 0;
  uint32_t centered_samples = 0;
  uint32_t single_raster_sample = 0;
  uint32_t paired_samples = 0;
  uint32_t clip_distances = 0;
  uint32_t gs_passthrough = 0;
  uint32_t input_primitive = 0;
  uint32_t pass_through = 0;
  uint32_t quad_lines = 0;
  uint32_t diamond_lines = 0;
  uint32_t depth_bias = 0;
  uint32_t forced_samples = 0;
  uint32_t pipeline_statistics = 0;
  uint32_t minmax_filtering = 0;

  // the converted shaders' keys in the shader cache beside the bytecode's. they follow from the rest, so two recipes
  // that differ in nothing else are one
  Sha1Digest vertex_variant{}, pixel_variant{};

  bool operator==(const Recipe &) const = default;
};

// whether a recipe holds all that a pipeline of `desc` (MTL_GRAPHICS_PIPELINE_DESC) is made of. a pass-through geometry
// shader's pipeline is drawn as a plain one and still has the shader in its key, so one made of its recipe would never
// be found
template <typename Desc>
bool
Recordable(const Desc &desc) {
  return desc.VertexShader && !desc.HullShader && !desc.DomainShader && !desc.GeometryShader && !desc.SOLayout;
}

// whether what a pipeline looks up in tables, shifts by or gives Metal is within its range. the digest of a stored page
// tells damage and not intent: anyone who can write the file can make one
inline bool
Valid(const Recipe &recipe) {
  if (recipe.layout)
    for (auto &e : *recipe.layout)
      if (e.index >= 32 || e.slot >= 32 || e.step_function > 1) // a register, D3D11_INPUT_CLASSIFICATION
        return false;
  for (auto &t : recipe.blends)
    if (t.blend > 1 || t.logic > 1 || t.source >= 20 || t.destination >= 20 || t.source_alpha >= 20 ||
        t.destination_alpha >= 20 || t.operation >= 6 || t.operation_alpha >= 6 || t.logic_operation > 15 ||
        t.write_mask >= 16) // D3D11_BLEND, D3D11_BLEND_OP, D3D11_LOGIC_OP
      return false;
  return recipe.alpha_to_coverage <= 1 && recipe.independent_blend <= 1 &&
         recipe.topology_class <= 3; // WMTPrimitiveTopologyClassTriangle
}

namespace detail {

// both take fields in one order, little-endian and without padding
class Writer {
public:
  std::vector<uint8_t> bytes;

  bool
  operator()(const uint32_t &value) {
    for (int i = 0; i < 4; i++)
      bytes.push_back(uint8_t(value >> (8 * i)));
    return true;
  }

  bool
  operator()(const uint64_t &value) {
    return (*this)(uint32_t(value)) && (*this)(uint32_t(value >> 32));
  }

  bool
  operator()(const Sha1Digest &digest) {
    bytes.insert(bytes.end(), std::begin(digest.data), std::end(digest.data));
    return true;
  }

  template <typename T>
  bool
  Optional(const std::optional<T> &value) {
    return (*this)(uint32_t(value.has_value()));
  }

  template <typename T>
  bool
  Count(const std::vector<T> &values, uint32_t) {
    return (*this)(uint32_t(values.size()));
  }
};

class Reader {
public:
  explicit Reader(std::span<const uint8_t> bytes) : bytes(bytes) {}
  std::span<const uint8_t> bytes;

  bool
  operator()(uint32_t &value) {
    if (bytes.size() < 4)
      return false;
    value = uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 | uint32_t(bytes[2]) << 16 | uint32_t(bytes[3]) << 24;
    bytes = bytes.subspan(4);
    return true;
  }

  bool
  operator()(uint64_t &value) {
    uint32_t low = 0, high = 0;
    if (!(*this)(low) || !(*this)(high))
      return false;
    value = uint64_t(high) << 32 | low;
    return true;
  }

  bool
  operator()(Sha1Digest &digest) {
    if (bytes.size() < sizeof(digest.data))
      return false;
    std::memcpy(digest.data, bytes.data(), sizeof(digest.data));
    bytes = bytes.subspan(sizeof(digest.data));
    return true;
  }

  template <typename T>
  bool
  Optional(std::optional<T> &value) {
    uint32_t there = 0;
    if (!(*this)(there) || there > 1)
      return false;
    value.reset();
    if (there)
      value.emplace();
    return true;
  }

  template <typename T>
  bool
  Count(std::vector<T> &values, uint32_t most) {
    uint32_t count = 0;
    if (!(*this)(count) || count > most)
      return false;
    values.assign(count, T{});
    return true;
  }
};

template <typename Archive, typename... Values>
bool
All(Archive &archive, Values &...values) {
  return (archive(values) && ...);
}

// everything that tells one recipe from another, through a Writer or a Reader
template <typename Archive, typename R>
bool
Identity(Archive &archive, R &r) {
  if (!archive(r.vertex) || !archive.Optional(r.pixel) || (r.pixel && !archive(*r.pixel)) ||
      !archive.Optional(r.layout))
    return false;
  if (r.layout) {
    if (!archive.Count(*r.layout, kMaxElements))
      return false;
    for (auto &e : *r.layout)
      if (!All(archive, e.index, e.slot, e.offset, e.format, e.step_function, e.step_rate))
        return false;
  }
  if (!All(archive, r.alpha_to_coverage, r.independent_blend) || !archive.Count(r.blends, kMaxTargets) ||
      r.blends.empty())
    return false;
  for (auto &t : r.blends)
    if (!All(
            archive, t.blend, t.logic, t.source, t.destination, t.operation, t.source_alpha, t.destination_alpha,
            t.operation_alpha, t.logic_operation, t.write_mask
        ))
      return false;
  if (!archive.Count(r.formats, kMaxTargets))
    return false;
  for (auto &format : r.formats)
    if (!archive(format))
      return false;
  return All(
      archive, r.depth_stencil_format, r.depth_unorm24, r.omit_stencil, r.topology_class, r.rasterization,
      r.sample_count, r.strip_topology, r.index_format, r.sample_mask, r.centered_samples, r.single_raster_sample,
      r.paired_samples, r.clip_distances, r.gs_passthrough, r.input_primitive, r.pass_through, r.quad_lines,
      r.diamond_lines, r.depth_bias, r.forced_samples, r.pipeline_statistics, r.minmax_filtering
  );
}

} // namespace detail

inline Sha1Digest
RecipeKey(const Recipe &recipe) {
  detail::Writer writer;
  detail::Identity(writer, recipe);
  return Sha1HashState::compute(writer.bytes.data(), writer.bytes.size());
}

// what recipes are good for. one of another stamp is as none
struct Stamp {
  uint64_t version = 0;       // ShaderCacheVersion
  uint32_t metal_version = 0; // what shaders are converted for
  uint32_t shader_flags = 0;  // SM50_SHADER_FLAG
};

// how a recipe was used. sessions are counted by the store itself, so no clock tells which is newer
struct Use {
  uint32_t last_session = 0;
  uint32_t sessions = 0;
  uint32_t first_ms = UINT32_MAX; // the soonest into a session

  // whether to keep and make it before `other`: used more recently, then more often
  bool
  Before(const Use &other) const {
    return last_session != other.last_session ? last_session > other.last_session : sessions > other.sessions;
  }
};

// a store's recipes. of one thread at a time
class RecipeBook {
public:
  explicit RecipeBook(const Stamp &stamp) : stamp_(stamp) {}

  // a stored page. false when it is not a whole page of this stamp: its recipes are then gone, and its place is free
  bool
  Load(uint32_t page, std::span<const uint8_t> bytes) {
    uint32_t session = 0, count = 0;
    detail::Reader reader(bytes);
    if (page >= kPages || !Open(reader, kMagic, page, session, count) || count > kPageRecipes)
      return false;
    std::vector<Entry> entries(count);
    for (auto &entry : entries)
      if (!detail::Identity(reader, entry.recipe) || !Rest(reader, entry) || !Valid(entry.recipe))
        return false;
    if (!reader.bytes.empty())
      return false;
    session_ = std::max(session_, session);
    auto slot = page * kPageRecipes;
    for (auto &entry : entries) {
      auto key = RecipeKey(entry.recipe);
      if (auto found = slots_.find(key); found != slots_.end()) {
        // two processes at once may have stored it apart
        auto &kept = entries_[found->second]->use;
        if (entry.use.Before(kept))
          kept = entry.use;
        dirty_[page] = dirty_[found->second / kPageRecipes] = true;
        continue;
      }
      if (slot >= entries_.size())
        entries_.resize(slot + 1);
      Put(slot++, key, std::move(entry));
    }
    return true;
  }

  // the stored list of the shaders whose last recipe went (TakeUnused). false when it is not a whole one of this stamp
  bool
  LoadUnused(std::span<const uint8_t> bytes) {
    uint32_t session = 0, count = 0;
    detail::Reader reader(bytes);
    // a session gives up each recipe it began with once at most
    if (!Open(reader, kUnusedMagic, 0, session, count) || count > 2 * kRecipeCap ||
        reader.bytes.size() != count * sizeof(Sha1Digest))
      return false;
    unused_.resize(count);
    for (auto &shader : unused_)
      reader(shader);
    return true;
  }

  // after the pages and the list: what is used from here on is of a new session. returns the shaders to delete, those
  // an earlier session's recipes were the last of. they stay stored until then, because that session could still make a
  // pipeline of them, and no longer had the bytecode of one it did not store itself
  std::vector<Sha1Digest>
  Begin() {
    session_++;
    // the free places are found from the first on
    free_ = 0;
    auto unused = std::exchange(unused_, {});
    unused_changed_ = !unused.empty();
    std::erase_if(unused, [&](auto &shader) { return shaders_.contains(shader); });
    return unused;
  }

  // the recipes to make ahead: at most `most`, those used most recently and then most often, in the order a session
  // first used them
  std::vector<Recipe>
  Plan(size_t most = kRecipeCap) const {
    std::vector<const Entry *> ranked;
    for (auto &entry : entries_)
      if (entry)
        ranked.push_back(&*entry);
    std::stable_sort(ranked.begin(), ranked.end(), [](auto a, auto b) { return a->use.Before(b->use); });
    if (ranked.size() > most)
      ranked.resize(most);
    std::stable_sort(ranked.begin(), ranked.end(), [](auto a, auto b) { return a->use.first_ms < b->use.first_ms; });
    std::vector<Recipe> plan;
    plan.reserve(ranked.size());
    for (auto entry : ranked)
      plan.push_back(entry->recipe);
    return plan;
  }

  // this session used the recipe, `ms` after it began. false when it is not kept: it is not Valid, which would cost its
  // page's others their place too, or the book is full of recipes this session used. a new recipe takes the place of
  // the one used longest ago, and least
  bool
  Used(const Recipe &recipe, uint32_t ms) {
    if (!Valid(recipe))
      return false;
    auto key = RecipeKey(recipe);
    if (auto found = slots_.find(key); found != slots_.end()) {
      auto &entry = *entries_[found->second];
      if (entry.use.last_session == session_ && entry.recipe == recipe)
        return true;
      if (entry.use.last_session != session_)
        entry.use = {session_, entry.use.sessions + 1, std::min(entry.use.first_ms, ms)};
      entry.recipe = recipe;
      dirty_[found->second / kPageRecipes] = true;
      return true;
    }
    auto slot = Free();
    if (!slot)
      return false;
    Put(*slot, key, {recipe, {session_, 1, ms}});
    dirty_[*slot / kPageRecipes] = true;
    return true;
  }

  // the pages that changed since they were last taken, as they are to be stored
  std::vector<std::pair<uint32_t, std::vector<uint8_t>>>
  TakeChanged() {
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> changed;
    for (uint32_t page = 0; page < kPages; page++)
      if (std::exchange(dirty_[page], false))
        changed.emplace_back(page, Encode(page));
    return changed;
  }

  // the list of the shaders whose last recipe went this session, if it changed since it was last taken. stored before
  // the pages: should those not be, the next session finds the recipes and deletes nothing
  std::optional<std::vector<uint8_t>>
  TakeUnused() {
    if (!std::exchange(unused_changed_, false))
      return {};
    // a recipe since may be of one
    std::erase_if(unused_, [&](auto &shader) { return shaders_.contains(shader); });
    auto writer = Header(kUnusedMagic, 0, unused_.size());
    for (auto &shader : unused_)
      writer(shader);
    return Sealed(std::move(writer));
  }

  size_t
  size() const {
    return slots_.size();
  }

  uint32_t
  session() const {
    return session_;
  }

private:
  static constexpr uint32_t kMagic = 0x50434552;       // "RECP"
  static constexpr uint32_t kUnusedMagic = 0x44534e55; // "UNSD"

  struct Entry {
    Recipe recipe;
    Use use;
  };

  template <typename Archive, typename E>
  static bool
  Rest(Archive &archive, E &entry) {
    return detail::All(
        archive, entry.recipe.vertex_variant, entry.recipe.pixel_variant, entry.use.last_session, entry.use.sessions,
        entry.use.first_ms
    );
  }

  // what is stored begins with whose it is and ends with a digest of all before it
  detail::Writer
  Header(uint32_t magic, uint32_t page, uint32_t count) const {
    detail::Writer writer;
    detail::All(
        writer, magic, kRecipeSchema, page, stamp_.version, stamp_.metal_version, stamp_.shader_flags, session_, count
    );
    return writer;
  }

  static std::vector<uint8_t>
  Sealed(detail::Writer &&writer) {
    writer(Sha1HashState::compute(writer.bytes.data(), writer.bytes.size()));
    return std::move(writer.bytes);
  }

  // leaves `reader` at what is between the two. false when it is not whole, or another's
  bool
  Open(detail::Reader &reader, uint32_t magic, uint32_t page, uint32_t &session, uint32_t &count) const {
    constexpr size_t kDigest = sizeof(Sha1Digest);
    auto bytes = reader.bytes;
    if (bytes.size() < kDigest)
      return false;
    reader.bytes = bytes.first(bytes.size() - kDigest);
    if (std::memcmp(
            Sha1HashState::compute(bytes.data(), bytes.size() - kDigest).data, bytes.last(kDigest).data(), kDigest
        ))
      return false;
    uint32_t its_magic = 0, schema = 0, index = 0;
    Stamp stamp;
    return detail::All(
               reader, its_magic, schema, index, stamp.version, stamp.metal_version, stamp.shader_flags, session, count
           ) &&
           its_magic == magic && schema == kRecipeSchema && index == page && stamp.version == stamp_.version &&
           stamp.metal_version == stamp_.metal_version && stamp.shader_flags == stamp_.shader_flags;
  }

  std::vector<uint8_t>
  Encode(uint32_t page) const {
    size_t begin = std::min<size_t>(page * kPageRecipes, entries_.size());
    size_t end = std::min<size_t>(begin + kPageRecipes, entries_.size());
    uint32_t count = 0;
    for (size_t i = begin; i < end; i++)
      count += entries_[i].has_value();
    auto writer = Header(kMagic, page, count);
    for (size_t i = begin; i < end; i++)
      if (entries_[i]) {
        detail::Identity(writer, entries_[i]->recipe);
        Rest(writer, *entries_[i]);
      }
    return Sealed(std::move(writer));
  }

  void
  Put(size_t slot, const Sha1Digest &key, Entry &&entry) {
    shaders_[entry.recipe.vertex]++;
    if (entry.recipe.pixel)
      shaders_[*entry.recipe.pixel]++;
    slots_.emplace(key, slot);
    entries_[slot] = std::move(entry);
  }

  std::optional<size_t>
  Free() {
    while (free_ < entries_.size() && entries_[free_])
      free_++;
    if (free_ < entries_.size())
      return free_;
    if (entries_.size() < kRecipeCap) {
      entries_.emplace_back();
      return free_;
    }
    size_t last = 0;
    for (size_t i = 1; i < entries_.size(); i++)
      if (entries_[last]->use.Before(entries_[i]->use))
        last = i;
    if (entries_[last]->use.last_session == session_)
      return {};
    auto &recipe = entries_[last]->recipe;
    slots_.erase(RecipeKey(recipe));
    Unuse(recipe.vertex);
    if (recipe.pixel)
      Unuse(*recipe.pixel);
    return last;
  }

  void
  Unuse(const Sha1Digest &shader) {
    auto found = shaders_.find(shader);
    if (--found->second)
      return;
    shaders_.erase(found);
    unused_.push_back(shader);
    unused_changed_ = true;
  }

  Stamp stamp_;
  uint32_t session_ = 0;
  // by their place: a page holds kPageRecipes of them
  std::vector<std::optional<Entry>> entries_;
  size_t free_ = 0;
  std::unordered_map<Sha1Digest, size_t> slots_;
  // how many recipes are of each shader
  std::unordered_map<Sha1Digest, uint32_t> shaders_;
  std::array<bool, kPages> dirty_{};
  // those whose last recipe went
  std::vector<Sha1Digest> unused_;
  bool unused_changed_ = false;
};

} // namespace mullion::warm
