// contract: a pixel shader's reflection names the samplers whose samples of 2D textures take their LOD from their
// quad's derivatives, which alone filter anisotropically (D3D11.3 7.18.11): ImplicitSamplers those of sample and
// sample_c, which add only the sampler's bias, and BiasedSamplers those of sample_b, which adds one of its own.
// SM50_SHADER_FLAG_NO_ANISO_BIAS then leaves out the emulation, and without it the shader keeps it. the shader is
// written here from the tokenized program format
#include "DXBCParser/BlobContainer.h"
#include "airconv_public.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace microsoft;

using Words = std::vector<uint32_t>;

static Words
operand(D3D10_SB_OPERAND_TYPE type, uint32_t index, uint32_t components) {
  return {
      uint32_t(
          ENCODE_D3D10_SB_OPERAND_TYPE(type) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) |
          components
      ),
      index
  };
}
static const uint32_t mask_all =
    ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
    ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
    D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL;
static const uint32_t no_swizzle =
    ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
    ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
    D3D10_SB_OPERAND_4_COMPONENT_NOSWIZZLE;
// 0.5 in one component or four
static Words
half(unsigned components) {
  Words words{uint32_t(
      ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32) |
      ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(
          components == 1 ? D3D10_SB_OPERAND_1_COMPONENT : D3D10_SB_OPERAND_4_COMPONENT
      )
  )};
  words.insert(words.end(), components, 0x3f000000);
  return words;
}

static void
instruction(Words &program, uint32_t opcode, const std::vector<Words> &operands) {
  const size_t at = program.size();
  program.push_back(opcode);
  for (auto &words : operands)
    program.insert(program.end(), words.begin(), words.end());
  program[at] |= ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(program.size() - at);
}

enum { t_2d, t_array, t_cube, t_3d, t_depth };
struct Sample {
  D3D10_SB_OPCODE_TYPE opcode;
  uint32_t texture, sampler;
};

static Words
pixel_shader(const std::vector<Sample> &samples) {
  Words program{uint32_t(ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(D3D10_SB_PIXEL_SHADER, 5, 0)), 0};
  for (uint32_t slot = 0; slot < 16; slot++) {
    auto mode = D3D10_SB_SAMPLER_MODE_DEFAULT;
    for (auto &sample : samples)
      if (sample.sampler == slot && sample.texture == t_depth)
        mode = D3D10_SB_SAMPLER_MODE_COMPARISON;
    instruction(
        program, D3D10_SB_OPCODE_DCL_SAMPLER | ENCODE_D3D10_SB_SAMPLER_MODE(mode),
        {operand(D3D10_SB_OPERAND_TYPE_SAMPLER, slot, 0)}
    );
  }
  const D3D10_SB_RESOURCE_DIMENSION dimensions[] = {
      D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D, D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DARRAY,
      D3D10_SB_RESOURCE_DIMENSION_TEXTURECUBE, D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D,
      D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D
  };
  for (uint32_t slot = 0; slot < std::size(dimensions); slot++)
    instruction(
        program, D3D10_SB_OPCODE_DCL_RESOURCE | ENCODE_D3D10_SB_RESOURCE_DIMENSION(dimensions[slot]),
        {operand(D3D10_SB_OPERAND_TYPE_RESOURCE, slot, 0), {0x5555 /* D3D10_SB_RETURN_TYPE_FLOAT, four times */}}
    );
  auto output = operand(D3D10_SB_OPERAND_TYPE_OUTPUT, 0, mask_all);
  instruction(program, D3D10_SB_OPCODE_DCL_OUTPUT, {output});
  for (auto &sample : samples) {
    std::vector<Words> operands{
        output, half(4), operand(D3D10_SB_OPERAND_TYPE_RESOURCE, sample.texture, no_swizzle),
        operand(D3D10_SB_OPERAND_TYPE_SAMPLER, sample.sampler, 0)
    };
    if (sample.opcode == D3D10_SB_OPCODE_SAMPLE_D)
      operands.insert(operands.end(), 2, half(4));
    else if (sample.opcode != D3D10_SB_OPCODE_SAMPLE && sample.opcode != D3D10_1_SB_OPCODE_GATHER4)
      operands.push_back(half(1));
    instruction(program, sample.opcode, operands);
  }
  instruction(program, D3D10_SB_OPCODE_RET, {});
  program[1] = program.size();
  return program;
}

static std::string
container(const Words &program) {
  // no inputs; SV_Target in o0: name, index, system value, component type (float32), register, mask
  Words input{0, 8}, output{1, 8, 32, 0, 0, 3, 0, 0xf, 0, 0, 0};
  memcpy(&output[8], "SV_Target", 10);
  struct Blob {
    DXBCFourCC fourcc;
    const Words &words;
  } blobs[] = {{DXBC_InputSignature, input}, {DXBC_OutputSignature, output}, {DXBC_GenericShaderEx, program}};
  std::string parts;
  Words offsets;
  for (auto &blob : blobs) {
    offsets.push_back(sizeof(DXBCHeader) + std::size(blobs) * sizeof(uint32_t) + parts.size());
    DXBCBlobHeader header{blob.fourcc, uint32_t(blob.words.size() * sizeof(uint32_t))};
    parts.append((const char *)&header, sizeof(header)).append((const char *)blob.words.data(), header.BlobSize);
  }
  DXBCHeader header{};
  header.DXBCHeaderFourCC = DXBC_FOURCC_NAME;
  header.Version = {DXBC_MAJOR_VERSION, DXBC_MINOR_VERSION};
  header.ContainerSizeInBytes = offsets[0] + parts.size();
  header.BlobCount = std::size(blobs);
  return std::string((const char *)&header, sizeof(header))
      .append((const char *)offsets.data(), offsets.size() * sizeof(uint32_t))
      .append(parts);
}

