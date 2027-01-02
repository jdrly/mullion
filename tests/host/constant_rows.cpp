// contract: what a shader reads of a constant buffer slot (D3D11.3 7.5), by a row it names or one it computes.
// - "Out of bounds access to ConstantBuffers returns 0 in all components. Out of bounds behavior is always with respect
//   to the size of the buffer bound at that slot", and "fetching from a ConstantBuffer slot with no Buffer present
//   always returns 0". https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
// - of a range of constants (*SetConstantBuffers1), what "falls off the underlying resource" is out of bounds. one that
//   starts there has the size 0 and an address that isn't the buffer's
// so no row may read memory that isn't bound, whatever becomes of the value (evaluated.hpp).
// and no more than 60 rows become uniforms (docs/gw2/adr/0003). Apple's compiler makes none of a row whose address may
// be in the shader's own constants, where the other rows read their zeros: with nothing bound, the loads from there
// count the other rows
#include "evaluated.hpp"
#include <algorithm>

constexpr uint64_t kTable = 0x7000000;
constexpr uint32_t kAllocated = 160, kMostUniform = 60;

// one component of a row of cb<buffer>: named, or computed as the named one and a number the shader reads (cb2[0].x)
struct Read {
  uint32_t buffer, row, component = 0;
  bool computed = false;
};

// what a slot of the table has: `bytes` from row `first` of an allocation of kAllocated rows, or nothing
struct Slot {
  uint64_t first = 0;
  uint32_t bytes = 0;
  bool bound = true;
};

// component `i` of an allocation counted from its start, never 0
static uint32_t
word(uint32_t buffer, uint64_t i) {
  return (buffer + 1) << 24 | uint32_t(i + 1);
}

static Words
constants(uint32_t selection, const Words &index) {
  return operand(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER, selection, index);
}

// o<i / 4>.<i % 4> is read `i`, or with `whole` o<i> is its row
static std::vector<uint8_t>
reading(const std::vector<Read> &reads, bool whole) {
  Words body;
  for (uint32_t buffer = 0; buffer < 3; buffer++)
    instruction(
        body, D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER | ENCODE_D3D10_SB_D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN(buffer < 2),
        {constants(swizzle(), {buffer, buffer < 2 ? kAllocated : 1})}
    );
  instruction(body, D3D10_SB_OPCODE_DCL_TEMPS, {{1}});
  const Words index = operand(D3D10_SB_OPERAND_TYPE_TEMP, mask(1), {0});
  if (std::ranges::any_of(reads, &Read::computed))
    instruction(body, D3D10_SB_OPCODE_MOV, {index, constants(swizzle(), {2, 0})});
  for (uint32_t i = 0; i < reads.size(); i++) {
    auto &[buffer, row, c, computed] = reads[i];
    auto source = constants(whole ? swizzle() : swizzle(c, c, c, c), {buffer, row});
    if (computed) {
      source[0] |= ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE);
      auto added = operand(
          D3D10_SB_OPERAND_TYPE_TEMP,
          ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE), {0}
      );
      source.insert(source.end(), added.begin(), added.end());
    }
    auto target = whole ? operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask(0xf), {i})
                        : operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask(1 << i % 4), {i / 4});
    instruction(body, D3D10_SB_OPCODE_MOV, {target, source});
  }
  return vertex_shader(0, whole ? reads.size() : (reads.size() + 3) / 4, body);
}

// evaluates the shader of `reads` with these slots, where computed rows add `added`. returns what is wrong of its
// values, and of how many of its loads read the shader's own constants
static unsigned
check_reads(
    const std::string &what, llvm::Module &module, const std::vector<Read> &reads, bool whole, const Slot (&slots)[2],
    unsigned own, uint32_t added = 0
) {
  Memory memory;
  auto &table = memory.ranges[kTable];
  auto entry = [&](uint64_t address, uint64_t bytes) {
    for (uint64_t field : {address, bytes})
      table.insert(table.end(), (const uint8_t *)&field, (const uint8_t *)(&field + 1));
  };
  for (uint32_t buffer = 0; buffer < 2; buffer++) {
    const uint64_t address = uint64_t(buffer + 1) << 32;
    auto &allocation = memory.ranges[address];
    for (uint32_t i = 0; slots[buffer].bound && i < kAllocated * 4; i++) {
      uint32_t value = word(buffer, i);
      allocation.insert(allocation.end(), (const uint8_t *)&value, (const uint8_t *)(&value + 1));
    }
    entry(slots[buffer].bound ? address + slots[buffer].first * 16 : 0, slots[buffer].bytes);
  }
  const uint64_t address = 3ull << 32;
  auto &index = memory.ranges[address];
  index.resize(16);
  memcpy(index.data(), &added, sizeof(added));
  entry(address, index.size());

  std::vector<Value4> want(whole ? reads.size() : (reads.size() + 3) / 4);
  for (uint32_t i = 0; i < reads.size(); i++) {
    auto &read = reads[i];
    auto &slot = slots[read.buffer];
    uint64_t row = uint64_t(read.row) + (read.computed ? added : 0);
    for (uint32_t c = 0; c < (whole ? 4 : 1); c++)
      (whole ? want[i][c] : want[i / 4][i % 4]) =
          row < slot.bytes / 16 ? word(read.buffer, (slot.first + row) * 4 + (whole ? c : read.component)) : 0;
  }
  unsigned loads = 0;
  auto got = evaluate(module, memory, {{"air.indirect_buffer", kTable}}, want.size(), nullptr, &loads);
  // a component that no read writes
  for (uint32_t i = reads.size(); !whole && !got.empty() && i % 4; i++)
    got[i / 4][i % 4] = 0;
  unsigned wrong = check(what, got, want);
  if (!wrong && loads != own) {
    printf("wrong: %s: %u loads read the shader's own constants, want %u\n", what.c_str(), loads, own);
    wrong++;
  }
  return wrong;
}

