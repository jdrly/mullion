// contract: a draw or dispatch reads the constant buffers, shader resources and samplers that are bound when it is
// called, with the contents that the calls before it gave them, whatever those calls are, whatever follows, and however
// late the GPU gets to it. the rules are the D3D11.3 functional spec's: 5.3.4.3.2 for ranges of constant buffers,
// 5.3.9.4 for what is bound as an input and an output, 6.3 for command lists and 20.2 for predicates. a shader has each
// emulation that a sampler bound to it needs, and none that no sampler does (d3d11_sampler_emulation.hpp).
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
// the device is the real one on a software Metal (software_metal/), whose GPU reads argument tables and the memory
// behind them as converted shaders do. what it has to read comes from a model, which runs the same calls on plain
// copies of the buffers
#include "software_metal/device.hpp"
#include "DXBCParser/BlobContainer.h"
#include "d3d11_subsample.hpp"
#include <array>
#include <deque>
#include <optional>
#include <random>
#include <thread>

using namespace mullion;
using namespace microsoft;

using Bytes = std::vector<std::byte>;

static Adapter adapter;
static Com<ID3D11Device1> device;

static Bytes
Pattern(uint32_t size, uint32_t seed) {
  Bytes bytes(size);
  for (uint32_t i = 0; i < size; i += 4) {
    uint32_t word = seed * 0x01000193 + i;
    std::memcpy(&bytes[i], &word, 4);
  }
  return bytes;
}

// a buffer, and what the model has in it. one without bytes is none
struct TestBuffer {
  Com<ID3D11Buffer> real;
  Com<ID3D11ShaderResourceView> view;
  Com<ID3D11RenderTargetView> target;
  Com<ID3D11UnorderedAccessView> unordered;
  std::shared_ptr<Bytes> bytes;
  uint32_t size = 0;
};

static constexpr UINT kConstants = D3D11_BIND_CONSTANT_BUFFER, kIn = D3D11_BIND_SHADER_RESOURCE,
                      kInOut = kIn | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
static TestBuffer
MakeBuffer(uint32_t size, UINT bind = kConstants, D3D11_USAGE usage = D3D11_USAGE_DEFAULT) {
  static uint32_t seed = 1000;
  TestBuffer buffer{.bytes = std::make_shared<Bytes>(Pattern(size, ++seed)), .size = size};
  D3D11_BUFFER_DESC desc{size, usage, bind};
  desc.CPUAccessFlags = usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
  desc.MiscFlags = bind & D3D11_BIND_SHADER_RESOURCE ? D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS : 0;
  D3D11_SUBRESOURCE_DATA data{buffer.bytes->data()};
  EXPECT(SUCCEEDED(device->CreateBuffer(&desc, &data, &buffer.real)));
  if (bind & D3D11_BIND_SHADER_RESOURCE) {
    D3D11_SHADER_RESOURCE_VIEW_DESC view{DXGI_FORMAT_R32_TYPELESS, D3D11_SRV_DIMENSION_BUFFEREX};
    view.BufferEx = {0, size / 4, D3D11_BUFFEREX_SRV_FLAG_RAW};
    EXPECT(SUCCEEDED(device->CreateShaderResourceView(buffer.real.ptr(), &view, &buffer.view)));
  }
  if (bind & D3D11_BIND_RENDER_TARGET) {
    D3D11_RENDER_TARGET_VIEW_DESC output{DXGI_FORMAT_R32_UINT, D3D11_RTV_DIMENSION_BUFFER};
    output.Buffer.NumElements = size / 4;
    EXPECT(SUCCEEDED(device->CreateRenderTargetView(buffer.real.ptr(), &output, &buffer.target)));
  }
  if (bind & D3D11_BIND_UNORDERED_ACCESS) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC output{DXGI_FORMAT_R32_TYPELESS, D3D11_UAV_DIMENSION_BUFFER};
    output.Buffer = {0, size / 4, D3D11_BUFFER_UAV_FLAG_RAW};
    EXPECT(SUCCEEDED(device->CreateUnorderedAccessView(buffer.real.ptr(), &output, &buffer.unordered)));
  }
  return buffer;
}

// a texture, whose width is all that tells it from others. the model has it as a buffer of that
static TestBuffer
MakeTexture(UINT bind = kInOut, uint32_t size = 0) {
  static uint32_t last = 0;
  uint32_t width = size ? size : ++last;
  TestBuffer texture{.bytes = std::make_shared<Bytes>(4), .size = 4};
  std::memcpy(texture.bytes->data(), &width, 4);
  D3D11_TEXTURE2D_DESC desc{width, size ? size : 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}};
  desc.BindFlags = bind;
  Com<ID3D11Texture2D> real;
  EXPECT(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &real)));
  EXPECT(SUCCEEDED(device->CreateShaderResourceView(real.ptr(), nullptr, &texture.view)));
  if (bind & D3D11_BIND_RENDER_TARGET)
    EXPECT(SUCCEEDED(device->CreateRenderTargetView(real.ptr(), nullptr, &texture.target)));
  if (bind & D3D11_BIND_UNORDERED_ACCESS)
    EXPECT(SUCCEEDED(device->CreateUnorderedAccessView(real.ptr(), nullptr, &texture.unordered)));
  return texture;
}

static constexpr uint32_t kMinMax = SM50_SHADER_FLAG_NO_MINMAX_FILTER,
                          kPointZero = SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO,
                          kAnisoBias = SM50_SHADER_FLAG_NO_ANISO_BIAS;
static constexpr float kLevels = 64; // a test's samplers clamp to fewer levels, and one that has no clamp to more

// a sampler, which its largest level identifies, and the emulations of what Metal's own doesn't do for it. one of level
// 0 is none
struct TestSampler {
  Com<ID3D11SamplerState> real;
  float level = 0;
  uint32_t needs = 0;
};

static TestSampler
MakeSampler(
    uint32_t needs, D3D11_FILTER filter, D3D11_COMPARISON_FUNC compare = D3D11_COMPARISON_NEVER, float bias = 0
) {
  static float level = 1;
  EXPECT((level += 1.0f / 16) < kLevels);
  TestSampler sampler{{}, level, needs};
  auto wrap = D3D11_TEXTURE_ADDRESS_WRAP;
  D3D11_SAMPLER_DESC desc{filter, wrap, wrap, wrap, bias, 16, compare, {}, 0, level};
  EXPECT(SUCCEEDED(device->CreateSamplerState(&desc, &sampler.real)));
  return sampler;
}

// what the model has bound
struct Range {
  std::shared_ptr<Bytes> bytes;
  uint64_t first = 0, count = 4096; // constants
};
struct StageState {
  std::optional<uint32_t> shader; // in `shaders`
  std::map<uint32_t, Range> constants;
  std::map<uint32_t, std::shared_ptr<Bytes>> resources;
  std::map<uint32_t, TestSampler> samplers;
};
struct State {
  std::map<uint32_t, StageState> stages;
  std::shared_ptr<Bytes> target, unordered; // the graphics stages' output, and the compute stage's
  bool skips = false; // what a predicate can

