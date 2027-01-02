// contract: a vertex shader pulls its attributes without a branch, and each reads what D3D11's Input Assembler gives.
// the element of VertexID or of the stepped instance is at offset + stride * index in unsigned 32-bit arithmetic,
// which wraps (D3D11.3 functional spec 8.19.1). one that does not lie in the bound range reads as 0 in its format's
// components and as the defaults (0, 0, 0, 1) in the others (8.19.2, 19.1.3.3), and a slot without a buffer as 0 in
// all four (8.20). https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
//
// each case is a vs_5_0 that moves its inputs to its outputs. the converted function must be one block, and reads no
// byte but those bound and the table of vertex buffers (evaluated.hpp)
#include "evaluated.hpp"
#include "air_operations.hpp"
#include <algorithm>
#include <bit>
#include <cmath>

using mullion::air::MTLAttributeFormat;

// ---- the shader ----

// the module of the shader with these elements, or none
static std::unique_ptr<llvm::Module>
pulling(std::vector<SM50_IA_INPUT_ELEMENT> elements, llvm::LLVMContext &context) {
  Words body;
  for (uint32_t i = 0; i < elements.size(); i++)
    instruction(body, D3D10_SB_OPCODE_MOV, {operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask(0xf), {i}),
                                            operand(D3D10_SB_OPERAND_TYPE_INPUT, swizzle(), {i})});
  SM50_SHADER_IA_INPUT_LAYOUT_DATA layout{};
  layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
  layout.num_elements = elements.size();
  layout.elements = elements.data();
  for (auto &element : elements)
    layout.slot_mask |= 1u << element.slot;
  return converted(vertex_shader(elements.size(), elements.size(), body), &layout, context);
}

// ---- the formats ----

enum Kind { UInt, SInt, Float, UNorm, SNorm, RGB10A2_UInt, RGB10A2_UNorm, RG11B10_Float, RGB9E5_Float };

struct Format {
  const char *name;
  MTLAttributeFormat format;
  Kind kind;
  uint32_t bits, count;
  bool bgr = false;

  uint32_t size() const { return kind >= RGB10A2_UInt ? 4 : bits / 8 * count; }
  bool integer() const { return kind == UInt || kind == SInt || kind == RGB10A2_UInt; }
};

static const Format formats[] = {
#define F(name, ...) {#name, MTLAttributeFormat::name, __VA_ARGS__}
    F(UChar, UInt, 8, 1), F(UChar2, UInt, 8, 2), F(UChar4, UInt, 8, 4),
    F(Char, SInt, 8, 1), F(Char2, SInt, 8, 2), F(Char4, SInt, 8, 4),
    F(UShort, UInt, 16, 1), F(UShort2, UInt, 16, 2), F(UShort4, UInt, 16, 4),
    F(Short, SInt, 16, 1), F(Short2, SInt, 16, 2), F(Short4, SInt, 16, 4),
    F(UInt, UInt, 32, 1), F(UInt2, UInt, 32, 2), F(UInt3, UInt, 32, 3), F(UInt4, UInt, 32, 4),
    F(Int, SInt, 32, 1), F(Int2, SInt, 32, 2), F(Int3, SInt, 32, 3), F(Int4, SInt, 32, 4),
    F(Half, Float, 16, 1), F(Half2, Float, 16, 2), F(Half4, Float, 16, 4),
    F(Float, Float, 32, 1), F(Float2, Float, 32, 2), F(Float3, Float, 32, 3), F(Float4, Float, 32, 4),
    F(UCharNormalized, UNorm, 8, 1), F(UChar2Normalized, UNorm, 8, 2), F(UChar4Normalized, UNorm, 8, 4),
    F(CharNormalized, SNorm, 8, 1), F(Char2Normalized, SNorm, 8, 2), F(Char4Normalized, SNorm, 8, 4),
    F(UShortNormalized, UNorm, 16, 1), F(UShort2Normalized, UNorm, 16, 2), F(UShort4Normalized, UNorm, 16, 4),
    F(ShortNormalized, SNorm, 16, 1), F(Short2Normalized, SNorm, 16, 2), F(Short4Normalized, SNorm, 16, 4),
    F(UChar4Normalized_BGRA, UNorm, 8, 4, true),
    F(UInt1010102, RGB10A2_UInt, 0, 4), F(UInt1010102Normalized, RGB10A2_UNorm, 0, 4),
    F(FloatRG11B10, RG11B10_Float, 0, 3), F(FloatRGB9E5, RGB9E5_Float, 0, 3),
#undef F
};
// four bytes, of which the last is no component
static const Format bgrx{"UChar4Normalized_BGRX", MTLAttributeFormat::UChar4Normalized_BGRX, UNorm, 8, 4, true};

