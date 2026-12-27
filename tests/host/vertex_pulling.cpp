// contract: a vertex shader pulls its attributes without a branch, and each reads what D3D11's Input Assembler gives.
// the element of VertexID or of the stepped instance is at offset + stride * index in unsigned 32-bit arithmetic,
// which wraps (D3D11.3 functional spec 8.19.1). one that does not lie in the bound range reads as 0 in its format's
// components and as the defaults (0, 0, 0, 1) in the others (8.19.2, 19.1.3.3), and a slot without a buffer as 0 in
// all four (8.20). https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
//
// each case is a vs_5_0 written here from the tokenized program format that moves its inputs to its outputs. the
// converted function must be one block, and is evaluated by LLVM's constant folding over a memory that has only the
// bytes bound and the table of vertex buffers: any other read is a failure, whatever becomes of its value
#include "DXBCParser/BlobContainer.h"
#include "air_operations.hpp"
#include "airconv_public.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace microsoft;
using mullion::air::MTLAttributeFormat;
using Value4 = std::array<uint32_t, 4>;

// ---- the shader ----

static void
append(std::vector<uint32_t> &program, std::initializer_list<long long> tokens) {
  program.insert(program.end(), tokens.begin(), tokens.end());
}
static long long
opcode(D3D10_SB_OPCODE_TYPE type, uint32_t length) {
  return ENCODE_D3D10_SB_OPCODE_TYPE(type) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(length);
}
static long long
operand(D3D10_SB_OPERAND_TYPE type, long long selection) {
  return ENCODE_D3D10_SB_OPERAND_TYPE(type) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) |
         ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | selection;
}

// an ISGN or OSGN part of `count` uint4 elements, <name>0 on, in registers 0 on
static std::vector<uint8_t>
signature(const char *name, uint32_t count) {
  struct Element {
    uint32_t name, index, system_value, component_type, reg;
    uint8_t mask, used, pad[2];
  };
  uint32_t header[2] = {count, 8}, names = sizeof(header) + count * sizeof(Element);
  std::vector<uint8_t> out(names);
  memcpy(out.data(), header, sizeof(header));
  for (uint32_t i = 0; i < count; i++) {
    Element element{names, i, 0, 1 /* D3D_REGISTER_COMPONENT_UINT32 */, i, 0xf, 0xf, {}};
    memcpy(out.data() + sizeof(header) + i * sizeof(Element), &element, sizeof(element));
  }
  out.insert(out.end(), name, name + strlen(name) + 1);
  out.resize((out.size() + 3) & ~size_t(3));
  return out;
}

// vs_5_0: o<i> (TEXCOORD<i>) = v<i>
static std::vector<uint8_t>
vertex_shader(uint32_t inputs) {
  std::vector<uint32_t> program{ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(D3D10_SB_VERTEX_SHADER, 5, 0), 0};
  const long long all = ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
                        D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL,
                  xyzw = ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
                         D3D10_SB_OPERAND_4_COMPONENT_NOSWIZZLE;
  for (uint32_t i = 0; i < inputs; i++)
    append(program, {opcode(D3D10_SB_OPCODE_DCL_INPUT, 3), operand(D3D10_SB_OPERAND_TYPE_INPUT, all), i});
  for (uint32_t i = 0; i < inputs; i++)
    append(program, {opcode(D3D10_SB_OPCODE_DCL_OUTPUT, 3), operand(D3D10_SB_OPERAND_TYPE_OUTPUT, all), i});
  for (uint32_t i = 0; i < inputs; i++)
    append(program, {opcode(D3D10_SB_OPCODE_MOV, 5), operand(D3D10_SB_OPERAND_TYPE_OUTPUT, all), i,
                     operand(D3D10_SB_OPERAND_TYPE_INPUT, xyzw), i});
  append(program, {opcode(D3D10_SB_OPCODE_RET, 1)});
  program[1] = ENCODE_D3D10_SB_TOKENIZED_PROGRAM_LENGTH(program.size());

  auto input = signature("ATTRIBUTE", inputs), output = signature("TEXCOORD", inputs);
  struct {
    DXBCFourCC fourcc;
    const void *data;
    size_t size;
  } blobs[] = {{DXBC_InputSignature, input.data(), input.size()},
               {DXBC_OutputSignature, output.data(), output.size()},
               {DXBC_GenericShaderEx, program.data(), program.size() * sizeof(uint32_t)}};
  std::vector<uint8_t> out(sizeof(DXBCHeader) + std::size(blobs) * sizeof(uint32_t));
  for (size_t i = 0; i < std::size(blobs); i++) {
    uint32_t offset = out.size();
    memcpy(out.data() + sizeof(DXBCHeader) + i * sizeof(uint32_t), &offset, sizeof(offset));
    DXBCBlobHeader blob{blobs[i].fourcc, uint32_t(blobs[i].size)};
    out.insert(out.end(), (const uint8_t *)&blob, (const uint8_t *)(&blob + 1));
    out.insert(out.end(), (const uint8_t *)blobs[i].data, (const uint8_t *)blobs[i].data + blobs[i].size);
  }
  DXBCHeader header{};
  header.DXBCHeaderFourCC = DXBC_FOURCC_NAME;
  header.Version = {DXBC_MAJOR_VERSION, DXBC_MINOR_VERSION};
  header.ContainerSizeInBytes = out.size();
  header.BlobCount = std::size(blobs);
  memcpy(out.data(), &header, sizeof(header));
  return out;
}