  const std::shared_ptr<Bytes> &
  Output(uint32_t stage) const {
    return stage == D3D11_SB_COMPUTE_SHADER ? unordered : target;
  }
  // an input that becomes an output is unbound (5.3.9.4)
  void
  TakeInputs(const std::shared_ptr<Bytes> &output, bool compute) {
    for (auto &[stage, bound] : stages)
      for (auto &[_, resource] : bound.resources)
        if (resource == output && compute == (stage == D3D11_SB_COMPUTE_SHADER))
          resource = nullptr;
  }
};
using Calls = std::vector<std::function<void(State &)>>;

// what each draw or dispatch has to read, by its number: a command list's as often as it is executed
struct Reads {
  struct Stage {
    std::map<uint32_t, Bytes> constants;
    std::map<uint32_t, uint32_t> resources;
    std::map<uint32_t, TestSampler> samplers;
  };
  std::map<uint32_t, Stage> stages;
};
static std::map<uint32_t, std::deque<Reads>> expected;

static void
Expect(State &state, uint32_t draw, bool dispatch) {
  // a draw without a target shows nothing, and isn't run
  if (state.skips || (dispatch ? !state.stages[D3D11_SB_COMPUTE_SHADER].shader : !state.target))
    return;
  Reads reads;
  for (auto &[stage, bound] : state.stages) {
    if (!bound.shader || (stage == D3D11_SB_COMPUTE_SHADER) != dispatch)
      continue;
    auto &shader = shaders[*bound.shader];
    auto &read = reads.stages[stage];
    for (auto [slot, rows] : shader.rows) {
      auto &bytes = read.constants[slot];
      bytes.resize(rows * 16);
      if (auto &[buffer, first, count] = bound.constants[slot]; buffer)
        for (uint64_t row = 0; row < std::min<uint64_t>(rows, count) && (first + row + 1) * 16 <= buffer->size(); row++)
          std::memcpy(&bytes[row * 16], &(*buffer)[(first + row) * 16], 16);
    }
    for (auto slots : {&shader.buffers, &shader.textures})
      for (auto slot : *slots) {
        read.resources[slot] = ~0u;
        if (auto &bytes = bound.resources[slot])
          std::memcpy(&read.resources[slot], bytes->data(), 4);
      }
    for (auto slot : shader.samplers)
      read.samplers[slot] = bound.samplers[slot];
  }
  expected[draw].push_back(std::move(reads));
}

static constexpr uint32_t kVertex = D3D10_SB_VERTEX_SHADER, kHull = D3D11_SB_HULL_SHADER,
                          kDomain = D3D11_SB_DOMAIN_SHADER, kGeometry = D3D10_SB_GEOMETRY_SHADER,
                          kPixel = D3D10_SB_PIXEL_SHADER, kCompute = D3D11_SB_COMPUTE_SHADER;
static constexpr uint32_t kAllStages[] = {kVertex, kHull, kDomain, kGeometry, kPixel, kCompute};
static const char *
Name(uint32_t stage) {
  static const std::map<uint32_t, const char *> names{{kVertex, "vertex"}, {kHull, "hull"},
                                                      {kDomain, "domain"}, {kGeometry, "geometry"},
                                                      {kPixel, "pixel"},   {kCompute, "compute"}};
  return names.at(stage);
}
// the emulations that a stage's shader can need: only a pixel shader has implicit LODs, which the last is for
static uint32_t
Emulations(uint32_t stage) {
  return kMinMax | kPointZero | (stage == kPixel ? kAnisoBias : 0);
}

// of each stage, shaders that read different slots
struct Program {
  uint32_t index;
  Com<IUnknown> shader;
};
enum { kSmall, kOther, kLarge, kNothing, kStretch, kPrograms };
static std::map<uint32_t, std::array<Program, kPrograms>> programs;

static Program
MakeProgram(const ShaderCode &code) {
  uint32_t index = shaders.size();
  shaders.push_back(code);
  // a container of one blob: the shader's version and length, and the index, which the software converter reads
  uint32_t container[] = {DXBC_FOURCC_NAME, 0,  0,  0, 0, DXBC_MAJOR_VERSION, 56, 1, 36, DXBC_GenericShaderEx, 12,
                          code.stage << 16 | 0x50, 3, index};
  static_assert(sizeof(container) == 56);
  auto hash = md5::hashDxbcBinary(container, sizeof(container));
  std::memcpy(container + 1, hash.data.data(), DXBC_HASH_SIZE);
  auto make = [&]<typename T>(HRESULT (ID3D11Device::*create)(const void *, SIZE_T, ID3D11ClassLinkage *, T **)) {
    Com<T> shader;
    EXPECT(SUCCEEDED((device.ptr()->*create)(container, sizeof(container), nullptr, &shader)));
    return Program{index, shader.ptr()};
  };
  switch (code.stage) {
  case kVertex: return make(&ID3D11Device::CreateVertexShader);
  case kHull: return make(&ID3D11Device::CreateHullShader);
  case kDomain: return make(&ID3D11Device::CreateDomainShader);
  case kGeometry: return make(&ID3D11Device::CreateGeometryShader);
  case kPixel: return make(&ID3D11Device::CreatePixelShader);
  default: return make(&ID3D11Device::CreateComputeShader);
  }
}

// a command list, and its calls for the model
struct List {
  Com<ID3D11CommandList> real;
  Calls calls;
};

// a context, each call of which the model gets too: the immediate context's at once, a deferred one's when its command
// list is executed
struct Context {
  Com<ID3D11DeviceContext1> real;
  State state; // the immediate context's
  std::optional<Calls> recorded; // a deferred context's

  Context() = default;
  static Context
  Deferred() {
    Context context;
    EXPECT(SUCCEEDED(device->CreateDeferredContext1(0, &context.real)));
    context.recorded.emplace();
    return context;
  }
  void
  Model(Calls::value_type &&call) {
    if (recorded)
      recorded->push_back(std::move(call));
    else
      call(state);
  }

#define OF_STAGE(call, ...)                                                                                            \
  switch (stage) {                                                                                                     \
  case kVertex: real->VS##call(__VA_ARGS__); break;                                                                    \
  case kHull: real->HS##call(__VA_ARGS__); break;                                                                      \
  case kDomain: real->DS##call(__VA_ARGS__); break;                                                                    \
  case kGeometry: real->GS##call(__VA_ARGS__); break;                                                                  \
  case kPixel: real->PS##call(__VA_ARGS__); break;                                                                     \
  default: real->CS##call(__VA_ARGS__); break;                                                                         \
  }