static std::vector<Read>
rows(uint32_t count, uint32_t buffer = 0, uint32_t component = 0) {
  std::vector<Read> reads;
  for (uint32_t row = 0; row < count; row++)
    reads.push_back({buffer, row, component});
  return reads;
}

// every size up to past the rows, and ranges of the allocation: in it, off its end, and starting at and past that
static unsigned
check_sizes() {
  constexpr uint32_t count = 6;
  const Slot slots[] = {{.bound = false}, {16, count / 2 * 16}, {kAllocated - 2, 32},
                        {kAllocated, 0},  {kAllocated + 16, 0}, {0x0fffffff, 0}};
  unsigned wrong = 0;
  for (bool whole : {false, true}) {
    llvm::LLVMContext context;
    auto reads = rows(count, 0, 2);
    auto module = converted(reading(reads, whole), nullptr, context);
    if (!module)
      return wrong + 1;
    auto in = [&](const Slot &slot) {
      char what[96];
      snprintf(what, sizeof(what), "%s of a slot with %u bytes from row %llu%s", whole ? "rows" : "components",
               slot.bytes, (unsigned long long)slot.first, slot.bound ? "" : ", not bound");
      wrong += check_reads(what, *module, reads, whole, {slot, {}}, 0);
    };
    for (uint32_t bytes = 0; bytes <= (count + 1) * 16; bytes++)
      in({0, bytes});
    for (auto &slot : slots)
      in(slot);
  }
  return wrong;
}

// rows that the shader computes, beside one it names
static unsigned
check_computed() {
  llvm::LLVMContext context;
  const std::vector<Read> reads{{0, 3, 1, true}, {0, 3, 1}, {1, 0, 3, true}};
  auto module = converted(reading(reads, false), nullptr, context);
  if (!module)
    return 1;
  unsigned wrong = 0;
  for (uint32_t added : {0u, 1u, 4u, 5u, 8u, 9u, 200u, 0x0fffffffu, 0x10000000u, 0x7fffffffu, 0xfffffff0u}) {
    auto what = "rows computed with " + std::to_string(added);
    const Slot few{2, 8 * 16}, none{.bound = false}, past{kAllocated + 16, 0};
    unsigned outside = (added + 3 >= 8) + (added >= 8);
    wrong += check_reads(what, *module, reads, false, {few, few}, outside, added);
    wrong += check_reads(what + ", not bound", *module, reads, false, {none, none}, 2, added);
    wrong += check_reads(what + ", past the end", *module, reads, false, {past, past}, 2, added);
  }
  return wrong;
}

// how many rows become uniforms, and that each reads its value on either side of that
static unsigned
check_most() {
  auto both = rows(40), twice = rows(kMostUniform), second = rows(40, 1), again = rows(kMostUniform + 1, 0, 1);
  both.insert(both.end(), second.begin(), second.end());
  twice.insert(twice.end(), again.begin(), again.end());
  const struct {
    const char *what;
    std::vector<Read> reads;
    unsigned others;
  } cases[] = {{"fewer rows than become uniforms", rows(kMostUniform - 1), 0},
               {"as many rows as become uniforms", rows(kMostUniform), 0},
               {"one row more", rows(kMostUniform + 1), 1},
               {"128 rows", rows(128), 128 - kMostUniform},
               {"rows of two buffers", both, 80 - kMostUniform},
               {"rows read twice, and one more", twice, 1}};
  unsigned wrong = 0;
  for (auto &[what, reads, others] : cases) {
    llvm::LLVMContext context;
    auto module = converted(reading(reads, false), nullptr, context);
    if (!module)
      return wrong + 1;
    const Slot none{.bound = false}, past{kAllocated, 0}, whole{0, kAllocated * 16}, some{8, 30 * 16};
    wrong += check_reads(std::string(what) + ", not bound", *module, reads, false, {none, none}, others);
    wrong += check_reads(std::string(what) + ", past the end", *module, reads, false, {past, past}, others);
    wrong += check_reads(what, *module, reads, false, {whole, whole}, 0);
    unsigned outside = 0, seen = 0;
    for (auto &read : reads)
      outside += seen++ >= reads.size() - others && read.row >= 30;
    wrong += check_reads(std::string(what) + ", 30 bound", *module, reads, false, {some, some}, outside);
  }
  return wrong;
}