// the module of the shader with these elements, or none
static std::unique_ptr<llvm::Module>
converted(std::vector<SM50_IA_INPUT_ELEMENT> elements, llvm::LLVMContext &context) {
  auto bytecode = vertex_shader(elements.size());
  sm50_shader_t shader = nullptr;
  sm50_error_t error = nullptr;
  sm50_bitcode_t bitcode = nullptr;
  std::string library;
  if (!SM50Initialize(bytecode.data(), bytecode.size(), &shader, nullptr, &error)) {
    SM50_SHADER_IA_INPUT_LAYOUT_DATA layout{};
    layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
    layout.num_elements = elements.size();
    layout.elements = elements.data();
    for (auto &element : elements)
      layout.slot_mask |= 1u << element.slot;
    SM50_SHADER_COMMON_DATA common{};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = SM50_SHADER_METAL_320;
    common.next = &layout;
    if (!SM50Compile(shader, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&common, "main", &bitcode, &error)) {
      SM50_COMPILED_BITCODE compiled;
      SM50GetCompiledBitcode(bitcode, &compiled);
      library.assign((const char *)compiled.Data, compiled.Size);
      SM50DestroyBitcode(bitcode);
    }
    SM50Destroy(shader);
  }
  if (error) {
    char text[512] = "";
    SM50GetErrorMessage(error, text, sizeof(text));
    SM50FreeError(error);
    printf("wrong: the shader does not convert: %s\n", text);
    return nullptr;
  }
  auto wrapper = library.find("\xde\xc0\x17\x0b");
  uint32_t header[5];
  if (wrapper == std::string::npos || wrapper + sizeof(header) > library.size()) {
    printf("wrong: a library without a bitcode wrapper\n");
    return nullptr;
  }
  memcpy(header, library.data() + wrapper, sizeof(header));
  auto module = llvm::parseBitcodeFile(
      llvm::MemoryBufferRef(llvm::StringRef(library.data() + wrapper + header[2], header[3]), "shader"), context
  );
  if (!module) {
    printf("wrong: %s\n", llvm::toString(module.takeError()).c_str());
    return nullptr;
  }
  return std::move(*module);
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

struct Memory {
  std::map<uint64_t, std::vector<uint8_t>> ranges;

  const uint8_t *
  at(uint64_t address, uint64_t size) const {
    auto after = ranges.upper_bound(address);
    if (after == ranges.begin())
      return nullptr;
    auto &[start, bytes] = *std::prev(after);
    return address - start <= bytes.size() && size <= bytes.size() - (address - start) ? bytes.data() + (address - start)
                                                                                      : nullptr;
  }
};

static llvm::Constant *
constant(llvm::Type *type, const uint8_t *data, const llvm::DataLayout &layout) {
  using namespace llvm;
  if (auto structure = dyn_cast<StructType>(type)) {
    SmallVector<Constant *> fields;
    for (unsigned i = 0; i < structure->getNumElements(); i++)
      fields.push_back(
          constant(structure->getElementType(i), data + layout.getStructLayout(structure)->getElementOffset(i), layout)
      );
    return ConstantStruct::get(structure, fields);
  }
  if (auto vector = dyn_cast<FixedVectorType>(type)) {
    SmallVector<Constant *> elements;
    for (unsigned i = 0; i < vector->getNumElements(); i++)
      elements.push_back(constant(
          vector->getElementType(), data + i * layout.getTypeStoreSize(vector->getElementType()).getFixedSize(), layout
      ));
    return ConstantVector::get(elements);
  }
  uint64_t raw = 0;
  memcpy(&raw, data, layout.getTypeStoreSize(type));
  auto integer = ConstantInt::get(IntegerType::get(type->getContext(), layout.getTypeSizeInBits(type)), raw);
  return type->isPointerTy() ? ConstantExpr::getIntToPtr(integer, type) : ConstantExpr::getBitCast(integer, type);
}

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

struct Draw {
  uint32_t vertex = 0, base_vertex = 0, instance = 0, base_instance = 0; // the first and third with their base
};

// the outputs of the vertex function, or none after saying why
static std::vector<Value4>
evaluate(llvm::Module &module, const Memory &memory, uint64_t table, const Draw &draw, uint32_t outputs) {
  using namespace llvm;
  auto &layout = module.getDataLayout();
  auto node = module.getNamedMetadata("air.vertex")->getOperand(0);
  auto &function = *mdconst::extract<Function>(node->getOperand(0));
  std::map<const Value *, Constant *> values;
  for (auto &argument : cast<MDNode>(node->getOperand(2))->operands()) {
    auto fields = cast<MDNode>(argument);
    auto value = function.getArg(mdconst::extract<ConstantInt>(fields->getOperand(0))->getZExtValue());
    auto kind = cast<MDString>(fields->getOperand(1))->getString();
    auto number = [&](uint32_t n) { values[value] = ConstantInt::get(value->getType(), n); };
    if (kind == "air.vertex_id")
      number(draw.vertex);
    else if (kind == "air.base_vertex")
      number(draw.base_vertex);
    else if (kind == "air.instance_id")
      number(draw.instance);
    else if (kind == "air.base_instance")
      number(draw.base_instance);
    else if (kind == "air.buffer")
      values[value] = ConstantExpr::getIntToPtr(ConstantInt::get(Type::getInt64Ty(module.getContext()), table), value->getType());
  }
  auto fail = [](const char *what, const Instruction &instruction) {
    std::string text;
    raw_string_ostream(text) << instruction;
    printf("wrong: %s: %s\n", what, text.c_str());
    return std::vector<Value4>{};
  };
  for (auto &instruction : instructions(function)) {
    if (isa<ReturnInst>(instruction))
      break;
    SmallVector<Constant *> operands;
    for (auto &use : instruction.operands()) {
      auto operand = dyn_cast<Constant>(use.get());
      if (!operand)
        operand = values[use.get()];
      if (!operand)
        return fail("an operand has no value", instruction);
      operands.push_back(operand);
    }
    Constant *value = nullptr;
    if (auto load = dyn_cast<LoadInst>(&instruction)) {
      auto address = dyn_cast<ConstantInt>(ConstantFoldConstant(
          ConstantExpr::getPtrToInt(operands[0], Type::getInt64Ty(module.getContext())), layout
      ));
      if (!address)
        return fail("a load's address has no value", instruction);
      auto data = memory.at(address->getZExtValue(), layout.getTypeStoreSize(load->getType()));
      if (!data)
        return fail("reads outside what is bound", instruction);
      if (address->getZExtValue() % load->getAlign().value())
        return fail("reads at an address that is not aligned", instruction);
      value = constant(load->getType(), data, layout);
    } else if (auto call = dyn_cast<CallInst>(&instruction)) {
      if (call->getCalledFunction())
        value = decoded(call->getCalledFunction()->getName(), operands[0], call->getType(), layout);
    } else if (auto compare = dyn_cast<CmpInst>(&instruction)) {
      value = ConstantFoldCompareInstOperands(compare->getPredicate(), operands[0], operands[1], layout);
    } else {
      value = ConstantFoldInstOperands(&instruction, operands, layout);
    }
    if (!value)
      return fail("not evaluated", instruction);
    values[&instruction] = value;
  }
  // the varyings' components in order
  auto returned = cast<ReturnInst>(function.back().getTerminator())->getReturnValue();
  auto result = isa<Constant>(returned) ? cast<Constant>(returned) : values[returned];
  std::vector<Value4> out(outputs);
  for (uint32_t i = 0; i < outputs * 4; i++) {
    auto field = result->getAggregateElement(i);
    auto number = field ? dyn_cast_or_null<ConstantInt>(ConstantFoldConstant(
                              ConstantExpr::getBitCast(field, Type::getInt32Ty(module.getContext())), layout
                          ))
                        : nullptr;
    if (!number) {
      printf("wrong: output %u.%c has no value\n", i / 4, "xyzw"[i % 4]);
      return {};
    }
    out[i / 4][i % 4] = number->getZExtValue();
  }
  return out;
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

static unsigned
check(const std::string &what, const std::vector<Value4> &got, const std::vector<Value4> &want) {
  if (got.empty()) {
    printf("  in %s\n", what.c_str());
    return 1;
  }
  unsigned wrong = 0;
  for (size_t i = 0; i < want.size(); i++)
    if (got[i] != want[i]) {
      printf("wrong: %s: v%zu is %08x %08x %08x %08x, want %08x %08x %08x %08x\n", what.c_str(), i, got[i][0], got[i][1],
             got[i][2], got[i][3], want[i][0], want[i][1], want[i][2], want[i][3]);
      wrong++;
    }
  return wrong;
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
  context.setOpaquePointers(false);
  auto name = std::string(format.name) + " at " + std::to_string(offset);
  auto module = converted({{0, 0, offset, uint32_t(format.format), 0, 0}}, context);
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
    wrong += check(what, evaluate(*module, memory, kTable, {.vertex = vertex}, 1), {want});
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
  context.setOpaquePointers(false);
  const Format &format = *std::ranges::find(formats, MTLAttributeFormat::UShort2, &Format::format);
  constexpr uint32_t offsets[] = {4, 8, 0}, strides[] = {12, 16, 8}, elements = 6;
  auto id = uint32_t(format.format);
  auto module = converted({{0, 1, offsets[0], id, 0, 0}, {1, 3, offsets[1], id, 1, 2}, {2, 6, offsets[2], id, 1, 0}}, context);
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
        wrong += check(what, evaluate(*module, memory, kTable, {base + i, base, base + i, base}, 3), want);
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
