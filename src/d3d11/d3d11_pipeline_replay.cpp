#include "d3d11_pipeline_replay.hpp"
#include "d3d11_prewarm.hpp"
#include "mullion_shader_cache.hpp"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "log/log.hpp"
#include <bit>
#include <cstring>

namespace mullion::replay {

namespace {

// the store's tables and a seed's, in their order (kRecipeTables)
enum Table : uint32_t { Shaders, Layouts, Blends, Recipes, Tables };

// recipe_row, which unix/mullion_recipes.h declares for the bridge's side
struct Row {
  uint32_t table;
  uint32_t size;
  Sha256Digest key;
};

constexpr char kSeedMagic[] = {'M', 'U', 'L', 'L', 'D', '1', '1', 'S'};
constexpr size_t kSeedHeader = sizeof(kSeedMagic) + 2 * 4 + Tables * 3 * 4 + 4 + sizeof(Sha256Digest);
constexpr uint32_t kNone = ~0u;
constexpr uint32_t kMaxElements = D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT;

// a record's bit for each of kSamplerEmulations, whose own values belong to one AIRCONV_VERSION
constexpr SM50_SHADER_FLAG kEmulationBits[] = {SM50_SHADER_FLAG_NO_MINMAX_FILTER, SM50_SHADER_FLAG_NO_ANISO_BIAS,
                                               SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO};
static_assert((kEmulationBits[0] | kEmulationBits[1] | kEmulationBits[2]) == kSamplerEmulations);

constexpr uint64_t
Field(unsigned shift, unsigned bits) {
  return ((1ull << bits) - 1) << shift;
}
constexpr uint64_t kReduction = Field(SM50_SAMPLER_METADATA_REDUCTION, SM50_SAMPLER_METADATA_REDUCTION_BITS);
constexpr uint64_t kAnisotropy = Field(SM50_SAMPLER_METADATA_ANISOTROPY, SM50_SAMPLER_METADATA_ANISOTROPY_BITS);
constexpr uint64_t kBias = Field(0, 16);
constexpr uint64_t kCompare =
    Field(SM50_SAMPLER_METADATA_COMPARE, SM50_SAMPLER_METADATA_ADDRESS - SM50_SAMPLER_METADATA_COMPARE);
static_assert(SM50_SAMPLER_METADATA_MAG_LINEAR == SM50_SAMPLER_METADATA_MIN_LINEAR + 1);
constexpr uint64_t kLinear = Field(SM50_SAMPLER_METADATA_MIN_LINEAR, 2);
constexpr uint64_t kSamplerFacts = kReduction | kAnisotropy | kBias | kCompare | kLinear;

struct Writer {
  std::string bytes;
  void
  u8(uint8_t value) {
    bytes.push_back(char(value));
  }
  void
  u16(uint16_t value) {
    u8(uint8_t(value)), u8(uint8_t(value >> 8));
  }
  void
  u32(uint32_t value) {
    u16(uint16_t(value)), u16(uint16_t(value >> 16));
  }
  void
  raw(const void *data, size_t size) {
    bytes.append(static_cast<const char *>(data), size);
  }
};

struct Reader {
  std::string_view bytes;
  bool ok = true;
  void
  raw(void *to, size_t size) {
    if (!ok || bytes.size() < size) {
      ok = false;
      memset(to, 0, size);
      return;
    }
    memcpy(to, bytes.data(), size);
    bytes.remove_prefix(size);
  }
  uint8_t
  u8() {
    uint8_t value;
    raw(&value, 1);
    return value;
  }
  uint16_t
  u16() {
    uint16_t low = u8();
    return uint16_t(low | u8() << 8);
  }
  uint32_t
  u32() {
    uint32_t low = u16();
    return low | uint32_t(u16()) << 16;
  }
  bool
  flag() {
    auto value = u8();
    ok &= value <= 1;
    return value;
  }
  bool
  whole() const {
    return ok && bytes.empty();
  }
};

Sha256Digest
Key(std::string_view record) {
  return Sha256(record.data(), record.size());
}

std::string
AsString(const Sha256Digest &key) {
  return {reinterpret_cast<const char *>(key.data()), key.size()};
}

using Layout = std::pair<uint32_t, MTL_INPUT_LAYOUT_DESC>;

std::string
ShaderRecord(const ShaderIdentity &shader) {
  Writer w;
  w.u32(shader.stage);
  w.u32(shader.byte_length);
  w.raw(shader.sha1.data, sizeof(shader.sha1.data));
  w.raw(shader.sha256.data(), shader.sha256.size());
  return std::move(w.bytes);
}

ShaderIdentity
ReadShader(Reader &r) {
  using namespace microsoft;
  ShaderIdentity shader;
  shader.stage = r.u32();
  shader.byte_length = r.u32();
  r.raw(shader.sha1.data, sizeof(shader.sha1.data));
  r.raw(shader.sha256.data(), shader.sha256.size());
  r.ok &= shader.byte_length && (shader.stage == D3D10_SB_VERTEX_SHADER || shader.stage == D3D10_SB_PIXEL_SHADER ||
                                 shader.stage == D3D11_SB_COMPUTE_SHADER);
  return shader;
}

std::string
LayoutRecord(const Layout &layout) {
  Writer w;
  w.u32(layout.first);
  w.u32(uint32_t(layout.second.size()));
  for (auto &element : layout.second) {
    w.u32(element.Index);
    w.u32(element.Slot);
    w.u32(element.Offset);
    w.u32(element.Format);
    w.u32(element.StepFunction);
    w.u32(element.InstanceStepRate);
  }
  return std::move(w.bytes);
}

// those a DXGI format gives (mullion_format.cpp), which are all the converter reads (pull_vec4_from_addr_checked)
bool
VertexFormat(uint32_t format) {
  switch (format) {
  case WMTAttributeFormatUChar3:
  case WMTAttributeFormatChar3:
  case WMTAttributeFormatUChar3Normalized:
  case WMTAttributeFormatChar3Normalized:
  case WMTAttributeFormatUShort3:
  case WMTAttributeFormatShort3:
  case WMTAttributeFormatUShort3Normalized:
  case WMTAttributeFormatShort3Normalized:
  case WMTAttributeFormatHalf3:
  case 43: // no format of Metal's
  case 44:
    return false;
  case WMTAttributeFormatUInt1010102:
  case WMTAttributeFormatUChar4Normalized_BGRX:
    return true;
  default:
    return format > WMTAttributeFormatInvalid && format <= WMTAttributeFormatFloatRGB9E5;
  }
}

Layout
ReadLayout(Reader &r) {
  Layout layout{r.u32(), {}};
  uint32_t count = r.u32(), slots = 0;
  r.ok &= count <= kMaxElements;
  for (uint32_t i = 0; r.ok && i < count; i++) {
    MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC element;
    element.Index = r.u32();
    element.Slot = r.u32();
    element.Offset = r.u32();
    element.Format = r.u32();
    uint32_t step = r.u32();
    element.StepFunction = step ? D3D11_INPUT_PER_INSTANCE_DATA : D3D11_INPUT_PER_VERTEX_DATA;
    element.InstanceStepRate = r.u32();
    r.ok &= element.Index < kMaxElements && element.Slot < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT &&
            VertexFormat(element.Format) &&
            step <= D3D11_INPUT_PER_INSTANCE_DATA;
    slots |= r.ok ? 1u << element.Slot : 0;
    layout.second.push_back(element);
  }
  r.ok &= layout.first == slots;
  return layout;
}

// what a pipeline of `targets` render targets takes of the description, and zeros for the rest: states whose
// pipelines are equal (IMTLD3D11BlendState::PipelineEqual) have one
D3D11_BLEND_DESC1
NormalizedBlend(const D3D11_BLEND_DESC1 &desc, uint32_t targets) {
  D3D11_BLEND_DESC1 blend{};
  blend.AlphaToCoverageEnable = desc.AlphaToCoverageEnable ? 1 : 0;
  blend.IndependentBlendEnable = desc.IndependentBlendEnable ? 1 : 0;
  for (uint32_t i = 0; i < (desc.IndependentBlendEnable ? targets : 1); i++) {
    auto &from = desc.RenderTarget[i];
    auto &to = blend.RenderTarget[i];
    to.RenderTargetWriteMask = from.RenderTargetWriteMask;
    if (from.BlendEnable) {
      to = from;
      to.BlendEnable = 1;
    }
    to.LogicOpEnable = from.LogicOpEnable ? 1 : 0;
    to.LogicOp = from.LogicOpEnable ? from.LogicOp : D3D11_LOGIC_OP(0);
  }
  return blend;
}

std::string
BlendRecord(const D3D11_BLEND_DESC1 &blend) {
  Writer w;
  w.u8(uint8_t(blend.AlphaToCoverageEnable));
  w.u8(uint8_t(blend.IndependentBlendEnable));
  for (auto &target : blend.RenderTarget) {
    w.u8(uint8_t(target.BlendEnable));
    w.u8(uint8_t(target.LogicOpEnable));
    for (uint32_t field : {uint32_t(target.SrcBlend), uint32_t(target.DestBlend), uint32_t(target.BlendOp),
                           uint32_t(target.SrcBlendAlpha), uint32_t(target.DestBlendAlpha),
                           uint32_t(target.BlendOpAlpha), uint32_t(target.LogicOp)})
      w.u8(uint8_t(field));
    w.u8(target.RenderTargetWriteMask);
  }
  return std::move(w.bytes);
}

D3D11_BLEND_DESC1
ReadBlend(Reader &r) {
  D3D11_BLEND_DESC1 blend{};
  blend.AlphaToCoverageEnable = r.flag();
  blend.IndependentBlendEnable = r.flag();
  for (auto &target : blend.RenderTarget) {
    target.BlendEnable = r.flag();
    target.LogicOpEnable = r.flag();
    uint8_t fields[7];
    r.raw(fields, sizeof(fields));
    // what a target that doesn't blend leaves unused is 0, as NormalizedBlend has it
    auto checked = [&](uint8_t value, bool used, bool valid) {
      r.ok &= used ? valid : !value;
      return r.ok ? value : 0;
    };
    auto factor = [&](uint8_t value) {
      return D3D11_BLEND(checked(value, target.BlendEnable, value >= D3D11_BLEND_ZERO &&
                                                                value <= D3D11_BLEND_INV_SRC1_ALPHA && value != 12 &&
                                                                value != 13));
    };
    auto operation = [&](uint8_t value) {
      return D3D11_BLEND_OP(
          checked(value, target.BlendEnable, value >= D3D11_BLEND_OP_ADD && value <= D3D11_BLEND_OP_MAX));
    };
    target.SrcBlend = factor(fields[0]);
    target.DestBlend = factor(fields[1]);
    target.BlendOp = operation(fields[2]);
    target.SrcBlendAlpha = factor(fields[3]);
    target.DestBlendAlpha = factor(fields[4]);
    target.BlendOpAlpha = operation(fields[5]);
    target.LogicOp = D3D11_LOGIC_OP(checked(fields[6], target.LogicOpEnable, fields[6] <= D3D11_LOGIC_OP_OR_INVERTED));
    target.RenderTargetWriteMask = r.u8();
    // Direct3D refuses a logic operation beside blending (StateObjectCache::CreateStateObject)
    r.ok &= target.RenderTargetWriteMask <= D3D11_COLOR_WRITE_ENABLE_ALL &&
            !(target.LogicOpEnable && (target.BlendEnable || blend.IndependentBlendEnable));
  }
  return blend;
}

uint16_t
EmulationBits(SM50_SHADER_FLAG flags) {
  uint16_t bits = 0;
  for (uint32_t i = 0; i < std::size(kEmulationBits); i++)
    bits |= flags & kEmulationBits[i] ? 1u << i : 0;
  return bits;
}

SM50_SHADER_FLAG
ReadEmulations(Reader &r) {
  uint32_t bits = r.u16(), flags = 0;
  r.ok &= bits < 1u << std::size(kEmulationBits);
  for (uint32_t i = 0; i < std::size(kEmulationBits); i++)
    flags |= bits >> i & 1 ? uint32_t(kEmulationBits[i]) : 0;
  return SM50_SHADER_FLAG(flags);
}

// a sampler's first byte has its reduction, its comparison function and which of its filters are linear
constexpr unsigned kCompareShift = 2, kLinearShift = 5;

void
WriteSamplers(Writer &w, const SamplerFacts &samplers) {
  w.u32(samplers.used);
  w.u32(samplers.bound);
  for (auto metadata : samplers.metadata) {
    w.u8(uint8_t((metadata & kReduction) >> SM50_SAMPLER_METADATA_REDUCTION |
                 (metadata & kCompare) >> SM50_SAMPLER_METADATA_COMPARE << kCompareShift |
                 (metadata & kLinear) >> SM50_SAMPLER_METADATA_MIN_LINEAR << kLinearShift));
    w.u8(uint8_t((metadata & kAnisotropy) >> SM50_SAMPLER_METADATA_ANISOTROPY));
    w.u16(uint16_t(metadata & kBias));
  }
}

SamplerFacts
ReadSamplers(Reader &r) {
  SamplerFacts samplers;
  samplers.used = r.u32();
  samplers.bound = r.u32();
  for (uint32_t slot = 0; slot < samplers.metadata.size(); slot++) {
    uint64_t kind = r.u8(), anisotropy = r.u8(), bias = r.u16();
    uint64_t reduction = kind & ((1u << kCompareShift) - 1);
    samplers.metadata[slot] = reduction << SM50_SAMPLER_METADATA_REDUCTION |
                              (kind << (SM50_SAMPLER_METADATA_COMPARE - kCompareShift) & kCompare) |
                              (kind << (SM50_SAMPLER_METADATA_MIN_LINEAR - kLinearShift) & kLinear) |
                              anisotropy << SM50_SAMPLER_METADATA_ANISOTROPY | bias;
    r.ok &= kind < 1u << (kLinearShift + 2) && reduction <= SM50_SAMPLER_REDUCTION_MAXIMUM &&
            anisotropy < 1u << SM50_SAMPLER_METADATA_ANISOTROPY_BITS &&
            (!samplers.metadata[slot] || samplers.bound >> slot & 1);
  }
  r.ok &= samplers.used <= UINT16_MAX && !(samplers.bound & ~samplers.used);
  return samplers;
}

// a recipe's own fields. its name is made of the record up to `samplers`
struct RecipeRecord {
  std::string bytes;
  size_t samplers;
};

RecipeRecord
WriteRecipe(const Recipe &recipe, auto &&part) {
  Writer w;
  w.u32(recipe.compute());
  part(w, Shaders, ShaderRecord(recipe.shader));
  part(w, Shaders, recipe.pixel ? ShaderRecord(*recipe.pixel) : std::string());
  part(w, Layouts, recipe.layout ? LayoutRecord(*recipe.layout) : std::string());
  part(w, Blends, recipe.compute() ? std::string() : BlendRecord(recipe.blend));
  w.u32(recipe.color_count);
  for (auto format : recipe.color_formats)
    w.u32(format);
  for (auto field : {recipe.depth_format, recipe.stencil_format, recipe.topology, recipe.sample_count,
                     recipe.sample_mask, recipe.clip_distances, recipe.gs_passthrough})
    w.u32(field);
  for (bool field : {recipe.depth_unorm24, recipe.rasterization, recipe.centered_samples, recipe.single_raster_sample,
                     recipe.paired_samples})
    w.u8(field);
  w.u16(EmulationBits(recipe.known_emulations));
  w.u16(0);
  w.u16(EmulationBits(recipe.unneeded_pixel_emulations));
  w.u16(EmulationBits(recipe.unneeded_emulations));
  size_t samplers = w.bytes.size();
  WriteSamplers(w, recipe.pixel_samplers);
  WriteSamplers(w, recipe.samplers);
  return {std::move(w.bytes), samplers};
}

struct Parts {
  std::vector<ShaderIdentity> shaders;
  std::vector<Layout> layouts;
  std::vector<D3D11_BLEND_DESC1> blends;
};

// `part` reads which of a table's parts comes next, kNone for none
Recipe
ReadRecipe(Reader &r, const Parts &parts, auto &&part) {
  using namespace microsoft;
  Recipe recipe;
  uint32_t kind = r.u32();
  auto next = [&](Table table, size_t count) {
    uint32_t i = part(r, table);
    r.ok &= i == kNone || i < count;
    return r.ok ? i : kNone;
  };
  uint32_t shader = next(Shaders, parts.shaders.size()), pixel = next(Shaders, parts.shaders.size()),
           layout = next(Layouts, parts.layouts.size()), blend = next(Blends, parts.blends.size());
  r.ok &= kind <= 1 && shader != kNone && (kind == 0) == (blend != kNone);
  if (!r.ok)
    return recipe;
  recipe.shader = parts.shaders[shader];
  if (pixel != kNone)
    recipe.pixel = parts.shaders[pixel];
  if (layout != kNone)
    recipe.layout = parts.layouts[layout];
  if (blend != kNone)
    recipe.blend = parts.blends[blend];
  recipe.color_count = r.u32();
  for (auto &format : recipe.color_formats)
    format = r.u32();
  for (auto field : {&recipe.depth_format, &recipe.stencil_format, &recipe.topology, &recipe.sample_count,
                     &recipe.sample_mask, &recipe.clip_distances, &recipe.gs_passthrough})
    *field = r.u32();
  for (auto field : {&recipe.depth_unorm24, &recipe.rasterization, &recipe.centered_samples,
                     &recipe.single_raster_sample, &recipe.paired_samples})
    *field = r.flag();
  recipe.known_emulations = ReadEmulations(r);
  r.ok &= !r.u16();
  recipe.unneeded_pixel_emulations = ReadEmulations(r);
  recipe.unneeded_emulations = ReadEmulations(r);
  recipe.pixel_samplers = ReadSamplers(r);
  // schema 1 ends here: its builds gave only pixel shaders variants, and kept nothing of the other samplers
  if (!r.bytes.empty())
    recipe.samplers = ReadSamplers(r);
  r.ok &= !((recipe.unneeded_emulations | recipe.unneeded_pixel_emulations) & ~recipe.known_emulations);
  if (!r.ok)
    return recipe;
  if (kind == 1) {
    // nothing but its shader and that one's samplers
    Recipe alone;
    alone.shader = recipe.shader;
    alone.known_emulations = recipe.known_emulations;
    alone.unneeded_emulations = recipe.unneeded_emulations;
    alone.samplers = recipe.samplers;
    auto none = [](Writer &, Table, const std::string &) {};
    r.ok = recipe.compute() && pixel == kNone && layout == kNone &&
           WriteRecipe(recipe, none).bytes == WriteRecipe(alone, none).bytes;
    return recipe;
  }
  auto planes = [](uint32_t format) {
    return !format || (ORIGINAL_FORMAT(format) >= WMTPixelFormatDepth16Unorm &&
                       ORIGINAL_FORMAT(format) <= WMTPixelFormatX24_Stencil8);
  };
  r.ok = recipe.shader.stage == D3D10_SB_VERTEX_SHADER &&
         (!recipe.pixel || (recipe.pixel->stage == D3D10_SB_PIXEL_SHADER && recipe.rasterization)) &&
         recipe.color_count <= recipe.color_formats.size() && planes(recipe.depth_format) &&
         planes(recipe.stencil_format) && recipe.topology <= WMTPrimitiveTopologyClassTriangle &&
         std::has_single_bit(recipe.sample_count) && recipe.sample_count <= 8 &&
         recipe.clip_distances <= D3D11_CLIP_OR_CULL_DISTANCE_COUNT && recipe.gs_passthrough == ~0u;
  for (uint32_t i = 0; r.ok && i < recipe.color_formats.size(); i++)
    // a pixel format is Metal's with a swizzle above it (WMTPixelFormatCustomSwizzle)
    r.ok = !recipe.color_formats[i] || (i < recipe.color_count && recipe.color_formats[i] < 1u << 24);
  r.ok = r.ok && BlendRecord(NormalizedBlend(recipe.blend, recipe.color_count)) == BlendRecord(recipe.blend);
  return recipe;
}

// the parts' names in the store
void
PartKey(Writer &w, Table, const std::string &record) {
  Sha256Digest key{};
  if (!record.empty())
    key = Key(record);
  w.raw(key.data(), key.size());
}

} // namespace

bool
Recipe::compute() const {
  return shader.stage == microsoft::D3D11_SB_COMPUTE_SHADER;
}

void
SamplerFacts::bind(uint32_t slot, uint64_t sampler) {
  if (slot >= metadata.size() || !(used >> slot & 1))
    return;
  bound |= 1u << slot;
  metadata[slot] = sampler & kSamplerFacts;
}

Sha256Digest
KeyOf(const Recipe &recipe) {
  auto record = WriteRecipe(recipe, PartKey);
  return Key(std::string_view(record.bytes).substr(0, record.samplers));
}

std::string
StoreBatch(const Recipe &recipe) {
  Writer batch;
  auto row = [&](Table table, const Sha256Digest &key, std::string_view record) {
    batch.u32(table);
    batch.u32(uint32_t(record.size()));
    batch.raw(key.data(), key.size());
    batch.raw(record.data(), record.size());
  };
  auto record = WriteRecipe(recipe, [&](Writer &w, Table table, const std::string &part) {
    if (!part.empty())
      row(table, Key(part), part);
    PartKey(w, table, part);
  });
  row(Recipes, Key(std::string_view(record.bytes).substr(0, record.samplers)), record.bytes);
  return std::move(batch.bytes);
}

std::vector<Recipe>
ReadStore(std::string_view rows) {
  Parts parts;
  std::unordered_map<std::string, uint32_t> places[Recipes];
  std::vector<Recipe> recipes;
  Reader r{rows};
  uint32_t damaged = 0;
  while (r.ok && !r.bytes.empty()) {
    Row row;
    row.table = r.u32();
    row.size = r.u32();
    r.raw(row.key.data(), row.key.size());
    if (!r.ok || r.bytes.size() < row.size) {
      damaged++;
      break;
    }
    std::string_view bytes = r.bytes.substr(0, row.size);
    r.bytes.remove_prefix(row.size);
    Reader record{bytes};
    if (row.table < Recipes && Key(bytes) != row.key) {
      damaged++;
      continue;
    }
    auto keep = [&](auto &table, auto &&part) {
      if (record.whole()) {
        places[row.table].emplace(AsString(row.key), uint32_t(table.size()));
        table.push_back(part);
      }
    };
    if (row.table == Shaders) {
      keep(parts.shaders, ReadShader(record));
    } else if (row.table == Layouts) {
      keep(parts.layouts, ReadLayout(record));
    } else if (row.table == Blends) {
      keep(parts.blends, ReadBlend(record));
    } else {
      auto recipe = ReadRecipe(record, parts, [&](Reader &from, Table table) {
        Sha256Digest key;
        from.raw(key.data(), key.size());
        if (key == Sha256Digest{})
          return kNone;
        auto place = places[table].find(AsString(key));
        from.ok &= place != places[table].end();
        return from.ok ? place->second : kNone;
      });
      record.ok &= row.table == Recipes && record.whole() && KeyOf(recipe) == row.key;
      if (record.ok)
        recipes.push_back(std::move(recipe));
    }
    damaged += !record.whole();
  }
  if (damaged)
    WARN("recipes: left out ", damaged, " damaged rows");
  return recipes;
}

std::string
WriteSeed(const std::vector<Recipe> &recipes) {
  std::string tables[Tables];
  uint32_t counts[Tables] = {};
  std::unordered_map<std::string, uint32_t> places[Recipes];
  for (auto &recipe : recipes) {
    tables[Recipes] += WriteRecipe(recipe, [&](Writer &w, Table table, const std::string &part) {
      if (part.empty())
        return w.u32(kNone);
      auto [place, added] = places[table].emplace(part, counts[table]);
      if (added) {
        tables[table] += part;
        counts[table]++;
      }
      w.u32(place->second);
    }).bytes;
    counts[Recipes]++;
  }
  Writer w;
  w.raw(kSeedMagic, sizeof(kSeedMagic));
  w.u32(kRecipeSchema);
  w.u32(0);
  std::string payload;
  for (uint32_t i = 0; i < Tables; i++) {
    w.u32(counts[i]);
    w.u32(uint32_t(payload.size()));
    w.u32(uint32_t(tables[i].size()));
    payload += tables[i];
  }
  w.u32(uint32_t(payload.size()));
  auto digest = Key(payload);
  w.raw(digest.data(), digest.size());
  return w.bytes + payload;
}

std::optional<std::vector<Recipe>>
ReadSeed(std::string_view seed, const Sha256Digest &sha256) {
  if (seed.size() < kSeedHeader || Key(seed) != sha256)
    return {};
  Reader header{seed.substr(0, kSeedHeader)};
  char magic[sizeof(kSeedMagic)];
  header.raw(magic, sizeof(magic));
  uint32_t schema = header.u32(), features = header.u32();
  if (memcmp(magic, kSeedMagic, sizeof(magic)) || schema != kRecipeSchema || features)
    return {};
  uint32_t counts[Tables];
  Reader tables[Tables];
  std::string_view payload = seed.substr(kSeedHeader), rest = payload;
  for (uint32_t i = 0; i < Tables; i++) {
    counts[i] = header.u32();
    uint32_t offset = header.u32(), size = header.u32();
    if (offset != payload.size() - rest.size() || size > rest.size())
      return {};
    tables[i].bytes = rest.substr(0, size);
    rest.remove_prefix(size);
  }
  uint32_t payload_size = header.u32();
  Sha256Digest payload_digest;
  header.raw(payload_digest.data(), payload_digest.size());
  if (!header.whole() || !rest.empty() || payload_size != payload.size() || payload_digest != Key(payload))
    return {};
  Parts parts;
  std::vector<Recipe> recipes;
  // a table ends with its last record: one that is short of records or has bytes left makes the seed invalid
  auto read = [&](Table table, auto &into, auto &&one) {
    for (uint32_t i = 0; tables[table].ok && i < counts[table]; i++)
      into.push_back(one(tables[table]));
    return tables[table].whole();
  };
  if (!read(Shaders, parts.shaders, ReadShader) || !read(Layouts, parts.layouts, ReadLayout) ||
      !read(Blends, parts.blends, ReadBlend) || !read(Recipes, recipes, [&](Reader &r) {
        return ReadRecipe(r, parts, [](Reader &from, Table) { return from.u32(); });
      }))
    return {};
  return recipes;
}

std::optional<Recipe>
RecipeOf(const MTL_GRAPHICS_PIPELINE_DESC &desc, const SamplerFacts &samplers, const SamplerFacts &pixel_samplers) {
  if (!desc.VertexShader || !desc.BlendState || desc.HullShader || desc.DomainShader || desc.GeometryShader ||
      desc.SOLayout || desc.GSStripTopology || desc.GSPassthrough != ~0u || desc.InputPrimitive || desc.PassThrough ||
      desc.QuadLines || desc.DiamondLines || desc.DepthBias || desc.ForcedSamples || desc.PipelineStatistics ||
      desc.IndexBufferFormat != SM50_INDEX_BUFFER_FORMAT_NONE)
    return {};
  Recipe recipe;
  recipe.shader = desc.VertexShader->identity();
  if (desc.PixelShader)
    recipe.pixel = desc.PixelShader->identity();
  if (desc.InputLayout) {
    MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC *elements;
    uint32_t count = desc.InputLayout->input_layout_element(&elements);
    recipe.layout.emplace(desc.InputLayout->input_slot_mask(), MTL_INPUT_LAYOUT_DESC(elements, elements + count));
  }
  D3D11_BLEND_DESC1 blend;
  desc.BlendState->GetDesc1(&blend);
  recipe.blend = NormalizedBlend(blend, desc.NumColorAttachments);
  recipe.color_count = desc.NumColorAttachments;
  for (uint32_t i = 0; i < desc.NumColorAttachments; i++)
    recipe.color_formats[i] = desc.ColorAttachmentFormats[i];
  recipe.depth_format = desc.DepthFormat;
  recipe.stencil_format = desc.StencilFormat;
  recipe.topology = desc.TopologyClass;
  recipe.sample_count = desc.SampleCount;
  recipe.sample_mask = desc.SampleMask;
  recipe.clip_distances = desc.ClipDistances;
  recipe.gs_passthrough = desc.GSPassthrough;
  recipe.depth_unorm24 = desc.DepthUnorm24;
  recipe.rasterization = desc.RasterizationEnabled;
  recipe.centered_samples = desc.CenteredSamples;
  recipe.single_raster_sample = desc.SingleRasterSample;
  recipe.paired_samples = desc.PairedSamples;
  recipe.known_emulations = kSamplerEmulations;
  recipe.unneeded_emulations = desc.UnneededVertexEmulations;
  recipe.unneeded_pixel_emulations = desc.UnneededPixelEmulations;
  recipe.samplers = samplers;
  recipe.pixel_samplers = pixel_samplers;
  return recipe;
}

Recipe
RecipeOf(const MTL_COMPUTE_PIPELINE_DESC &desc, const SamplerFacts &samplers) {
  Recipe recipe;
  recipe.shader = desc.ComputeShader->identity();
  recipe.known_emulations = kSamplerEmulations;
  recipe.unneeded_emulations = desc.UnneededEmulations;
  recipe.samplers = samplers;
  return recipe;
}

std::optional<SM50_SHADER_FLAG>
UnneededEmulations(const Recipe &recipe, const MTL_SHADER_REFLECTION &shader, bool pixel) {
  auto &samplers = pixel ? recipe.pixel_samplers : recipe.samplers;
  // with `unknown` for the samplers the recipe says nothing of
  auto unneeded = [&](uint64_t unknown) {
    uint32_t flags = 0;
    for (auto emulation : kEmulationBits) {
      SamplerEmulation bound;
      for (uint32_t slot = 0; slot < samplers.metadata.size(); slot++)
        bound.bind(slot, recipe.known_emulations & emulation && samplers.used >> slot & 1 ? samplers.metadata[slot]
                                                                                           : unknown);
      flags |= bound.unneeded(shader, pixel) & emulation;
    }
    return SM50_SHADER_FLAG(flags);
  };
  // one that needs every emulation its slot can need
  constexpr uint64_t any =
      kReduction | kAnisotropy | kBias | uint64_t(WMTCompareFunctionEqual) << SM50_SAMPLER_METADATA_COMPARE;
  auto flags = unneeded(0);
  return flags == unneeded(any) ? std::optional(flags) : std::nullopt;
}

bool
Describe(const Recipe &recipe, ManagedShader vertex, ManagedShader pixel, ManagedInputLayout layout,
         IMTLD3D11BlendState *blend, MTL_GRAPHICS_PIPELINE_DESC &desc) {
  // a draw without a pixel shader leaves out every emulation
  auto unneeded = UnneededEmulations(recipe, vertex->reflection(), false);
  auto unneeded_pixel = pixel ? UnneededEmulations(recipe, pixel->reflection(), true) : kSamplerEmulations;
  if (!unneeded || !unneeded_pixel)
    return false;
  desc = {};
  desc.VertexShader = vertex;
  desc.PixelShader = pixel;
  desc.BlendState = blend;
  desc.InputLayout = layout;
  desc.NumColorAttachments = recipe.color_count;
  for (uint32_t i = 0; i < recipe.color_formats.size(); i++)
    desc.ColorAttachmentFormats[i] = WMTPixelFormat(recipe.color_formats[i]);
  desc.DepthFormat = WMTPixelFormat(recipe.depth_format);
  desc.StencilFormat = WMTPixelFormat(recipe.stencil_format);
  desc.DepthUnorm24 = recipe.depth_unorm24;
  desc.TopologyClass = WMTPrimitiveTopologyClass(recipe.topology);
  desc.RasterizationEnabled = recipe.rasterization;
  desc.SampleCount = uint8_t(recipe.sample_count);
  desc.SampleMask = recipe.sample_mask;
  desc.CenteredSamples = recipe.centered_samples;
  desc.SingleRasterSample = recipe.single_raster_sample;
  desc.PairedSamples = recipe.paired_samples;
  desc.ClipDistances = recipe.clip_distances;
  desc.GSPassthrough = recipe.gs_passthrough;
  desc.UnneededVertexEmulations = *unneeded;
  desc.UnneededGeometryEmulations = kSamplerEmulations;
  desc.UnneededPixelEmulations = *unneeded_pixel;
  return true;
}

bool
Describe(const Recipe &recipe, ManagedShader shader, MTL_COMPUTE_PIPELINE_DESC &desc) {
  auto unneeded = UnneededEmulations(recipe, shader->reflection(), false);
  if (unneeded)
    desc = {shader, *unneeded};
  return bool(unneeded);
}

RecipeStore &
RecipeStore::getInstance() {
  static RecipeStore store;
  return store;
}

RecipeStore::RecipeStore() {
  auto directory = ShaderCacheDirectory();
  if (directory.empty())
    return;
  path_ = directory + "recipes_d3d11.db";
  journal_ = WMT::RecipeJournal::alloc_init(path_.c_str());
  if (!journal_)
    WARN("recipes: ", path_, " can't be opened, and no pipeline's recipe is kept");
}

void
RecipeStore::record(const std::optional<Recipe> &recipe) {
  if (!recipe)
    unrecorded_++;
  if (!recipe || !journal_)
    return;
  auto batch = StoreBatch(*recipe);
  journal_.merge(batch.data(), batch.size());
}

std::vector<Recipe>
RecipeStore::load() {
  WMT::Reference<WMT::DispatchData> stored;
  if (journal_)
    stored = journal_.load();
  if (!stored)
    return {};
  std::string rows(stored.getBytes(nullptr, 0), '\0');
  stored.getBytes(rows.data(), rows.size());
  return ReadStore(rows);
}

bool
RecipeStore::flush() {
  return !journal_ || journal_.flush();
}

// one recipe's way through the scheduler: its first run makes the pipeline and waits for it, its second counts it
class PipelineReplay::Task final : public ThreadpoolWork {
public:
  Task(PipelineReplay &replay, Entry &entry, size_t number, const MTL_GRAPHICS_PIPELINE_DESC &desc,
       const MTL_COMPUTE_PIPELINE_DESC &compute)
      : replay_(replay), entry_(entry), number_(number), desc_(desc), compute_(compute) {}