static unsigned wrong = 0;

static std::string
message(sm50_error_t error) {
  char text[512] = "";
  SM50GetErrorMessage(error, text, sizeof(text));
  SM50FreeError(error);
  return text;
}

static void
check(const char *name, const std::vector<Sample> &samples, uint32_t implicit, uint32_t biased) {
  auto bytecode = container(pixel_shader(samples));
  sm50_shader_t shader = nullptr;
  sm50_error_t error = nullptr;
  MTL_SHADER_REFLECTION reflection{};
  if (SM50Initialize(bytecode.data(), bytecode.size(), &shader, &reflection, &error)) {
    printf("wrong: %s does not parse: %s\n", name, message(error).c_str());
    wrong++;
    return;
  }
  auto &ps = reflection.PixelShader;
  if (ps.ImplicitSamplers != implicit || ps.BiasedSamplers != biased) {
    printf(
        "wrong: %s: implicit %#x and biased %#x, not %#x and %#x\n", name, ps.ImplicitSamplers, ps.BiasedSamplers,
        implicit, biased
    );
    wrong++;
  }
  // the emulation asks its whole quad, by a call the library's symbol names tell
  for (bool leaves_out : {false, true}) {
    SM50_SHADER_COMMON_DATA data{};
    data.type = SM50_SHADER_COMMON;
    data.metal_version = SM50_SHADER_METAL_320;
    if (leaves_out)
      data.flags = SM50_SHADER_FLAG_NO_ANISO_BIAS;
    sm50_bitcode_t bitcode = nullptr;
    if (SM50Compile(shader, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data, "main", &bitcode, &error)) {
      printf("wrong: %s does not convert: %s\n", name, message(error).c_str());
      wrong++;
      continue;
    }
    SM50_COMPILED_BITCODE compiled;
    SM50GetCompiledBitcode(bitcode, &compiled);
    bool emulated = std::string((const char *)compiled.Data, compiled.Size).find("air.quad_all") != std::string::npos;
    SM50DestroyBitcode(bitcode);
    if (emulated != (!leaves_out && (implicit | biased))) {
      printf("wrong: %s is %semulated with%s the flag\n", name, emulated ? "" : "not ", leaves_out ? "" : "out");
      wrong++;
    }
  }
  SM50Destroy(shader);
}

int
main() {
  constexpr auto sample = D3D10_SB_OPCODE_SAMPLE, sample_b = D3D10_SB_OPCODE_SAMPLE_B,
                 sample_c = D3D10_SB_OPCODE_SAMPLE_C, sample_c_lz = D3D10_SB_OPCODE_SAMPLE_C_LZ,
                 sample_l = D3D10_SB_OPCODE_SAMPLE_L, sample_d = D3D10_SB_OPCODE_SAMPLE_D,
                 gather4 = D3D10_1_SB_OPCODE_GATHER4;
  check("sample", {{sample, t_2d, 0}}, 1, 0);
  check("sample of an array", {{sample, t_array, 15}}, 1 << 15, 0);
  check("sample_c", {{sample_c, t_depth, 4}}, 1 << 4, 0);
  check("sample_b", {{sample_b, t_2d, 1}}, 0, 1 << 1);
  check("sample_b of an array", {{sample_b, t_array, 2}}, 0, 1 << 2);
  check("sample_c_lz", {{sample_c_lz, t_depth, 5}}, 0, 0);
  check("sample_l", {{sample_l, t_2d, 6}}, 0, 0);
  check("sample_d", {{sample_d, t_2d, 6}}, 0, 0);
  check("gather4", {{gather4, t_2d, 6}}, 0, 0);
  for (auto opcode : {sample, sample_b})
    for (uint32_t texture : {t_cube, t_3d})
      check("a texture that is not 2D", {{opcode, texture, 3}}, 0, 0);
  // one sampler of several samples, in either order, and samplers side by side. the last writes the output
  check("sample then sample_b", {{sample, t_2d, 7}, {sample_b, t_2d, 7}}, 1 << 7, 1 << 7);
  check("sample_b then sample", {{sample_b, t_2d, 7}, {sample, t_2d, 7}}, 1 << 7, 1 << 7);
  check(
      "a cube's sample_b beside a sample", {{sample_b, t_cube, 8}, {sample, t_2d, 8}, {sample, t_2d, 9}},
      1 << 8 | 1 << 9, 0
  );
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
