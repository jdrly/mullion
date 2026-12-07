// contract: SM50_SHADER_GS_PASS_THROUGH_DATA::DeadOutputs omits the named vertex-shader user varying output registers
// from the converted Metal vertex return struct and epilogue (letting LLVM DCE remove computations that feed only
// stripped outputs), while preserving system-value outputs, any register packed with a system value, and every output
// when DeadOutputs is 0 (D3D11.3 4.4, 15.4.1, 22.12).
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "airconv_public.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBuffer.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace microsoft;

using Tokens = std::initializer_list<long long>;

static void
append(std::vector<uint32_t> &program, Tokens tokens) {
  program.insert(program.end(), tokens.begin(), tokens.end());
}

static long long
operand(D3D10_SB_OPERAND_TYPE type, long long selection) {
  return ENCODE_D3D10_SB_OPERAND_TYPE(type) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) |
         ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | selection;
}

static long long
mask_of(long long components) {
  return ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) | components;
}

static const long long mask_all = mask_of(D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL);
static const long long mask_xyz =
    mask_of(D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Y | D3D10_SB_OPERAND_4_COMPONENT_MASK_Z);
static const long long mask_w = mask_of(D3D10_SB_OPERAND_4_COMPONENT_MASK_W);
static const long long no_swizzle =
    ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
    D3D10_SB_OPERAND_4_COMPONENT_NOSWIZZLE;

static long long
opcode(D3D10_SB_OPCODE_TYPE type, uint32_t length) {
  return ENCODE_D3D10_SB_OPCODE_TYPE(type) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(length);
}

struct SigSpec {
  const char *name;
  uint32_t index;
  uint32_t system_value;
  uint32_t reg;
  uint8_t mask;
};

static std::vector<uint8_t>
signature(const std::vector<SigSpec> &elements) {
  struct Element {
    uint32_t name, index, system_value, component_type, reg;
    uint8_t mask, used, pad[2];
  };
  uint32_t names = 8 + elements.size() * sizeof(Element);
  std::vector<uint8_t> out(names);
  uint32_t header[2] = {uint32_t(elements.size()), 8};
  memcpy(out.data(), header, sizeof(header));
  for (uint32_t i = 0; i < elements.size(); i++) {
    Element element{uint32_t(out.size()), elements[i].index, elements[i].system_value,
                    3 /* D3D_REGISTER_COMPONENT_FLOAT32 */, elements[i].reg, elements[i].mask, elements[i].mask, {}};
    memcpy(out.data() + 8 + i * sizeof(Element), &element, sizeof(element));
    out.insert(out.end(), elements[i].name, elements[i].name + strlen(elements[i].name) + 1);
  }
  while (out.size() % 4)
    out.push_back(0);
  return out;
}

static std::vector<uint8_t>
container(const std::vector<uint8_t> &input, const std::vector<uint8_t> &output, std::vector<uint32_t> program) {
  append(program, {opcode(D3D10_SB_OPCODE_RET, 1)});
  program[1] = ENCODE_D3D10_SB_TOKENIZED_PROGRAM_LENGTH(program.size());
  struct Blob {
    DXBCFourCC fourcc;
    const void *data;
    uint32_t size;
  } blobs[] = {
      {DXBC_InputSignature, input.data(), uint32_t(input.size())},
      {DXBC_OutputSignature, output.data(), uint32_t(output.size())},
      {DXBC_GenericShaderEx, program.data(), uint32_t(program.size() * sizeof(uint32_t))},
  };
  constexpr uint32_t count = sizeof(blobs) / sizeof(blobs[0]);
  std::vector<uint8_t> out(sizeof(DXBCHeader) + count * sizeof(uint32_t));
  std::vector<uint32_t> offsets;
  for (auto &blob : blobs) {
    offsets.push_back(out.size());
    DXBCBlobHeader header{blob.fourcc, blob.size};
    out.insert(out.end(), (const uint8_t *)&header, (const uint8_t *)&header + sizeof(header));
    out.insert(out.end(), (const uint8_t *)blob.data, (const uint8_t *)blob.data + blob.size);
  }
  DXBCHeader header{};
  header.DXBCHeaderFourCC = DXBC_FOURCC_NAME;
  header.Version = {DXBC_MAJOR_VERSION, DXBC_MINOR_VERSION};
  header.ContainerSizeInBytes = out.size();
  header.BlobCount = count;
  memcpy(out.data(), &header, sizeof(header));
  memcpy(out.data() + sizeof(header), offsets.data(), count * sizeof(uint32_t));
  return out;
}