  void
  Shader(uint32_t stage, std::optional<int> program) {
    auto shader = program ? programs.at(stage)[*program].shader.ptr() : nullptr;
    switch (stage) {
    case kVertex: real->VSSetShader(static_cast<ID3D11VertexShader *>(shader), nullptr, 0); break;
    case kHull: real->HSSetShader(static_cast<ID3D11HullShader *>(shader), nullptr, 0); break;
    case kDomain: real->DSSetShader(static_cast<ID3D11DomainShader *>(shader), nullptr, 0); break;
    case kGeometry: real->GSSetShader(static_cast<ID3D11GeometryShader *>(shader), nullptr, 0); break;
    case kPixel: real->PSSetShader(static_cast<ID3D11PixelShader *>(shader), nullptr, 0); break;
    default: real->CSSetShader(static_cast<ID3D11ComputeShader *>(shader), nullptr, 0); break;
    }
    Model([=](State &state) {
      state.stages[stage].shader = program ? std::optional(programs.at(stage)[*program].index) : std::nullopt;
    });
  }
  void
  Constants(uint32_t stage, uint32_t slot, const TestBuffer &buffer) {
    OF_STAGE(SetConstantBuffers, slot, 1, &buffer.real);
    Model([=, bytes = buffer.bytes](State &state) { state.stages[stage].constants[slot] = {bytes}; });
  }
  void
  Constants(uint32_t stage, uint32_t slot, const TestBuffer &buffer, UINT first, UINT count) {
    OF_STAGE(SetConstantBuffers1, slot, 1, &buffer.real, &first, &count);
    Model([=, bytes = buffer.bytes](State &state) { state.stages[stage].constants[slot] = {bytes, first, count}; });
  }
  void
  Resource(uint32_t stage, uint32_t slot, const TestBuffer &buffer) {
    OF_STAGE(SetShaderResources, slot, 1, &buffer.view);
    Model([=, bytes = buffer.bytes](State &state) {
      state.stages[stage].resources[slot] = bytes == state.Output(stage) ? nullptr : bytes;
    });
  }
  void
  Sampler(uint32_t stage, uint32_t slot, const TestSampler &sampler) {
    OF_STAGE(SetSamplers, slot, 1, &sampler.real);
    Model([=](State &state) { state.stages[stage].samplers[slot] = sampler; });
  }
  // (no test has an output of the graphics stages as the compute stage's input or the other way round, which the spec
  // doesn't say the effect of)
  void
  Target(const TestBuffer &buffer) {
    real->OMSetRenderTargets(1, &buffer.target, nullptr);
    Model([bytes = buffer.bytes](State &state) {
      state.target = bytes;
      state.TakeInputs(bytes, false);
    });
  }
  void
  Unordered(const TestBuffer &buffer) {
    real->CSSetUnorderedAccessViews(0, 1, &buffer.unordered, nullptr);
    Model([bytes = buffer.bytes](State &state) {
      state.unordered = bytes;
      state.TakeInputs(bytes, true);
    });
  }
  // all that a draw and a dispatch need to run, with the stages in front of the rasterizer that are wanted
  void
  Pipeline(const TestBuffer &target, int program = kSmall, bool geometry = false, bool tessellation = false) {
    D3D11_VIEWPORT viewport{0, 0, 16, 16, 0, 1};
    real->RSSetViewports(1, &viewport);
    real->IASetPrimitiveTopology(
        tessellation ? D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST
    );
    Target(target);
    for (auto stage : kAllStages) {
      bool left_out = stage == kGeometry ? !geometry : (stage == kHull || stage == kDomain) && !tessellation;
      Shader(stage, left_out ? std::nullopt : std::optional(program));
    }
  }

  void
  Update(const TestBuffer &buffer, const Bytes &data, UINT flags = 0) {
    EXPECT(data.size() == buffer.size);
    real->UpdateSubresource1(buffer.real.ptr(), 0, nullptr, data.data(), 0, 0, flags);
    Model([=, bytes = buffer.bytes](State &state) {
      if (!state.skips)
        *bytes = data;
    });
  }
  void
  Update(const TestBuffer &buffer, uint32_t offset, const Bytes &data, UINT flags = 0) {
    D3D11_BOX box{offset, 0, 0, uint32_t(offset + data.size()), 1, 1};
    real->UpdateSubresource1(buffer.real.ptr(), 0, &box, data.data(), 0, 0, flags);
    // a partial update of constants without a flag is dropped (5.3.4.3.1)
    Model([=, bytes = buffer.bytes](State &state) {
      if (!state.skips && (flags || data.size() == bytes->size()))
        std::copy(data.begin(), data.end(), bytes->begin() + offset);
    });
  }
  void
  Copy(const TestBuffer &to, const TestBuffer &from) {
    real->CopyResource(to.real.ptr(), from.real.ptr());
    Model([to = to.bytes, from = from.bytes](State &state) {
      if (!state.skips)
        *to = *from;
    });
  }
  void
  Copy(const TestBuffer &to, uint32_t offset, const TestBuffer &from, uint32_t begin, uint32_t end) {
    D3D11_BOX box{begin, 0, 0, end, 1, 1};
    real->CopySubresourceRegion(to.real.ptr(), 0, offset, 0, 0, from.real.ptr(), 0, &box);
    Model([=, to = to.bytes, from = from.bytes](State &state) {
      if (!state.skips)
        std::copy(from->begin() + begin, from->begin() + end, to->begin() + offset);
    });
  }
  // the count that `counted` has in its counter, which is 0
  void
  Count(const TestBuffer &to, uint32_t offset, ID3D11UnorderedAccessView *counted) {
    real->CopyStructureCount(to.real.ptr(), offset, counted);
    Model([=, to = to.bytes](State &state) {
      if (!state.skips)
        std::fill_n(to->begin() + offset, 4, std::byte(0));
    });
  }
  void
  Map(const TestBuffer &buffer, D3D11_MAP map, uint32_t offset, const Bytes &data) {
    D3D11_MAPPED_SUBRESOURCE mapped;
    EXPECT(SUCCEEDED(real->Map(buffer.real.ptr(), 0, map, 0, &mapped)));
    std::memcpy(static_cast<std::byte *>(mapped.pData) + offset, data.data(), data.size());
    real->Unmap(buffer.real.ptr(), 0);
    Model([=, bytes = buffer.bytes](State &) { std::copy(data.begin(), data.end(), bytes->begin() + offset); });
  }

  static uint32_t
  Number() {
    static std::atomic<uint32_t> last = 0;
    return ++last;
  }
  void
  Draw(UINT vertices = 3) {
    auto draw = Number();
    real->Draw(vertices, draw);
    Model([=](State &state) { Expect(state, draw, false); });
  }
  void
  Dispatch() {
    auto dispatch = Number();
    real->Dispatch(dispatch, 1, 1);
    Model([=](State &state) { Expect(state, dispatch, true); });
  }

  // `predicate` was FALSE when it was last asked, which skips what is called under the value FALSE
  void
  Predicate(ID3D11Predicate *predicate, BOOL value) {
    real->SetPredication(predicate, value);
    Model([skips = predicate && !value](State &state) { state.skips = skips; });
  }
  void
  Clear() {
    real->ClearState();
    Model([](State &state) { state = {}; });
  }

  List
  Finish() {
    List list;
    EXPECT(SUCCEEDED(real->FinishCommandList(false, &list.real)));
    list.calls = std::exchange(*recorded, {});
    return list;
  }
  void
  Execute(const List &list, bool restore) {
    real->ExecuteCommandList(list.real.ptr(), restore);
    Model([=, calls = list.calls](State &state) {
      State own;
      for (auto &call : calls)
        call(own);
      if (!restore)
        state = {};
    });
  }
};
static Context immediate;
static TestBuffer target;

static Context &
Begin(int program = kSmall) {
  immediate.Clear();
  immediate.Pipeline(target, program);
  return immediate;
}

// waits until the GPU has run everything
static void
Finish() {
  GPU::Hold(Held::Nothing);
  Com<ID3D11Query> done;
  D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT};
  EXPECT(SUCCEEDED(device->CreateQuery(&desc, &done)));
  immediate.real->End(done.ptr());
  while (immediate.real->GetData(done.ptr(), nullptr, 0, 0) != S_OK)
    std::this_thread::yield();
}