  ThreadpoolWork *
  RunThreadpoolWork() override {
    auto &builder = replay_.builder_;
    bool compute = entry_.recipe.compute(), cancelled = false;
    if (!pipeline_ && !(cancelled = number_ < replay_.cancelled_.load())) {
      pipeline_ = compute ? builder.BuildCompute(compute_) : builder.BuildGraphics(desc_);
      return pipeline_;
    }
    bool built = !cancelled && builder.Succeeded(pipeline_, compute);
    std::lock_guard lock(replay_.mutex_);
    replay_.pending_--;
    entry_.state = cancelled ? State::Idle : State::Finished;
    replay_.built_ += built;
    replay_.failed_ += !cancelled && !built;
    return this;
  }
  bool
  GetIsDone() override {
    return done_;
  }
  void
  SetIsDone(bool done) override {
    done_ = done;
  }

private:
  PipelineReplay &replay_;
  Entry &entry_;
  const size_t number_;
  MTL_GRAPHICS_PIPELINE_DESC desc_;
  MTL_COMPUTE_PIPELINE_DESC compute_;
  ThreadpoolWork *pipeline_ = nullptr;
  std::atomic_bool done_ = false;
};

PipelineReplay::PipelineReplay(Builder &builder) : builder_(builder) {}
PipelineReplay::~PipelineReplay() = default;

void
PipelineReplay::LoadStore() {
  if (!std::exchange(loaded_, true))
    Add(RecipeStore::getInstance().load());
}

void
PipelineReplay::Add(std::vector<Recipe> &&recipes) {
  for (auto &recipe : recipes) {
    if (!keys_.insert(AsString(KeyOf(recipe))).second)
      continue;
    wanted_.emplace(recipe.shader.sha1, recipe.shader);
    if (recipe.pixel)
      wanted_.emplace(recipe.pixel->sha1, *recipe.pixel);
    entries_.push_back({std::move(recipe)});
  }
}

HRESULT
PipelineReplay::LoadSeed(const void *seed, uint64_t size, const Sha256Digest &sha256) {
  constexpr uint64_t kMaxSeed = 64 << 20;
  if (!seed || size > kMaxSeed)
    return E_INVALIDARG;
  auto recipes = ReadSeed({static_cast<const char *>(seed), size_t(size)}, sha256);
  if (!recipes)
    return E_INVALIDARG;
  std::lock_guard lock(mutex_);
  // this Mac's own go first
  LoadStore();
  Add(std::move(*recipes));
  return S_OK;
}

HRESULT
PipelineReplay::ProvideShader(const void *bytecode, uint64_t size) {
  if (!bytecode || !size || size > UINT32_MAX)
    return E_INVALIDARG;
  ShaderIdentity shader;
  {
    auto sha1 = Sha1HashState::compute(bytecode, size);
    std::lock_guard lock(mutex_);
    LoadStore();
    auto wanted = wanted_.find(sha1);
    if (wanted == wanted_.end())
      return S_FALSE;
    shader = wanted->second;
  }
  if (shader.byte_length != size || Sha256(bytecode, size) != shader.sha256)
    return E_INVALIDARG;
  if (builder_.HasShader(shader))
    return S_FALSE;
  return builder_.AddShader(bytecode, shader) ? S_OK : E_INVALIDARG;
}

uint32_t
PipelineReplay::Enqueue() {
  std::lock_guard lock(mutex_);
  LoadStore();
  uint32_t queued = 0;
  for (auto &entry : entries_) {
    auto &recipe = entry.recipe;
    if (entry.state != State::Idle || !builder_.HasShader(recipe.shader) ||
        (recipe.pixel && !builder_.HasShader(*recipe.pixel)))
      continue;
    MTL_GRAPHICS_PIPELINE_DESC desc{};
    MTL_COMPUTE_PIPELINE_DESC compute{};
    if (!(recipe.compute() ? builder_.DescribeRecipe(recipe, compute) : builder_.DescribeRecipe(recipe, desc))) {
      entry.state = State::Finished;
      skipped_++;
      continue;
    }
    entry.state = State::Queued;
    pending_++;
    queued++;
    builder_.SubmitReplay(
        tasks_.emplace_back(std::make_unique<Task>(*this, entry, tasks_.size(), desc, compute)).get()
    );
  }
  return queued;
}

void
PipelineReplay::Progress(MULLION_PREWARM_PROGRESS &progress) {
  std::lock_guard lock(mutex_);
  LoadStore();
  progress.Recipes = uint32_t(entries_.size());
  progress.WantedShaders = uint32_t(wanted_.size());
  progress.KnownShaders = 0;
  for (auto &[sha1, shader] : wanted_)
    progress.KnownShaders += builder_.HasShader(shader);
  progress.Pending = pending_;
  progress.Built = built_;
  progress.Failed = failed_;
  progress.Skipped = skipped_;
  progress.Unrecorded = RecipeStore::getInstance().unrecorded();
}

void
PipelineReplay::Cancel() {
  std::lock_guard lock(mutex_);
  cancelled_ = tasks_.size();
}

} // namespace mullion::replay