// vs_5_0:
//   o0: SV_Position = v0
//   o1: TEXCOORD0 = v1 (live user varying)
//   o2: TEXCOORD1 = v2 / v1 (user varying with exclusive fdiv for DCE verification)
//   o3.xyz: TEXCOORD2, o3.w: SV_ClipDistance0 = v0 + v1 (packed user + system value)
//   o4: TEXCOORD3 in OSGN only (no dcl_output)
static std::vector<uint8_t>
vertex_shader() {
  std::vector<uint32_t> p{ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(D3D10_SB_VERTEX_SHADER, 5, 0), 0};
  auto input = operand(D3D10_SB_OPERAND_TYPE_INPUT, mask_all);
  auto output = operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask_all);
  auto src = operand(D3D10_SB_OPERAND_TYPE_INPUT, no_swizzle);
  append(p, {opcode(D3D10_SB_OPCODE_DCL_INPUT, 3), input, 0});
  append(p, {opcode(D3D10_SB_OPCODE_DCL_INPUT, 3), input, 1});
  append(p, {opcode(D3D10_SB_OPCODE_DCL_INPUT, 3), input, 2});
  append(p, {opcode(D3D10_SB_OPCODE_DCL_OUTPUT_SIV, 4), output, 0, ENCODE_D3D10_SB_NAME(D3D10_SB_NAME_POSITION)});
  append(p, {opcode(D3D10_SB_OPCODE_DCL_OUTPUT, 3), output, 1});
  append(p, {opcode(D3D10_SB_OPCODE_DCL_OUTPUT, 3), output, 2});
  append(p, {opcode(D3D10_SB_OPCODE_DCL_OUTPUT, 3), operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask_xyz), 3});
  append(p, {opcode(D3D10_SB_OPCODE_DCL_OUTPUT_SIV, 4), operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask_w), 3,
             ENCODE_D3D10_SB_NAME(D3D10_SB_NAME_CLIP_DISTANCE)});
  append(p, {opcode(D3D10_SB_OPCODE_MOV, 5), output, 0, src, 0});
  append(p, {opcode(D3D10_SB_OPCODE_MOV, 5), output, 1, src, 1});
  append(p, {opcode(D3D10_SB_OPCODE_DIV, 7), output, 2, src, 2, src, 1});
  append(p, {opcode(D3D10_SB_OPCODE_ADD, 7), output, 3, src, 0, src, 1});
  return container(
      signature({{"POSITION", 0, 0, 0, 0xf}, {"TEXCOORD", 0, 0, 1, 0xf}, {"TEXCOORD", 1, 0, 2, 0xf}}),
      signature({
          {"SV_Position", 0, D3D10_SB_NAME_POSITION, 0, 0xf},
          {"TEXCOORD", 0, 0, 1, 0xf},
          {"TEXCOORD", 1, 0, 2, 0xf},
          {"TEXCOORD", 2, 0, 3, 0x7},
          {"SV_ClipDistance", 0, D3D10_SB_NAME_CLIP_DISTANCE, 3, 0x8},
          {"TEXCOORD", 3, 0, 4, 0xf},
      }),
      p
  );
}