// hs_5_0 of a line, whose factors are row 0 and 1 of cb0
static std::vector<uint8_t>
hull_shader() {
  Words program{uint32_t(ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(D3D11_SB_HULL_SHADER, 5, 0)), 0};
  for (int opcode : {D3D11_SB_OPCODE_HS_DECLS | 0,
                     D3D11_SB_OPCODE_DCL_INPUT_CONTROL_POINT_COUNT | ENCODE_D3D11_SB_INPUT_CONTROL_POINT_COUNT(1),
                     D3D11_SB_OPCODE_DCL_OUTPUT_CONTROL_POINT_COUNT | ENCODE_D3D11_SB_OUTPUT_CONTROL_POINT_COUNT(1),
                     D3D11_SB_OPCODE_DCL_TESS_DOMAIN | ENCODE_D3D11_SB_TESS_DOMAIN(D3D11_SB_TESSELLATOR_DOMAIN_ISOLINE),
                     D3D11_SB_OPCODE_DCL_TESS_PARTITIONING |
                         ENCODE_D3D11_SB_TESS_PARTITIONING(D3D11_SB_TESSELLATOR_PARTITIONING_INTEGER),
                     D3D11_SB_OPCODE_DCL_TESS_OUTPUT_PRIMITIVE |
                         ENCODE_D3D11_SB_TESS_OUTPUT_PRIMITIVE(D3D11_SB_TESSELLATOR_OUTPUT_LINE)})
    instruction(program, opcode, {});
  instruction(program, D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER, {constants(swizzle(), {0, 2})});
  instruction(program, D3D11_SB_OPCODE_HS_FORK_PHASE, {});
  const Words factors[] = {operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask(1), {0}),
                           operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask(1), {1})};
  instruction(program, D3D10_SB_OPCODE_DCL_OUTPUT_SIV, {factors[0], {D3D11_SB_NAME_FINAL_LINE_DETAIL_TESSFACTOR}});
  instruction(program, D3D10_SB_OPCODE_DCL_OUTPUT_SIV, {factors[1], {D3D11_SB_NAME_FINAL_LINE_DENSITY_TESSFACTOR}});
  for (uint32_t i = 0; i < 2; i++)
    instruction(program, D3D10_SB_OPCODE_MOV, {factors[i], constants(swizzle(), {0, i})});
  return container(
      program, {{DXBC_InputSignature, signature("TEXCOORD", 1)}, {DXBC_OutputSignature, signature("TEXCOORD", 1)}}
  );
}

// a hull shader and its vertex shader become one function, whose uniform registers both share: the vertex shader's rows
// don't become uniforms, and the only addresses that may be in the function's own constants are theirs
static unsigned
check_merged() {
  constexpr uint32_t count = 3;
  const std::vector<uint8_t> bytecode[] = {reading(rows(count), false), hull_shader()};
  sm50_shader_t shaders[2] = {};
  sm50_bitcode_t bitcode = nullptr;
  sm50_error_t error = nullptr;
  SM50_SHADER_COMMON_DATA data{};
  data.type = SM50_SHADER_COMMON;
  data.metal_version = SM50_SHADER_METAL_320;
  for (uint32_t i = 0; i < 2 && !error; i++)
    SM50Initialize(bytecode[i].data(), bytecode[i].size(), &shaders[i], nullptr, &error);
  if (!error)
    SM50CompileTessellationPipelineHull(
        shaders[0], shaders[1], (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data, "object", &bitcode, &error
    );
  if (error) {
    char text[512] = "";
    SM50GetErrorMessage(error, text, sizeof(text));
    SM50FreeError(error);
    printf("wrong: a vertex and a hull shader do not convert: %s\n", text);
    return 1;
  }
  SM50_COMPILED_BITCODE compiled;
  SM50GetCompiledBitcode(bitcode, &compiled);
  llvm::LLVMContext context;
  auto module = parsed(unwrapped({(const char *)compiled.Data, compiled.Size}), context);
  SM50DestroyBitcode(bitcode);
  for (auto shader : shaders)
    SM50Destroy(shader);
  if (!module)
    return 1;
  unsigned own = 0;
  for (auto &function : *module)
    for (auto &instruction : llvm::instructions(function))
      if (auto select = llvm::dyn_cast<llvm::SelectInst>(&instruction))
        own += llvm::isa<llvm::GlobalVariable>(select->getTrueValue()->stripInBoundsOffsets()) ||
               llvm::isa<llvm::GlobalVariable>(select->getFalseValue()->stripInBoundsOffsets());
  if (own == count)
    return 0;
  printf("wrong: a vertex and a hull shader: %u addresses may be in their own constants, want %u\n", own, count);
  return 1;
}

int
main() {
  unsigned wrong = check_sizes() + check_computed() + check_most() + check_merged();
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
