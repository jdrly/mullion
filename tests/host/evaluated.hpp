// a vs_5_0 written from the tokenized program format, and what its converted function computes: the host tests' way to
// run a shader without a GPU. LLVM's constant folding evaluates the function over a memory that has only the bytes a
// test binds, and any other read is a failure, whatever becomes of its value
#pragma once
#include "DXBCParser/BlobContainer.h"
#include "converted.hpp"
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
#include <array>
#include <map>

using namespace microsoft;
using Value4 = std::array<uint32_t, 4>;
using Words = std::vector<uint32_t>;

// ---- the shader ----

// bit i of `components` is component i
inline uint32_t
mask(uint32_t components) {
  return ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
         components << D3D10_SB_OPERAND_4_COMPONENT_MASK_SHIFT;
}
inline uint32_t
swizzle(uint32_t x = 0, uint32_t y = 1, uint32_t z = 2, uint32_t w = 3) {
  return ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
         ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(x, y, z, w);
}

// four components of a register, by its one or two indices
inline Words
operand(D3D10_SB_OPERAND_TYPE type, uint32_t selection, const Words &index) {
  Words words{uint32_t(ENCODE_D3D10_SB_OPERAND_TYPE(type) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(index.size()) |
                       ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | selection)};
  words.insert(words.end(), index.begin(), index.end());
  return words;
}

inline void
instruction(Words &program, uint32_t opcode, const std::vector<Words> &operands) {
  const size_t at = program.size();
  program.push_back(opcode);
  for (auto &words : operands)
    program.insert(program.end(), words.begin(), words.end());
  program[at] |= ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(program.size() - at);
}

// a signature's part: `count` uint4 elements, <name>0 on, in registers 0 on
inline std::vector<uint8_t>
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

struct Part {
  DXBCFourCC fourcc;
  std::vector<uint8_t> bytes;
};

// the program gets its ret and its length here
inline std::vector<uint8_t>
container(Words program, std::vector<Part> parts) {
  instruction(program, D3D10_SB_OPCODE_RET, {});
  program[1] = ENCODE_D3D10_SB_TOKENIZED_PROGRAM_LENGTH(program.size());
  auto tokens = (const uint8_t *)program.data();
  parts.push_back({DXBC_GenericShaderEx, {tokens, tokens + program.size() * sizeof(uint32_t)}});
  std::vector<uint8_t> out(sizeof(DXBCHeader) + parts.size() * sizeof(uint32_t));
  for (size_t i = 0; i < parts.size(); i++) {
    uint32_t offset = out.size();
    memcpy(out.data() + sizeof(DXBCHeader) + i * sizeof(uint32_t), &offset, sizeof(offset));
    DXBCBlobHeader blob{parts[i].fourcc, uint32_t(parts[i].bytes.size())};
    out.insert(out.end(), (const uint8_t *)&blob, (const uint8_t *)(&blob + 1));
    out.insert(out.end(), parts[i].bytes.begin(), parts[i].bytes.end());
  }
  DXBCHeader header{};
  header.DXBCHeaderFourCC = DXBC_FOURCC_NAME;
  header.Version = {DXBC_MAJOR_VERSION, DXBC_MINOR_VERSION};
  header.ContainerSizeInBytes = out.size();
  header.BlobCount = parts.size();
  memcpy(out.data(), &header, sizeof(header));
  return out;
}

// a vs_5_0 whose v<i> is ATTRIBUTE<i> and whose o<i> is TEXCOORD<i>, which `body` writes
inline std::vector<uint8_t>
vertex_shader(uint32_t inputs, uint32_t outputs, const Words &body) {
  Words program{uint32_t(ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(D3D10_SB_VERTEX_SHADER, 5, 0)), 0};
  for (uint32_t i = 0; i < inputs; i++)
    instruction(program, D3D10_SB_OPCODE_DCL_INPUT, {operand(D3D10_SB_OPERAND_TYPE_INPUT, mask(0xf), {i})});
  for (uint32_t i = 0; i < outputs; i++)
    instruction(program, D3D10_SB_OPCODE_DCL_OUTPUT, {operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask(0xf), {i})});
  program.insert(program.end(), body.begin(), body.end());
  return container(program, {{DXBC_InputSignature, signature("ATTRIBUTE", inputs)},
                             {DXBC_OutputSignature, signature("TEXCOORD", outputs)}});
}

inline std::unique_ptr<llvm::Module>
parsed(const std::string &bitcode, llvm::LLVMContext &context) {
  context.setOpaquePointers(false);
  auto module = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bitcode, "shader"), context);
  if (module)
    return std::move(*module);
  printf("wrong: %s\n", llvm::toString(module.takeError()).c_str());
  return nullptr;
}