// the first read of the GPU that isn't the model's
static std::string
Difference() {
  for (auto &run : GPU::runs) {
    auto &left = expected[run.id];
    auto draw = str::format("draw ", run.id);
    if (left.empty())
      return draw + " ran once more than it should";
    auto reads = std::move(left.front());
    left.pop_front();
    for (auto &[stage, want] : reads.stages) {
      auto &got = run.stages[stage];
      for (auto &[slot, bytes] : want.constants) {
        auto &read = got.constants[slot];
        EXPECT(read.size() == bytes.size());
        if (auto at = std::mismatch(bytes.begin(), bytes.end(), read.begin()).first - bytes.begin(); at < read.size())
          return str::format(
              draw, " reads ", int(read[at]), " at byte ", at, " of ", Name(stage), " constant buffer ", slot, ", not ",
              int(bytes[at])
          );
      }
      for (auto &[slot, value] : want.resources)
        if (got.resources[slot] != value)
          return str::format(
              draw, " reads ", got.resources[slot], " of ", Name(stage), " shader resource ", slot, ", not ", value
          );
      for (auto &[slot, sampler] : want.samplers) {
        auto level = got.samplers[slot]->lod_max_clamp;
        if (sampler.level ? level != sampler.level : level > 1 && level < kLevels)
          return str::format(
              draw, " has sampler ", level, " at ", Name(stage), " slot ", slot, ", not ", sampler.level
          );
        if (got.flags & sampler.needs & Emulations(stage))
          return str::format(
              draw, "'s ", Name(stage), " shader leaves out emulations ", got.flags, ", and sampler ", slot, " needs ",
              sampler.needs
          );
      }
    }
  }
  for (auto &[draw, left] : expected)
    if (!left.empty())
      return str::format("draw ", draw, " didn't run");
  return {};
}

static bool passed = true;
static void
Compare(const std::string &test, std::string difference = {}) {
  Finish();
  std::lock_guard lock(GPU::mutex);
  auto draws = GPU::runs.size();
  if (difference.empty())
    difference = Difference();
  if (difference.empty())
    std::printf("ok %s (%zu draws)\n", test.c_str(), draws);
  else
    std::printf("FAILED %s: %s\n", test.c_str(), difference.c_str());
  passed &= difference.empty();
  GPU::runs.clear();
  expected.clear();
}

// contents from every call that gives them, between draws that have to see them
static void
Updates() {
  auto &c = Begin(kLarge);
  Com<ID3D11Buffer> structures;
  D3D11_BUFFER_DESC desc{256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                         D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16};
  EXPECT(SUCCEEDED(device->CreateBuffer(&desc, nullptr, &structures)));
  Com<ID3D11UnorderedAccessView> counted;
  D3D11_UNORDERED_ACCESS_VIEW_DESC view{DXGI_FORMAT_UNKNOWN, D3D11_UAV_DIMENSION_BUFFER};
  view.Buffer = {0, 16, D3D11_BUFFER_UAV_FLAG_COUNTER};
  EXPECT(SUCCEEDED(device->CreateUnorderedAccessView(structures.ptr(), &view, &counted)));
  for (uint32_t size : {16, 48, 256, 1008, 1024, 1040, 4080, 4096, 4112, 65520, 65536, 65552}) {
    auto buffer = MakeBuffer(size), other = MakeBuffer(size);
    auto dynamic = MakeBuffer(size, kConstants, D3D11_USAGE_DYNAMIC);
    auto one = Pattern(size, 1), two = Pattern(size, 2), last = one;
    last[size - 1] ^= std::byte(1);
    c.Constants(kVertex, 3, buffer);
    c.Constants(kPixel, 3, buffer);
    c.Draw();
    for (auto &data : {one, one, two, one, last, last}) {
      c.Update(buffer, data);
      c.Draw();
    }
    // the same contents again are news once something else was written
    c.Copy(buffer, other);
    c.Draw();
    c.Update(buffer, last);
    c.Draw();
    c.Copy(buffer, 0, other, size - 16, size);
    c.Draw();
    c.Update(buffer, last);
    c.Draw();
    c.Update(buffer, size - 16, Pattern(16, 3));
    c.Draw();
    c.Update(buffer, last);
    c.Draw();
    c.Count(buffer, size - 4, counted.ptr());
    c.Draw();
    c.Update(buffer, last);
    c.Draw();
    c.real->Flush();
    c.Update(buffer, last);
    c.Draw();
    // a copy reads the newest contents too, and keeps them
    c.Update(buffer, two, D3D11_COPY_DISCARD);
    c.Copy(other, buffer);
    c.Update(buffer, one);
    c.Constants(kPixel, 3, other);
    c.Draw();
    c.Constants(kPixel, 3, dynamic);
    c.Update(dynamic, one);
    c.Draw();
    c.Map(dynamic, D3D11_MAP_WRITE_DISCARD, 0, two);
    c.Draw();
    c.Update(dynamic, one);
    c.Draw();
  }
  Compare("updates");
}

// buffers that are filled whole, then a range after the other, one by maps and one by updates
static void
Maps() {
  auto &c = Begin();
  auto dynamic = MakeBuffer(65536, kConstants, D3D11_USAGE_DYNAMIC), buffer = MakeBuffer(65536);
  for (uint32_t round = 0; round < 3; round++) {
    if (round == 1)
      c.Update(dynamic, Pattern(65536, round));
    else
      c.Map(dynamic, D3D11_MAP_WRITE_DISCARD, 0, Pattern(65536, round));
    c.Update(buffer, Pattern(65536, round));
    for (uint32_t i = 0; i < 64; i++) {
      c.Map(dynamic, D3D11_MAP_WRITE_NO_OVERWRITE, i * 1024, Pattern(1024, 100 + i));
      c.Update(buffer, i * 1024, Pattern(1024, 200 + i), i || !round ? D3D11_COPY_NO_OVERWRITE : D3D11_COPY_DISCARD);
      c.Constants(kVertex, 3, dynamic, i * 64, 64);
      c.Constants(kPixel, 3, buffer, i * 64, 64);
      c.Draw();
      if (i == 40)
        c.real->Flush();
    }
    c.Copy(round & 1 ? buffer : dynamic, round & 1 ? dynamic : buffer);
    c.Draw();
  }
  Compare("maps");
}

// ranges, some of which begin or end past the buffer, by every way to a stage's table
static void
Ranges() {
  auto &c = Begin();
  auto buffer = MakeBuffer(4096); // 256 constants
  auto nothing = Context::Deferred().Finish();
  static constexpr struct {
    UINT first, count;
  } ranges[] = {{0, 16},          {16, 16},          {240, 32},          {256, 16},         {0x0ffffff0, 4096},
                {0x10000000, 16}, {0x10000010, 256}, {0x20000000, 4096}, {0x80000000, 0x100}, {0xfffffff0, 32}};
  for (auto [first, count] : ranges)
    for (bool tessellation : {false, true}) {
      c.Pipeline(target, kSmall, true, tessellation);
      for (bool bound : {false, true})
        for (auto stage : kAllStages) {
          // a new buffer, then another range of one that is there
          c.Constants(stage, 0, {});
          if (bound)
            c.Constants(stage, 0, buffer);
          c.Constants(stage, 0, buffer, first, count);
          c.Draw();
          c.Dispatch();
        }
      // bound once more by the context itself
      c.Execute(nothing, true);
      c.Draw();
      c.Dispatch();
    }
  Compare("ranges");
}