static uint32_t
float_bits(double value) {
  return std::bit_cast<uint32_t>(float(value));
}
// a float of 5 exponent and `mantissa` mantissa bits, finite
static double
small_float(uint32_t raw, uint32_t mantissa) {
  uint32_t exponent = raw >> mantissa & 0x1f, fraction = raw & ((1u << mantissa) - 1);
  return exponent ? std::ldexp((1u << mantissa) + fraction, int(exponent) - 15 - int(mantissa))
                  : std::ldexp(fraction, -14 - int(mantissa));
}

// component `i` of the element at `data`, as the shader's register has it (D3D11.3 3.2 and 19.1)
static uint32_t
component(Kind kind, uint32_t bits, const uint8_t *data, uint32_t i) {
  uint32_t raw = 0;
  if (kind >= RGB10A2_UInt)
    memcpy(&raw, data, 4);
  else
    memcpy(&raw, data + i * bits / 8, bits / 8);
  auto extended = kind == SInt || kind == SNorm ? int32_t(raw << (32 - bits)) >> (32 - bits) : 0;
  switch (kind) {
  case UInt: return raw;
  case SInt: return extended;
  case Float: return bits == 32 ? raw : float_bits((raw >> 15 ? -1 : 1) * small_float(raw & 0x7fff, 10));
  case UNorm: return float_bits(double(raw) / ((1u << bits) - 1));
  case SNorm: return float_bits(std::max(double(extended) / ((1u << (bits - 1)) - 1), -1.0));
  case RGB10A2_UInt: return i == 3 ? raw >> 30 : raw >> (10 * i) & 0x3ff;
  case RGB10A2_UNorm: return i == 3 ? float_bits((raw >> 30) / 3.0) : float_bits((raw >> (10 * i) & 0x3ff) / 1023.0);
  case RG11B10_Float: return float_bits(i == 2 ? small_float(raw >> 22, 5) : small_float(raw >> (11 * i) & 0x7ff, 6));
  case RGB9E5_Float: return float_bits(std::ldexp(raw >> (9 * i) & 0x1ff, int(raw >> 27) - 24));
  }
  return 0;
}

// what a register reads of the element at `data`, or of one that is not inside its buffer (null)
static Value4
expected(const Format &format, const uint8_t *data) {
  static const uint8_t zeros[16] = {};
  bool padded = format.format == MTLAttributeFormat::UChar4Normalized_BGRX;
  Value4 value{0, 0, 0, format.integer() ? 1 : float_bits(1)};
  for (uint32_t i = 0; i < format.count - padded; i++)
    value[format.bgr && i < 3 ? 2 - i : i] = component(format.kind, format.bits, data ? data : zeros, i);
  return value;
}

// ---- the evaluation ----