// the shader's module, or none after saying why
inline std::unique_ptr<llvm::Module>
converted(const std::vector<uint8_t> &bytecode, void *arguments, llvm::LLVMContext &context) {
  std::string message, bitcode = convert(bytecode, SM50_SHADER_METAL_320, message, arguments);
  if (!bitcode.empty())
    return parsed(bitcode, context);
  printf("wrong: the shader %s\n", message.c_str());
  return nullptr;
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
    const uint64_t offset = address - start;
    return offset <= bytes.size() && size <= bytes.size() - offset ? bytes.data() + offset : nullptr;
  }
};

inline llvm::Constant *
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

// floating point arithmetic takes and gives a denormal as a zero of its sign (D3D11.3 3.1.3.2)
inline llvm::Constant *
flushed(llvm::Constant *value) {
  using namespace llvm;
  if (auto vector = dyn_cast<FixedVectorType>(value->getType())) {
    SmallVector<Constant *> elements;
    for (unsigned i = 0; i < vector->getNumElements(); i++)
      elements.push_back(flushed(value->getAggregateElement(i)));
    return ConstantVector::get(elements);
  }
  if (auto number = dyn_cast<ConstantFP>(value); number && number->getValueAPF().isDenormal())
    return ConstantFP::getZero(value->getType(), number->isNegative());
  return value;
}

// what an AIR function of this name gives for its first operand, or null
using Called =
    llvm::Constant *(llvm::StringRef name, llvm::Constant *operand, llvm::Type *type, const llvm::DataLayout &layout);

// the outputs of the vertex function, or none after saying why. `arguments` are by the kinds their metadata names, and
// `own_loads` counts the loads that read the shader's own constants
inline std::vector<Value4>
evaluate(
    llvm::Module &module, const Memory &memory, const std::map<std::string, uint64_t> &arguments, uint32_t outputs,
    Called *called = nullptr, unsigned *own_loads = nullptr
) {
  using namespace llvm;
  auto &layout = module.getDataLayout();
  auto i64 = Type::getInt64Ty(module.getContext());
  auto node = module.getNamedMetadata("air.vertex")->getOperand(0);
  auto &function = *mdconst::extract<Function>(node->getOperand(0));
  std::map<const Value *, Constant *> values;
  for (auto &argument : cast<MDNode>(node->getOperand(2))->operands()) {
    auto fields = cast<MDNode>(argument);
    auto value = function.getArg(mdconst::extract<ConstantInt>(fields->getOperand(0))->getZExtValue());
    auto given = arguments.find(cast<MDString>(fields->getOperand(1))->getString().str());
    if (given != arguments.end())
      values[value] = value->getType()->isPointerTy()
                          ? ConstantExpr::getIntToPtr(ConstantInt::get(i64, given->second), value->getType())
                          : ConstantInt::get(value->getType(), given->second);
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
      auto address = dyn_cast<ConstantInt>(ConstantFoldConstant(ConstantExpr::getPtrToInt(operands[0], i64), layout));
      if (address) {
        auto data = memory.at(address->getZExtValue(), layout.getTypeStoreSize(load->getType()));
        if (!data)
          return fail("reads outside what is bound", instruction);
        if (address->getZExtValue() % load->getAlign().value())
          return fail("reads at an address that is not aligned", instruction);
        value = constant(load->getType(), data, layout);
      } else if ((value = ConstantFoldLoadFromConstPtr(operands[0], load->getType(), layout)) && own_loads)
        ++*own_loads;
    } else if (auto call = dyn_cast<CallInst>(&instruction)) {
      if (call->getCalledFunction() && called)
        value = called(call->getCalledFunction()->getName(), operands[0], call->getType(), layout);
    } else if (auto compare = dyn_cast<CmpInst>(&instruction)) {
      auto predicate = compare->getPredicate();
      value = ConstantFoldCompareInstOperands(predicate, flushed(operands[0]), flushed(operands[1]), layout);
    } else if (isa<BinaryOperator>(instruction)) {
      value = ConstantFoldBinaryOpOperands(instruction.getOpcode(), flushed(operands[0]), flushed(operands[1]), layout);
      value = value ? flushed(value) : nullptr;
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

inline unsigned
check(const std::string &what, const std::vector<Value4> &got, const std::vector<Value4> &want) {
  if (got.empty()) {
    printf("  in %s\n", what.c_str());
    return 1;
  }
  unsigned wrong = 0;
  for (size_t i = 0; i < want.size(); i++)
    if (got[i] != want[i]) {
      printf("wrong: %s: o%zu is %08x %08x %08x %08x, want %08x %08x %08x %08x\n", what.c_str(), i, got[i][0],
             got[i][1], got[i][2], got[i][3], want[i][0], want[i][1], want[i][2], want[i][3]);
      wrong++;
    }
  return wrong;
}