// command lists that read, update, copy and map what the immediate context does too, each run several times
static void
Lists() {
  auto &c = Begin();
  auto context = Context::Deferred();
  for (uint32_t size : {256, 1024, 8192}) {
    auto buffer = MakeBuffer(size), other = MakeBuffer(size);
    auto dynamic = MakeBuffer(size, kConstants, D3D11_USAGE_DYNAMIC);
    c.Update(buffer, Pattern(size, 7));
    context.Pipeline(target, kLarge);
    context.Constants(kVertex, 3, buffer);
    context.Draw(); // what the buffer has when the list runs
    c.Update(buffer, Pattern(size, 8));
    context.Copy(other, buffer);
    context.Constants(kPixel, 3, other);
    context.Draw();
    context.Update(buffer, Pattern(size, 9));
    context.Draw();
    context.Update(buffer, Pattern(size, 9));
    context.Update(buffer, 16, Pattern(32, 10));
    context.Draw();
    context.Map(dynamic, D3D11_MAP_WRITE_DISCARD, 0, Pattern(size, 11));
    context.Constants(kPixel, 3, dynamic);
    context.Draw();
    context.Map(dynamic, D3D11_MAP_WRITE_DISCARD, 0, Pattern(size, 12));
    context.Draw();
    auto list = context.Finish();
    for (int i = 0; i < 4; i++) {
      c.Pipeline(target, kLarge);
      c.Constants(kVertex, 3, buffer);
      c.Constants(kPixel, 3, dynamic);
      // the list's own updates come between two of the same contents
      c.Update(buffer, Pattern(size, 13 + i / 2));
      c.Draw();
      c.Execute(list, i % 2);
      c.Draw();
      c.Update(buffer, Pattern(size, 13 + i / 2));
      c.Draw();
      if (i == 2)
        c.real->Flush();
    }
    // a list within another one
    context.Update(buffer, Pattern(size, 15));
    context.Execute(list, false);
    context.Pipeline(target, kLarge);
    context.Constants(kVertex, 3, buffer);
    context.Draw();
    auto outer = context.Finish();
    c.Execute(outer, true);
    c.Draw();
    c.Execute(outer, false);
  }
  Compare("lists");
}

// resources that nothing holds any more but what reads them: a stage, a list, a chunk and the GPU
static void
Releases() {
  auto &c = Begin();
  auto context = Context::Deferred();
  for (auto held : {Held::GPU, Held::Encoding}) {
    std::vector<List> lists;
    GPU::Hold(held);
    // for one chunk, and for three
    auto bind = [](Context &context, uint32_t stage, uint32_t constants, uint32_t buffer, uint32_t texture) {
      context.Constants(stage, constants, MakeBuffer(256));
      context.Resource(stage, buffer, MakeBuffer(16, kInOut));
      context.Resource(stage, texture, MakeTexture());
    };
    for (uint32_t i = 0; i < 40; i++) {
      if (i % 24 == 0)
        bind(c, kVertex, 0, 1, 3);
      bind(c, kVertex, 3, 2, 4);
      c.Draw();
      uint32_t size = i % 2 ? 1024 : 4096;
      auto buffer = MakeBuffer(size);
      c.Constants(kPixel, 3, buffer);
      c.Update(buffer, Pattern(size, i));
      c.Draw();
      context.Pipeline(target);
      context.Constants(kVertex, 3, buffer);
      bind(context, kPixel, 0, 2, 4);
      context.Draw();
      lists.push_back(context.Finish());
      c.Update(buffer, Pattern(size, 100 + i));
      buffer = {};
      c.Draw();
      if (i % 8 == 7)
        c.real->Flush();
    }
    c.Clear();
    for (auto &list : lists) {
      c.Execute(list, true);
      list = {};
    }
    c.Pipeline(target);
    c.Draw();
    Finish();
  }
  // a buffer that nothing has bound goes with the next flush, and lets go of its private data
  auto references = [] { return target.real->AddRef(), target.real->Release(); };
  c.Clear();
  auto before = references();
  auto buffer = MakeBuffer(256);
  static constexpr GUID kData{1, 2, 3, {}};
  EXPECT(SUCCEEDED(buffer.real->SetPrivateDataInterface(kData, target.real.ptr())));
  c.Update(buffer, Pattern(256, 1));
  buffer = {};
  c.real->Flush();
  Compare("releases", references() == before ? "" : "a released buffer stays after a flush");
}

// an occlusion query is read while the threads that write it may still do so, which isn't what this test is about
extern "C" const char *
__tsan_default_suppressions() {
  return "race:VisibilityResultQuery::getValue";
}

// what a predicate skips isn't written, and comes no less when it is called again without one
static void
Predicates() {
  auto &c = Begin();
  auto context = Context::Deferred();
  Com<ID3D11Predicate> predicate; // that no draw passes, since none is called in it
  D3D11_QUERY_DESC desc{D3D11_QUERY_OCCLUSION_PREDICATE};
  EXPECT(SUCCEEDED(device->CreatePredicate(&desc, &predicate)));
  c.real->Begin(predicate.ptr());
  c.real->End(predicate.ptr());
  auto buffer = MakeBuffer(256), other = MakeBuffer(256);
  for (auto context : {&c, &context}) {
    context->Pipeline(target);
    context->Constants(kVertex, 3, buffer);
    context->Update(buffer, Pattern(256, 1));
    context->Draw();
    for (BOOL value : {false, true}) {
      context->Predicate(predicate.ptr(), value);
      // (a command list's predicate doesn't leave out an update of the whole)
      if (context == &c)
        context->Update(buffer, Pattern(256, 2));
      context->Draw();
      context->Copy(other, buffer);
      context->Predicate(nullptr, false);
      context->Draw();
      context->Update(buffer, Pattern(256, 2));
      context->Draw();
      context->Predicate(predicate.ptr(), value);
      context->Copy(buffer, other);
      context->Update(buffer, 16, Pattern(16, 3));
      context->Predicate(nullptr, false);
      context->Update(buffer, Pattern(256, 2));
      context->Draw();
    }
  }
  auto list = context.Finish();
  c.Execute(list, true);
  c.Draw();
  Compare("predicates");
}

// more contents than any one allocation holds, while the GPU reads none of them, and no memory kept for them after
static void
Floods() {
  auto &c = Begin();
  auto buffer = MakeBuffer(65536);
  c.Constants(kVertex, 3, buffer);
  GPU::Hold(Held::GPU);
  for (uint32_t i = 0; i < 2200; i++) { // 138 MB
    c.Update(buffer, Pattern(65536, i));
    if (i % 2)
      c.Draw();
  }
  c.real->Flush();
  c.Draw();
  Finish();
  int64_t flooded = ::Buffer::live;
  for (uint32_t i = 0; i < 24; i++) {
    c.Update(buffer, Pattern(65536, i));
    c.Draw();
    c.real->Flush();
  }
  Finish();
  int64_t freed = flooded - ::Buffer::live;
  Compare("floods", freed < 64 << 20 ? str::format(freed >> 20, " MB of ", flooded >> 20, " freed") : std::string());
}