static std::unique_ptr<llvm::Module>
compile_module(sm50_shader_t shader, SM50_SHADER_COMPILATION_ARGUMENT_DATA *args, llvm::LLVMContext &context) {
  sm50_bitcode_t bitcode = nullptr;
  sm50_error_t error = nullptr;
  if (SM50Compile(shader, args, "main", &bitcode, &error)) {
    char text[512] = "";
    SM50GetErrorMessage(error, text, sizeof(text));
    SM50FreeError(error);
    printf("wrong: shader did not convert: %s\n", text);
    return nullptr;
  }
  SM50_COMPILED_BITCODE compiled;
  SM50GetCompiledBitcode(bitcode, &compiled);
  std::string library((const char *)compiled.Data, compiled.Size);
  SM50DestroyBitcode(bitcode);
  auto wrapper = library.find("\xde\xc0\x17\x0b");
  uint32_t header[5];
  if (wrapper == std::string::npos || wrapper + sizeof(header) > library.size()) {
    printf("wrong: library without a bitcode wrapper\n");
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

static std::set<std::string>
expected_outputs(std::initializer_list<uint32_t> regs) {
  std::set<std::string> out{"air.position", "air.clip_distance"};
  for (uint32_t reg : regs)
    for (uint32_t c = 0; c < 4; c++)
      out.insert("user(reg" + std::to_string(reg) + "_" + std::to_string(c) + ")");
  return out;
}

static unsigned
check_case(const char *label, llvm::Module &module, const std::set<std::string> &want, bool expect_fdiv) {
  auto functions = module.getNamedMetadata("air.vertex");
  auto node = functions && functions->getNumOperands() == 1 ? functions->getOperand(0) : nullptr;
  auto function = node ? llvm::mdconst::dyn_extract_or_null<llvm::Function>(node->getOperand(0)) : nullptr;
  if (!function) {
    printf("wrong: %s: no single vertex function\n", label);
    return 1;
  }
  auto outputs = llvm::dyn_cast_or_null<llvm::MDNode>(node->getOperand(1).get());
  auto ret_struct = llvm::dyn_cast<llvm::StructType>(function->getReturnType());
  if (!outputs || !ret_struct || ret_struct->getNumElements() != outputs->getNumOperands()) {
    printf("wrong: %s: return struct fields do not match air.vertex outputs\n", label);
    return 1;
  }
  unsigned wrong = 0;
  std::set<std::string> got;
  for (unsigned i = 0; i < outputs->getNumOperands(); i++) {
    auto entry = llvm::dyn_cast_or_null<llvm::MDNode>(outputs->getOperand(i).get());
    auto kind = entry && entry->getNumOperands() ? llvm::dyn_cast<llvm::MDString>(entry->getOperand(0).get()) : nullptr;
    if (!kind)
      continue;
    if (kind->getString() == "air.vertex_output" && entry->getNumOperands() > 1) {
      if (auto user = llvm::dyn_cast<llvm::MDString>(entry->getOperand(1).get()))
        got.insert(user->getString().str());
    } else {
      got.insert(kind->getString().str());
    }
  }
  if (got != want) {
    printf("wrong: %s: got %zu outputs, want %zu\n", label, got.size(), want.size());
    for (auto &s : want)
      if (!got.count(s))
        printf("  missing: %s\n", s.c_str());
    for (auto &s : got)
      if (!want.count(s))
        printf("  unexpected: %s\n", s.c_str());
    wrong++;
  }
  unsigned fdivs = 0;
  for (auto &inst : llvm::instructions(*function))
    if (inst.getOpcode() == llvm::Instruction::FDiv)
      fdivs++;
  if (bool(fdivs) != expect_fdiv) {
    printf("wrong: %s: got %u fdiv instructions, expected %s\n", label, fdivs, expect_fdiv ? "nonzero" : "0");
    wrong++;
  }
  return wrong;
}

int
main() {
  unsigned wrong = 0;
  auto bytecode = vertex_shader();
  sm50_shader_t vs = nullptr;
  sm50_error_t error = nullptr;
  MTL_SHADER_REFLECTION refl{};
  if (SM50Initialize(bytecode.data(), bytecode.size(), &vs, &refl, &error)) {
    char text[512] = "";
    SM50GetErrorMessage(error, text, sizeof(text));
    SM50FreeError(error);
    printf("wrong: shader does not parse: %s\n", text);
    return 1;
  }

  const uint32_t want_user_outputs = (1u << 1) | (1u << 2) | (1u << 4);
  if (refl.UserVaryingOutputs != want_user_outputs) {
    printf("wrong: UserVaryingOutputs = 0x%x, want 0x%x\n", refl.UserVaryingOutputs, want_user_outputs);
    wrong++;
  }

  llvm::LLVMContext context;
  context.setOpaquePointers(false);
  SM50_SHADER_COMMON_DATA common{};
  common.type = SM50_SHADER_COMMON;
  common.metal_version = SM50_SHADER_METAL_320;

  if (auto mod = compile_module(vs, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&common, context))
    wrong += check_case("default (no passthrough arg)", *mod, expected_outputs({1, 2, 3, 4}), true);
  else
    wrong++;

  SM50_SHADER_GS_PASS_THROUGH_DATA gs{};
  gs.type = SM50_SHADER_GS_PASS_THROUGH;
  gs.DataEncoded = ~0u;
  gs.next = &common;

  gs.DeadOutputs = 0;
  if (auto mod = compile_module(vs, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&gs, context))
    wrong += check_case("DeadOutputs=0", *mod, expected_outputs({1, 2, 3, 4}), true);
  else
    wrong++;

  // strip o2 (declared user) and o4 (signature-only user); bits for o0 (SV_Position), o3 (packed with SV_ClipDistance),
  // and stray bit 31 must be ignored
  gs.DeadOutputs = (1u << 0) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 31);
  if (auto mod = compile_module(vs, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&gs, context))
    wrong += check_case("strip o2,o4 and protect system values", *mod, expected_outputs({1, 3}), false);
  else
    wrong++;

  // strip all eligible user varyings (o1, o2, o4): position and packed clip register still survive
  gs.DeadOutputs = want_user_outputs;
  if (auto mod = compile_module(vs, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&gs, context))
    wrong += check_case("strip all user varyings", *mod, expected_outputs({3}), false);
  else
    wrong++;

  SM50Destroy(vs);
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