// what one of AIR's functions that decode returns (Metal Shading Language Specification, "Pack and Unpack Functions")
static llvm::Constant *
decoded(llvm::StringRef name, llvm::Constant *source, llvm::Type *type, const llvm::DataLayout &layout) {
  using namespace llvm;
  Kind kind;
  uint32_t bits = 0, count = isa<FixedVectorType>(type) ? cast<FixedVectorType>(type)->getNumElements() : 1;
  if (name.startswith("air.convert.f."))
    kind = Float, bits = 16;
  else if (name.consume_front("air.unpack.unorm.rgb10a2."))
    kind = RGB10A2_UNorm;
  else if (name.consume_front("air.unpack.unorm.rg11b10f."))
    kind = RG11B10_Float;
  else if (name.consume_front("air.unpack.unorm.rgb9e5."))
    kind = RGB9E5_Float;
  else if (name.consume_front("air.unpack.unorm") || name.consume_front("air.unpack.snorm")) {
    kind = name.data()[-5] == 'u' ? UNorm : SNorm;
    if (name.split('x').second.split('.').first.getAsInteger(10, bits))
      return nullptr;
  } else
    return nullptr;
  auto whole = dyn_cast_or_null<ConstantInt>(ConstantFoldConstant(
      ConstantExpr::getBitCast(source, IntegerType::get(type->getContext(), layout.getTypeSizeInBits(source->getType()))),
      layout
  ));
  if (!whole)
    return nullptr;
  uint64_t raw = whole->getZExtValue();
  std::array<uint32_t, 4> out;
  for (uint32_t i = 0; i < count; i++)
    out[i] = component(kind, bits, (const uint8_t *)&raw, i);
  return constant(type, (const uint8_t *)out.data(), layout);
}

// ---- the cases ----

struct Entry {
  uint64_t address;
  uint32_t stride, length;
};
constexpr uint64_t kTable = 0x7000000, kBuffer = 0x100000000;

// the table and what its entries have bound: an unbound slot has the address 0, and of a buffer too large to fill
// nothing is mapped
static Memory
bound(const std::vector<Entry> &entries) {
  Memory memory;
  auto &table = memory.ranges[kTable];
  table.resize(entries.size() * sizeof(Entry));
  memcpy(table.data(), entries.data(), table.size());
  for (auto &entry : entries)
    if (entry.address && entry.length <= 4096)
      for (uint32_t i = 0; i < entry.length; i++)
        // no byte ends a float that is infinite or not a number
        memory.ranges[entry.address].push_back((i * 89 + 151 + uint8_t(entry.address >> 32) * 7) & 0xbf);
  return memory;
}

struct Draw {
  uint32_t vertex = 0, base_vertex = 0, instance = 0, base_instance = 0; // the first and third with their base
};

static std::vector<Value4>
pulled(llvm::Module &module, const Memory &memory, const Draw &draw, uint32_t outputs) {
  return evaluate(
      module, memory,
      {{"air.buffer", kTable},
       {"air.vertex_id", draw.vertex},
       {"air.base_vertex", draw.base_vertex},
       {"air.instance_id", draw.instance},
       {"air.base_instance", draw.base_instance}},
      outputs, decoded
  );
}

static unsigned
check_no_branch(const std::string &what, llvm::Module &module) {
  auto function = llvm::mdconst::extract<llvm::Function>(module.getNamedMetadata("air.vertex")->getOperand(0)->getOperand(0));
  if (function->size() == 1)
    return 0;
  printf("wrong: %s: the vertex function has %zu blocks, want 1\n", what.c_str(), function->size());
  return 1;
}