// contents that stay while more than a chunk's memory goes by around them, and keep little of it from use again
static void
Stays() {
  auto &c = Begin();
  auto passing = MakeBuffer(65536);
  std::vector<TestBuffer> staying;
  int64_t before = ::Buffer::live;
  for (uint32_t frame = 0; frame < 40; frame++) {
    c.Update(staying.emplace_back(MakeBuffer(1024)), Pattern(1024, frame));
    c.Constants(kVertex, 3, passing);
    for (uint32_t i = 0; i < 80; i++) { // 5 MB
      c.Update(passing, Pattern(65536, i));
      if (i % 8 == 0)
        c.Draw();
    }
    for (uint32_t i = frame < 8 ? 0 : frame - 7; i <= frame; i++) {
      c.Constants(kVertex, 3, staying[i]);
      c.Draw();
    }
    c.real->Flush();
    Finish();
  }
  int64_t more = ::Buffer::live - before;
  Compare("stays", more > 96 << 20 ? str::format(more >> 20, " MB more") : std::string());
}

// contents that stay or change while the GPU is many chunks behind, then none
static void
Delays() {
  auto &c = Begin();
  auto always = MakeBuffer(1024), seldom = MakeBuffer(1024), once = MakeBuffer(4096);
  c.Constants(kVertex, 0, always);
  c.Constants(kVertex, 3, seldom);
  c.Constants(kPixel, 3, once);
  c.Update(once, Pattern(4096, 1));
  for (uint32_t round = 0; round < 4; round++) {
    GPU::Hold(round % 2 ? Held::Encoding : Held::GPU);
    for (uint32_t chunk = 0; chunk < 24; chunk++) {
      for (uint32_t i = 0; i < 2; i++) {
        c.Update(always, Pattern(1024, 100 * round + chunk));
        c.Draw();
      }
      if (chunk % 7 == 6)
        c.Update(seldom, Pattern(1024, chunk));
      c.Draw();
      c.real->Flush();
    }
    Finish();
  }
  Compare("delays");
}

// as many updates in each frame as in the last, with the GPU as far behind, make no new memory
static void
Steady() {
  auto &c = Begin();
  std::vector<TestBuffer> buffers;
  for (uint32_t i = 0; i < 100; i++)
    buffers.push_back(MakeBuffer(256 << i % 6));
  unsigned before = 0;
  for (uint32_t frame = 0; frame < 24; frame++) {
    if (frame == 12)
      before = ::Buffer::made;
    GPU::Hold(Held::GPU);
    for (uint32_t chunk = 0; chunk < 2; chunk++) {
      for (auto &buffer : buffers) {
        c.Constants(kVertex, 3, buffer);
        c.Update(buffer, Pattern(buffer.size, 2 * frame + chunk));
        c.Draw();
      }
      c.real->Flush();
    }
    Finish();
  }
  auto made = ::Buffer::made - before;
  Compare("steady", made ? str::format(made, " buffers made") : std::string());
}

// resources bound before the shader that reads them, those that an output takes away, and those that are written
// between draws
static void
Resources() {
  auto &c = Begin();
  std::map<uint32_t, TestBuffer> resources, computed;
  for (auto set : {&resources, &computed}) {
    for (uint32_t slot : {0, 1, 2, 70})
      (*set)[slot] = MakeBuffer(16, kInOut);
    for (uint32_t slot : {3, 4, 127})
      (*set)[slot] = MakeTexture();
  }
  for (bool geometry : {false, true})
    for (bool tessellation : {false, true}) {
      for (auto stage : kAllStages)
        for (auto &[slot, resource] : stage == kCompute ? computed : resources)
          c.Resource(stage, slot, resource);
      for (int program : {kSmall, kOther, kNothing, kOther, kSmall}) {
        c.Pipeline(target, program, geometry, tessellation);
        c.Draw();
        c.Dispatch();
      }
      // kOther alone reads these: an output takes one while no shader has it, and has gone when one does
      for (uint32_t slot : {70, 127}) {
        c.Pipeline(target, kSmall, geometry, tessellation);
        c.Target(resources[slot]);
        c.Draw();
        c.Target(target);
        c.Draw();
        c.Pipeline(target, kOther, geometry, tessellation);
        c.Draw();
        c.Dispatch();
        c.Resource(kPixel, slot, resources[slot]);
        c.Draw();
        c.Target(resources[slot]);
        c.Draw();
        c.Resource(kVertex, slot, resources[slot]);
        c.Draw();
      }
      for (auto [slot, other] : {std::pair(2, 1), {4, 3}}) {
        c.Resource(kPixel, slot, resources[other]);
        c.Draw();
        c.Resource(kPixel, slot, {});
        c.Draw();
        c.Dispatch();
        c.Unordered(computed[slot]);
        c.Dispatch();
        c.Unordered({});
        c.Dispatch();
        c.Resource(kCompute, slot, computed[other]);
        c.Dispatch();
      }
    }
  for (auto bind : {kIn, kInOut}) {
    auto buffer = MakeBuffer(16, bind);
    c.Pipeline(target);
    for (auto stage : {kVertex, kPixel, kCompute})
      c.Resource(stage, 2, buffer);
    for (uint32_t i = 0; i < 4; i++) {
      c.Update(buffer, Pattern(16, i));
      i % 2 ? c.Dispatch() : c.Draw();
      c.Draw();
    }
  }
  Compare("resources");
}

// bindings that other states put away and bring back
static void
States() {
  auto &c = Begin();
  auto buffer = MakeBuffer(256), other = MakeBuffer(256), resource = MakeBuffer(16, kIn), texture = MakeTexture(kIn);
  auto sampler = MakeSampler(0, D3D11_FILTER_MIN_MAG_MIP_LINEAR);
  auto level = D3D_FEATURE_LEVEL_11_1;
  Com<ID3DDeviceContextState> swapped;
  EXPECT(SUCCEEDED(device->CreateDeviceContextState(
      0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &swapped
  )));
  State away;
  for (int i = 0; i < 6; i++) {
    for (auto stage : {kVertex, kPixel, kCompute}) {
      c.Constants(stage, i % 2, i % 3 ? buffer : other);
      c.Resource(stage, 2, i % 2 ? resource : TestBuffer{});
      c.Resource(stage, 4, i % 2 ? texture : TestBuffer{});
      c.Sampler(stage, 1, i % 2 ? sampler : TestSampler{});
    }
    c.Update(buffer, Pattern(256, i));
    c.Draw();
    c.Dispatch();
    Com<ID3DDeviceContextState> previous;
    c.real->SwapDeviceContextState(swapped.ptr(), &previous);
    std::swap(c.state, away);
    swapped = std::move(previous);
    if (i) { // the first has no shaders yet
      c.Draw();
      c.Dispatch();
    }
    if (i == 4)
      c.Clear();
    c.Pipeline(target, i % 2 ? kSmall : kOther);
    c.Draw();
    c.Dispatch();
  }
  Compare("states");
}