// one element of `format` per vertex at `offset`, with every size of buffer around the element's end
static unsigned
check_format(const Format &format, uint32_t offset) {
  llvm::LLVMContext context;
  auto name = std::string(format.name) + " at " + std::to_string(offset);
  auto module = pulling({{0, 0, offset, uint32_t(format.format), 0, 0}}, context);
  if (!module)
    return 1;
  if (check_no_branch(name, *module))
    return 1;
  unsigned wrong = 0;
  auto element_in = [&](const Memory &memory, Entry entry, uint32_t vertex) {
    uint32_t at = offset + entry.stride * vertex; // wraps
    bool inside = uint64_t(at) + format.size() <= entry.length;
    auto want = !entry.address ? Value4{} : expected(format, inside ? memory.at(entry.address + at, format.size()) : nullptr);
    char what[128];
    snprintf(what, sizeof(what), "%s, vertex %#x, stride %u, %u bytes%s", name.c_str(), vertex, entry.stride,
             entry.length, entry.address ? "" : ", not bound");
    wrong += check(what, pulled(*module, memory, {.vertex = vertex}, 1), {want});
  };
  auto element = [&](Entry entry, uint32_t vertex) { element_in(bound({entry}), entry, vertex); };
  constexpr uint32_t stride = 16;
  uint32_t end = offset + stride + format.size();
  for (uint32_t length = 0; length <= end + 1; length++)
    element({kBuffer, stride, length}, 1);
  for (uint32_t vertex : {0u, 2u, 3u, 0x7fffffffu / stride})
    element({kBuffer, stride, end}, vertex);
  // an element that lies past 32 bits, or wraps into the buffer: VertexID is BaseVertexLocation -1 or -2 of vertex 0
  for (uint32_t vertex : {0xffffffffu, 0xfffffffeu, 0x10000001u})
    element({kBuffer, stride, 64}, vertex);
  // an element past 2 GB, of a buffer that is mapped only around it
  Entry large{kBuffer, stride, 0xffffffff};
  Memory memory = bound({large, {kBuffer + 0x80000000, 0, 64}});
  element_in(memory, large, 0x80000000 / stride);
  // one element for every vertex
  for (uint32_t length : {offset + format.size() - 1, offset + format.size()})
    for (uint32_t vertex : {0u, 5u, 0xffffffffu})
      element({kBuffer, 0, length}, vertex);
  element({0, 0, 0}, 1);
  // Direct3D 12 passes on what the view has beside its null address
  element({0, stride, 64}, 1);
  return wrong;
}

// elements of slots 1, 3 and 6, whose entries follow each other in the table: per vertex, and per instance at the
// rates 2 and 0
static unsigned
check_steps() {
  llvm::LLVMContext context;
  const Format &format = *std::ranges::find(formats, MTLAttributeFormat::UShort2, &Format::format);
  constexpr uint32_t offsets[] = {4, 8, 0}, strides[] = {12, 16, 8}, elements = 6;
  auto id = uint32_t(format.format);
  auto module =
      pulling({{0, 1, offsets[0], id, 0, 0}, {1, 3, offsets[1], id, 1, 2}, {2, 6, offsets[2], id, 1, 0}}, context);
  if (!module)
    return 1;
  if (check_no_branch("three slots", *module))
    return 1;
  unsigned wrong = 0;
  // each slot in turn without a buffer, then none
  for (uint32_t unbound = 0; unbound < 4; unbound++) {
    std::vector<Entry> entries;
    for (uint32_t i = 0; i < 3; i++)
      entries.push_back(unbound == i ? Entry{} : Entry{kBuffer * (i + 1), strides[i], strides[i] * elements});
    auto memory = bound(entries);
    for (uint32_t base : {0u, 1u, 5u})
      for (uint32_t i = 0; i < 8; i++) {
        uint32_t indices[] = {base + i, base + i / 2, base};
        std::vector<Value4> want;
        for (uint32_t e = 0; e < 3; e++) {
          uint32_t at = offsets[e] + strides[e] * indices[e];
          want.push_back(
              unbound == e ? Value4{}
                           : expected(format, at + format.size() <= entries[e].length
                                                  ? memory.at(entries[e].address + at, format.size())
                                                  : nullptr)
          );
        }
        char what[96];
        snprintf(what, sizeof(what), "three slots, vertex and instance %u from %u, slot %u not bound", i, base, unbound);
        wrong += check(what, pulled(*module, memory, {base + i, base, base + i, base}, 3), want);
      }
  }
  return wrong;
}

int
main() {
  unsigned wrong = 0;
  for (uint32_t offset : {0u, 20u}) {
    for (auto &format : formats)
      wrong += check_format(format, offset);
    wrong += check_format(bgrx, offset);
  }
  wrong += check_steps();
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