// a clear and the draw after it are one pass, also through two views of a slice, one as an array
static void
Clears() {
  auto &c = Begin();
  D3D11_TEXTURE2D_DESC desc{16, 16, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, {1, 0}};
  desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
  Com<ID3D11Texture2D> depth;
  EXPECT(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &depth)));
  Com<ID3D11DepthStencilView> cleared, drawn;
  D3D11_DEPTH_STENCIL_VIEW_DESC view{desc.Format, D3D11_DSV_DIMENSION_TEXTURE2D};
  EXPECT(SUCCEEDED(device->CreateDepthStencilView(depth.ptr(), &view, &cleared)));
  view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
  view.Texture2DArray = {0, 0, 1};
  EXPECT(SUCCEEDED(device->CreateDepthStencilView(depth.ptr(), &view, &drawn)));
  c.Target(MakeTexture(kInOut, 16));
  Finish();
  unsigned before = GPU::passes;
  c.real->ClearDepthStencilView(cleared.ptr(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
  Com<ID3D11RenderTargetView> target;
  c.real->OMGetRenderTargets(1, &target, nullptr);
  c.real->OMSetRenderTargets(1, &target, drawn.ptr());
  c.Draw();
  Finish();
  auto passes = GPU::passes - before;
  Compare("clears", passes == 1 ? std::string() : str::format(passes, " passes"));
}

// the draw that stretches a scene over the swap chain's size reads the upscale of it, and every other draw the scene
// (d3d11_subsample.hpp)
static void
Scenes() {
  auto &c = Begin();
  auto resize = [&](uint32_t size) {
    UpscaleScenesTo(static_cast<IMTLD3D11DeviceContext *>(c.real.ptr()), size, size);
  };
  static constexpr uint32_t kFull = 3000;
  resize(kFull);
  auto full = MakeTexture(kInOut, kFull);
  auto scene = MakeTexture(kInOut, kFull / 2), other = MakeTexture(kInOut, kFull / 3);
  D3D11_VIEWPORT viewport{0, 0, kFull, kFull, 0, 1};
  GPU::Hold(Held::Encoding);
  auto stretch = [&](UINT vertices, bool upscaled) {
    c.Draw(vertices);
    if (upscaled)
      expected.rbegin()->second.back().stages[kPixel].resources[4] = kFull;
  };
  for (auto texture : {scene, other, scene}) {
    c.Pipeline(full, kStretch);
    c.real->RSSetViewports(1, &viewport);
    for (auto stage : {kVertex, kPixel})
      c.Resource(stage, 4, texture);
    for (UINT vertices : {9, 3, 9, 6, 3, 9})
      stretch(vertices, vertices <= 6);
    // another shader, target and viewport
    c.Shader(kPixel, kOther);
    stretch(3, false);
    c.Shader(kPixel, kStretch);
    stretch(3, true);
    c.Target(target);
    stretch(3, false);
    c.Target(full);
    stretch(3, true);
    c.Resource(kPixel, 4, {});
    stretch(3, false);
    c.real->Flush();
  }
  scene = other = {};
  resize(0);
  Compare("scenes");
}

// a shader has the emulations its samplers need from the draw that first has them, and is without them again from the
// first that hasn't
static void
Samplers() {
  auto &c = Begin();
  auto plain = MakeSampler(0, D3D11_FILTER_ANISOTROPIC);
  const TestSampler samplers[] = {
      MakeSampler(kMinMax, D3D11_FILTER_MINIMUM_MIN_MAG_MIP_POINT),
      MakeSampler(kMinMax, D3D11_FILTER_MAXIMUM_ANISOTROPIC),
      MakeSampler(kPointZero, D3D11_FILTER_COMPARISON_MIN_MAG_MIP_POINT, D3D11_COMPARISON_EQUAL),
      MakeSampler(kPointZero, D3D11_FILTER_COMPARISON_MIN_MAG_POINT_MIP_LINEAR, D3D11_COMPARISON_NOT_EQUAL),
      MakeSampler(kAnisoBias, D3D11_FILTER_ANISOTROPIC, D3D11_COMPARISON_NEVER, 1),
      // these look alike, and need none
      MakeSampler(0, D3D11_FILTER_COMPARISON_MIN_MAG_MIP_POINT, D3D11_COMPARISON_LESS_EQUAL),
      MakeSampler(0, D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR, D3D11_COMPARISON_EQUAL),
      MakeSampler(0, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_COMPARISON_EQUAL),
      MakeSampler(0, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_COMPARISON_NEVER, 1),
  };
  // by draw and stage, all that the samplers of the stages in its function need
  std::map<std::pair<uint32_t, uint32_t>, uint32_t> needed;
  for (bool geometry : {false, true})
    for (bool tessellation : {false, true}) {
      c.Pipeline(target, kSmall, geometry, tessellation);
      for (auto stage : kAllStages)
        for (uint32_t slot : {0, 1, 5})
          c.Sampler(stage, slot, plain);
      for (auto stage : kAllStages) {
        // of one kind, so that the changes between them are within a pass
        auto draw = [&] {
          stage == kCompute ? c.Dispatch() : c.Draw();
          auto &[id, reads] = *expected.rbegin();
          std::map<uint32_t, uint32_t> needs;
          for (auto &[stage, read] : reads.back().stages)
            for (auto &[_, sampler] : read.samplers)
              needs[stage] |= sampler.needs;
          for (auto &[stage, _] : reads.back().stages) {
            // the vertex shader runs in the hull shader's function, and the geometry shader in the domain shader's
            auto other = !tessellation         ? stage
                         : stage == kVertex    ? kHull
                         : stage == kHull      ? kVertex
                         : stage == kGeometry  ? kDomain
                         : stage == kDomain    ? kGeometry
                                               : stage;
            needed[{id, stage}] = needs[stage] | needs[other];
          }
        };
        draw();
        for (auto &sampler : samplers) {
          c.Sampler(stage, 1, sampler);
          draw();
          c.Sampler(stage, 1, {});
          draw();
          c.Sampler(stage, 1, plain);
          draw();
          // which kOther reads, and kSmall doesn't
          c.Sampler(stage, 5, sampler);
          draw();
          c.Pipeline(target, kOther, geometry, tessellation);
          draw();
          c.Pipeline(target, kSmall, geometry, tessellation);
          draw();
          c.Sampler(stage, 5, {});
        }
      }
    }
  Finish();
  std::string wrong;
  for (auto &run : GPU::runs)
    for (auto &[stage, read] : run.stages) {
      uint32_t all = Emulations(stage);
      if (auto needs = needed.at({run.id, stage}); wrong.empty() && (read.flags & all) != (all & ~needs))
        wrong = str::format(
            "draw ", run.id, "'s ", Name(stage), " shader leaves out emulations ", read.flags & all, ", not ",
            all & ~needs
        );
    }
  Compare("samplers", wrong);
}

// contexts that record on threads of their own, while the immediate context uses the same buffers
static void
Threads() {
  auto &c = Begin();
  std::vector<TestBuffer> constants, resources, textures;
  for (uint32_t i = 0; i < 4; i++) {
    constants.push_back(MakeBuffer(1024));
    resources.push_back(MakeBuffer(16, kInOut));
    textures.push_back(MakeTexture());
  }
  auto frame = [&](Context &context, uint32_t seed) {
    context.Pipeline(target);
    for (uint32_t i = 0; i < 200; i++) {
      auto &buffer = constants[(seed + i) % 4];
      context.Constants(kVertex, 3, buffer);
      context.Resource(kPixel, 2, resources[i % 4]);
      context.Resource(kPixel, 4, textures[i % 4]);
      context.Update(buffer, Pattern(1024, seed + i / 8));
      context.Draw();
      if (&context == &c && i % 64 == 63)
        c.real->Flush();
    }
  };
  List lists[3];
  std::vector<std::thread> threads;
  for (uint32_t i = 0; i < std::size(lists); i++)
    threads.emplace_back([&, i] {
      auto context = Context::Deferred();
      frame(context, 10 * i);
      lists[i] = context.Finish();
    });
  frame(c, 100);
  for (auto &thread : threads)
    thread.join();
  for (auto &list : lists) {
    c.Execute(list, true);
    c.Draw();
  }
  Compare("threads");
}

// calls in any order
static void
Random(uint32_t seed) {
  std::mt19937 random(seed);
  auto pick = [&](auto &from) -> auto & { return from[random() % std::size(from)]; };
  auto &c = Begin();
  auto one = Context::Deferred(), two = Context::Deferred();
  one.Pipeline(target);
  two.Pipeline(target);
  Context *contexts[] = {&c, &c, &one, &two}, *context = &c;
  static constexpr uint32_t sizes[] = {16, 256, 1024, 1040, 4096, 5120, 65536};
  static constexpr UINT firsts[] = {0, 16, 32, 64, 0x10000000}, counts[] = {16, 64, 4096};
  static constexpr uint32_t constant_slots[] = {0, 1, 3}, sampler_slots[] = {0, 1, 5};
  // those of buffers, then those of textures
  static constexpr uint32_t resource_slots[2][4] = {{0, 1, 2, 70}, {3, 4, 4, 127}};
  std::vector<TestBuffer> constants(1), dynamic, resources[2], computed[2];
  for (bool texture : {false, true})
    for (auto sets : {resources, computed}) {
      auto &made = sets[texture];
      made.emplace_back();
      for (auto bind : {kIn, kIn, kInOut, kInOut})
        made.push_back(texture ? MakeTexture(bind) : MakeBuffer(16, bind));
    }
  for (uint32_t i = 0; i < 12; i++)
    constants.push_back(MakeBuffer(pick(sizes)));
  for (uint32_t i = 0; i < 4; i++)
    constants.push_back(dynamic.emplace_back(MakeBuffer(1024, kConstants, D3D11_USAGE_DYNAMIC)));
  const TestSampler samplers[] = {
      {},
      MakeSampler(0, D3D11_FILTER_MIN_MAG_MIP_LINEAR),
      MakeSampler(kMinMax, D3D11_FILTER_MINIMUM_MIN_MAG_MIP_POINT),
      MakeSampler(kPointZero, D3D11_FILTER_COMPARISON_MIN_MAG_MIP_POINT, D3D11_COMPARISON_EQUAL),
      MakeSampler(kAnisoBias, D3D11_FILTER_ANISOTROPIC, D3D11_COMPARISON_NEVER, 1),
  };
  std::vector<List> lists;
  uint32_t held = 0; // chunks since the GPU stopped
  for (uint32_t step = 0; step < 1500; step++) {
    auto stage = pick(kAllStages);
    auto &buffer = constants[1 + random() % 12];
    uint32_t size = buffer.size;
    switch (random() % 28) {
    case 0:
    case 1:
      context->Constants(stage, pick(constant_slots), pick(constants));
      break;
    case 2:
      if (auto &ranged = pick(constants); ranged.bytes)
        context->Constants(stage, pick(constant_slots), ranged, pick(firsts), pick(counts));
      break;
    case 3: {
      bool texture = random() % 2;
      auto &views = (stage == kCompute ? computed : resources)[texture];
      context->Resource(stage, pick(resource_slots[texture]), pick(views));
      break;
    }
    case 4: context->Sampler(stage, pick(sampler_slots), pick(samplers)); break;
    case 5: context->Pipeline(target, random() % kPrograms, random() % 4 == 0, random() % 4 == 0); break;
    case 6:
    case 7:
    case 8:
    case 9:
      // of few, so that the same come again
      context->Update(buffer, Pattern(size, random() % 2));
      break;
    case 10: context->Update(buffer, 0, Pattern(16, random() % 2)); break;
    case 11:
      if (auto &from = constants[1 + random() % 16]; from.size == size && from.bytes != buffer.bytes)
        context->Copy(buffer, from);
      break;
    case 12:
      if (auto &from = constants[1 + random() % 16]; from.bytes != buffer.bytes)
        context->Copy(buffer, size - 16, from, 0, 16);
      break;
    case 13: context->Map(pick(dynamic), D3D11_MAP_WRITE_DISCARD, 0, Pattern(1024, random() % 4)); break;
    case 14:
      if (auto &output = pick(resources[random() % 2]); output.target && random() % 2)
        context->Target(output);
      else
        context->Target(target);
      break;
    case 15: {
      auto &output = pick(computed[random() % 2]);
      context->Unordered(output.unordered ? output : TestBuffer{});
      break;
    }
    case 16:
    case 17: context->Dispatch(); break;
    case 18:
      if (random() % 4 == 0 && held < 24) {
        c.real->Flush();
        held += held != 0;
      }
      break;
    case 19:
      context = pick(contexts);
      break;
    case 20:
      if (context != &c) {
        lists.push_back(context->Finish());
        context->Pipeline(target);
      }
      break;
    case 21:
      // once and in no other list (Lists has those)
      if (!lists.empty()) {
        c.Execute(lists.back(), random() % 2);
        c.Pipeline(target);
        lists.pop_back();
      }
      break;
    case 22:
      if (random() % 8 == 0) {
        Finish();
        held = random() % 2;
        GPU::Hold(!held ? Held::Nothing : random() % 2 ? Held::GPU : Held::Encoding);
      }
      break;
    case 23:
      // what was bound of the old one stays so
      if (random() % 8 == 0)
        buffer = MakeBuffer(size);
      break;
    case 24:
      if (auto &read = pick((random() % 2 ? resources : computed)[0]); read.bytes)
        context->Update(read, Pattern(16, random() % 2));
      break;
    default: context->Draw(); break;
    }
  }
  Compare(str::format("random ", seed));
}

int
main() {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  auto made = CreateD3D11Device(CreateMullionDevice({adapter.GetMTLDevice()}), &adapter, D3D_FEATURE_LEVEL_11_1, 0);
  EXPECT(SUCCEEDED(made->QueryInterface(IID_PPV_ARGS(&device))));
  device->GetImmediateContext1(&immediate.real);
  for (auto stage : kAllStages)
    programs[stage] = {
        MakeProgram({stage, {{0, 16}, {3, 64}}, {1, 2}, {3, 4}, {0, 1}}),
        MakeProgram({stage, {{1, 64}, {3, 16}}, {0, 2, 70}, {4, 127}, {1, 5}}),
        MakeProgram({stage, {{3, 4096}}, {}, {}, {}}),
        MakeProgram({stage, {}, {}, {}, {}}),
        MakeProgram({stage, {}, {}, {4}, {0}}),
    };
  target = MakeBuffer(256, kInOut);
  Updates();
  Maps();
  Ranges();
  Samplers();
  Resources();
  Scenes();
  States();
  Clears();
  Lists();
  Releases();
  Predicates();
  Floods();
  Stays();
  Delays();
  Steady();
  Threads();
  for (uint32_t seed = 1; seed <= 40; seed++)
    Random(seed);
  programs.clear();
  target = {};
  immediate = {};
  device = nullptr;
  return !passed;
}
