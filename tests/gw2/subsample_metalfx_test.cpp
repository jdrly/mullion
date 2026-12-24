// MULLION_SUBSAMPLE_METALFX (d3d11_gw2_metalfx.hpp), without a GPU or Windows: what turns it on, which shaders can read
// an upscaled scene, which draw of a frame is taken for the stretch, how little a frame at native resolution is looked
// at, and what a resize or a refusal of MetalFX's does to the upscalers. builds for the host:
//   g++ -std=c++20 -Isrc/d3d11 -Isrc/util -Isrc/winemetal tests/gw2/subsample_metalfx_test.cpp
//     src/util/sha1/sha1_util.cpp sha1.o -o subsample && ./subsample
#include "check.hpp"
#include "d3d11_gw2_metalfx.hpp"

#include <map>
#include <memory>
#include <random>
#include <thread>

// the parser's own names of the opcodes, from a header that isn't written for these warnings
typedef uint32_t UINT;
typedef int32_t INT;
typedef float FLOAT;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#include "../../libs/DXBCParser/d3d12tokenizedprogramformat.hpp"
#pragma GCC diagnostic pop

static std::map<std::string, std::string> environment;

namespace mullion::env {
std::string
getEnvVar(const char *name) {
  auto found = environment.find(name);
  return found == environment.end() ? "" : found->second;
}
} // namespace mullion::env

using namespace mullion;
using namespace mullion::subsample;

namespace {

static_assert(kLd == uint32_t(microsoft::D3D10_SB_OPCODE_LD) && kLdMs == uint32_t(microsoft::D3D10_SB_OPCODE_LD_MS));
static_assert(kCustomData == uint32_t(microsoft::D3D10_SB_OPCODE_CUSTOMDATA) &&
              kResinfo == uint32_t(microsoft::D3D10_SB_OPCODE_RESINFO));
static_assert(kSample == uint32_t(microsoft::D3D10_SB_OPCODE_SAMPLE) &&
              kSampleB == uint32_t(microsoft::D3D10_SB_OPCODE_SAMPLE_B));
static_assert(kGather4 == uint32_t(microsoft::D3D10_1_SB_OPCODE_GATHER4) &&
              kGather4C == uint32_t(microsoft::D3D11_SB_OPCODE_GATHER4_C));
static_assert(kGather4PoC == uint32_t(microsoft::D3D11_SB_OPCODE_GATHER4_PO_C));
static_assert(kGather4Feedback == uint32_t(microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK));
static_assert(kGather4PoCFeedback == uint32_t(microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK));
static_assert(kLdFeedback == uint32_t(microsoft::D3DWDDM1_3_SB_OPCODE_LD_FEEDBACK));
static_assert(kLdMsFeedback == uint32_t(microsoft::D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK));
static_assert(kSampleLFeedback == uint32_t(microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK));
static_assert(kSampleCLzFeedback == uint32_t(microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_C_LZ_FEEDBACK));
static_assert(kSampleClampFeedback == uint32_t(microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_CLAMP_FEEDBACK));
static_assert(kSampleCClampFeedback == uint32_t(microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_C_CLAMP_FEEDBACK));

constexpr Size k4K{3840, 2160}, k1440{2560, 1440}, k1080{1920, 1080}, k720{1280, 720};

void
OffUnlessAsked() {
  CHECK(settings().mode == Mode::Off && !Enabled());
  for (auto off : {"", "0", "2", "true", "on", "LOG", " 1", "1 ", "01"}) {
    auto parsed = Settings::Parse(off, "ab");
    CHECK(parsed.mode == Mode::Off);
    CHECK(parsed.unknown == (*off && std::string_view(off) != "0"));
  }
  CHECK(Settings::Parse("1", "").mode == Mode::On && !Settings::Parse("1", "").unknown);
  CHECK(Settings::Parse("log", "").mode == Mode::Log && !Settings::Parse("log", "").unknown);
  CHECK(Settings::Parse("1", "00FfAb").pin == "00ffab");
  // off looks at no draw, and on at none larger than two triangles or instanced
  for (uint32_t vertices : {1u, 3u, 4u, 6u, 7u, 36u, 100000u})
    for (uint32_t instances : {1u, 2u}) {
      CHECK(!MayStretch(Mode::Off, vertices, instances));
      for (auto mode : {Mode::On, Mode::Log})
        CHECK(MayStretch(mode, vertices, instances) == (vertices <= 6 && instances == 1));
    }
}

using Words = std::vector<uint32_t>;

void
Append(std::vector<uint8_t> &bytes, uint32_t word) {
  for (int i = 0; i < 4; i++)
    bytes.push_back(uint8_t(word >> 8 * i));
}

std::vector<uint8_t>
Container(const std::vector<std::pair<const char *, Words>> &chunks) {
  std::vector<uint8_t> bytes{'D', 'X', 'B', 'C'};
  bytes.resize(20);
  Append(bytes, 1);
  uint32_t offset = 32 + 4 * chunks.size(), size = offset;
  for (auto &[name, words] : chunks)
    size += 8 + 4 * words.size();
  Append(bytes, size);
  Append(bytes, chunks.size());
  for (auto &[name, words] : chunks) {
    Append(bytes, offset);
    offset += 8 + 4 * words.size();
  }
  for (auto &[name, words] : chunks) {
    bytes.insert(bytes.end(), name, name + 4);
    Append(bytes, 4 * words.size());
    for (auto word : words)
      Append(bytes, word);
  }
  return bytes;
}

// ps_5_0 of instructions, each an opcode and its length in dwords
Words
Program(std::initializer_list<std::pair<uint32_t, uint32_t>> instructions) {
  Words words{0x50, 0};
  for (auto [opcode, length] : instructions) {
    words.push_back(opcode | length << 24);
    // operands that would be loads if they were taken for instructions
    words.insert(words.end(), length - 1, kLd | 1 << 24);
  }
  words[1] = words.size();
  return words;
}

Counts
Scan(const std::vector<uint8_t> &bytes) {
  // its own allocation, so that the address sanitizer sees a read past the end
  std::unique_ptr<uint8_t[]> copy(new uint8_t[bytes.size()]);
  std::copy(bytes.begin(), bytes.end(), copy.get());
  return ScanShader(copy.get(), bytes.size());
}

constexpr uint32_t kRet = 62, kDclTexture = 88, kDclSampler = 90;
const Words kStretch = Program({{kDclSampler, 3}, {kDclTexture, 4}, {kSample, 9}, {kRet, 1}});
const Words kFetch = Program({{kDclTexture, 4}, {kResinfo, 6}, {kLd, 8}, {kRet, 1}});

void
ScansShaders() {
  auto counts = Scan(Container({{"RDEF", {1, 2, 3}}, {"ISGN", {4}}, {"SHEX", kStretch}, {"STAT", {5}}}));
  CHECK(counts.parsed && counts.sample == 1 && !counts.load && !counts.resinfo && counts.total == 4);
  counts = Scan(Container({{"SHDR", kFetch}}));
  CHECK(counts.parsed && !counts.sample && counts.load == 1 && counts.resinfo == 1 && counts.total == 4);
  // every instruction that takes texel coordinates, and every one that samples
  for (uint32_t opcode = 0; opcode < 240; opcode++) {
    if (opcode == kCustomData)
      continue;
    counts = Scan(Container({{"SHEX", Program({{opcode, 5}, {kRet, 1}})}}));
    bool loads = opcode == 45 || opcode == 46 || opcode == 223 || opcode == 224;
    bool samples = (opcode >= 69 && opcode <= 74) || opcode == 109 || (opcode >= 126 && opcode <= 128) ||
                   (opcode >= 219 && opcode <= 222) || (opcode >= 228 && opcode <= 233);
    CHECK(counts.parsed && counts.load == loads && counts.sample == samples && counts.total == 2);
  }
  // a block of constants has its length in the next dword, and its values are no instructions
  Words block{0x50, 9, kCustomData, 5, kLd | 1 << 24, kLd | 1 << 24, kLd | 1 << 24, kSample | 1 << 24, kRet | 1 << 24};
  counts = Scan(Container({{"SHEX", block}}));
  CHECK(counts.parsed && !counts.load && counts.sample == 1 && counts.total == 3);
}

void
RefusesBrokenShaders() {
  CHECK(!ScanShader(nullptr, 0).parsed && !ScanShader(nullptr, 100).parsed);
  auto whole = Container({{"RDEF", {1}}, {"SHEX", kStretch}});
  for (size_t length = 0; length < whole.size(); length++)
    CHECK(!Scan({whole.begin(), whole.begin() + length}).parsed);
  CHECK(!Scan(Container({})).parsed && !Scan(Container({{"RDEF", {1, 2}}})).parsed);
  CHECK(!Scan(Container({{"SHEX", {}}})).parsed && !Scan(Container({{"SHEX", {0x50}}})).parsed);
  auto broken = [](Words words) { return !Scan(Container({{"SHEX", std::move(words)}})).parsed; };
  CHECK(broken({0x50, 4, 0, 0}));                                   // an instruction without a length
  CHECK(broken({0x50, 3, kSample | 9 << 24}));                      // one past the end
  CHECK(broken({0x50, 4, kSample | 3 << 24, 0}));                   // by a dword
  CHECK(broken({0x50, 400, kRet | 1 << 24}));                       // a program longer than its chunk
  CHECK(broken({0x50, 3, kCustomData}));                            // constants without a length
  CHECK(broken({0x50, 4, kCustomData, 0}));                         // of none
  CHECK(broken({0x50, 4, kCustomData, 0xffffffff}));                // and of too many
  // whatever a byte is changed to, nothing outside the container is read
  std::mt19937 random(588);
  for (unsigned i = 0; i < 20000; i++) {
    auto bytes = whole;
    for (unsigned changes = 1 + random() % 4; changes; changes--)
      bytes[random() % bytes.size()] = random() % 3 ? random() : 0xff;
    Scan(bytes);
  }
}

void
JudgesShaders() {
  auto stretch = Container({{"SHEX", kStretch}}), fetch = Container({{"SHEX", kFetch}});
  auto id = [](auto &bytes) { return Sha1HashState::compute(bytes.data(), bytes.size()); };
  ShaderTable table;
  table.Note(id(stretch), stretch.data(), stretch.size());
  table.Note(id(fetch), fetch.data(), fetch.size());
  auto judge = [&](const Sha1Digest &sha1, std::string_view pin) {
    return JudgeShader(table.Find(sha1), sha1, pin).refusal;
  };
  CHECK(judge(id(stretch), "") == Refusal::None);
  CHECK(judge(id(fetch), "") == Refusal::Load);
  CHECK(judge(Sha1Digest{}, "") == Refusal::Unparsed);
  auto name = id(stretch).string();
  CHECK(judge(id(stretch), name) == Refusal::None && judge(id(stretch), name.substr(0, 7)) == Refusal::None);
  CHECK(judge(id(stretch), name + "0") == Refusal::Pin && judge(id(stretch), "xyz") == Refusal::Pin);
  CHECK(judge(id(fetch), name) == Refusal::Pin);

  // shaders are made on many threads while others draw
  std::vector<std::thread> threads;
  for (uint8_t thread = 0; thread < 4; thread++)
    threads.emplace_back([&, thread] {
      for (unsigned i = 0; i < 400; i++) {
        Sha1Digest sha1{{uint8_t(i), uint8_t(i >> 8), uint8_t(thread % 2)}};
        table.Note(sha1, stretch.data(), stretch.size());
        CHECK(table.Find(sha1).parsed && table.Find(id(fetch)).load == 1);
      }
    });
  for (auto &thread : threads)
    thread.join();
}

void
AsksOnceForEachKey() {
  Memo<int, 4> memo;
  std::array<int, 64> keys{};
  unsigned made = 0;
  auto get = [&](int &key, int value) { return memo.Get(&key, [&] { return made++, value; }); };
  for (unsigned i = 0; i < 10; i++)
    CHECK(get(keys[0], i ? 7 : 100) == 100);
  CHECK(made == 1);
  // more keys than it has room for push each other out, and are never taken for one another
  for (unsigned round = 0; round < 3; round++)
    for (int i = 0; i < int(keys.size()); i++)
      CHECK(get(keys[i], i + 100) == i + 100);
  // no key is no answer to keep
  CHECK(memo.Get(nullptr, [] { return 1; }) == 1 && memo.Get(nullptr, [] { return 2; }) == 2);
}

Target
Whole(Size size, Size swapchain) {
  return {1, size, swapchain, 1, 1, 0, 0, float(size.width), float(size.height)};
}

void
MatchesTheTarget() {
  CHECK(CheckTarget(Whole(k4K, k4K)) == Refusal::None);
  CHECK(CheckTarget(Whole(k1080, k4K)) == Refusal::Swapchain && CheckTarget(Whole(k4K, k1080)) == Refusal::Swapchain);
  CHECK(CheckTarget(Whole(k4K, {})) == Refusal::Swapchain && CheckTarget(Whole({}, {})) == Refusal::Swapchain);
  CHECK(CheckTarget(Whole({3840, 2161}, k4K)) == Refusal::Swapchain);
  auto changed = [](auto change) {
    auto target = Whole(k4K, k4K);
    change(target);
    return CheckTarget(target);
  };
  CHECK(changed([](Target &target) { target.targets = 0; }) == Refusal::Targets);
  CHECK(changed([](Target &target) { target.targets = 2; }) == Refusal::Targets);
  CHECK(changed([](Target &target) { target.viewports = 0; }) == Refusal::Viewport);
  CHECK(changed([](Target &target) { target.x = 1; }) == Refusal::Viewport);
  CHECK(changed([](Target &target) { target.y = -1; }) == Refusal::Viewport);
  CHECK(changed([](Target &target) { target.width = 1920; }) == Refusal::Viewport);
  CHECK(changed([](Target &target) { target.height = 2159.5; }) == Refusal::Viewport);
  CHECK(changed([](Target &target) { target.samples = 4; }) == Refusal::TargetSamples);
}

Refusal
Stretch(Size source, Size target) {
  auto sources = ScanSources(1, 0, target, [&](unsigned) { return source; });
  return sources.slot < 0 ? Refusal::Sources : CheckSources(sources, target);
}

void
MatchesTheScene() {
  for (auto target : {k4K, k1440, k1080, Size{3024, 1964}, Size{3440, 1440}, Size{1366, 768}})
    for (double ratio : {1.25, 1.5, 2.0, 3.0, 3.99}) {
      Size scene{uint32_t(target.width / ratio), uint32_t(target.height / ratio)};
      CHECK(Stretch(scene, target) == Refusal::None);
    }
  // the bounds: 1.25 and 4 times, and 2% between the axes
  CHECK(Stretch({800, 600}, {1000, 750}) == Refusal::None && Stretch({801, 600}, {1000, 750}) == Refusal::Sources);
  CHECK(Stretch({960, 540}, k4K) == Refusal::None && Stretch({959, 540}, k4K) == Refusal::Ratio);
  CHECK(Stretch({1000, 1000}, {2000, 2039}) == Refusal::None && Stretch({1000, 1000}, {2000, 2041}) == Refusal::Ratio);
  CHECK(Stretch({1920, 540}, k4K) == Refusal::Ratio);
  CHECK(Stretch(k4K, k4K) == Refusal::Sources && Stretch({4096, 4096}, k4K) == Refusal::Sources);
  // no icon is a scene
  CHECK(Stretch({64, 64}, k4K) == Refusal::Sources && Stretch({479, 270}, k4K) == Refusal::Sources);

  // slots are visited in order, those of the mask alone, up to t127
  std::map<unsigned, Size> bound{{0, {}}, {7, {3200, 1800}}, {12, k1080}, {63, {32, 32}}, {64, k1080}, {127, k4K}};
  std::vector<unsigned> visited;
  auto scan = [&](uint64_t low, uint64_t high) {
    visited.clear();
    return ScanSources(low, high, k4K, [&](unsigned slot) { return visited.push_back(slot), bound.at(slot); });
  };
  auto sources = scan(1 | 1 << 7 | 1ull << 63, 1 | 1ull << 63);
  CHECK((visited == std::vector<unsigned>{0, 7, 63, 64, 127}));
  CHECK(sources.slot == 64 && sources.size == k1080 && sources.smaller == 2 && sources.full == 1);
  CHECK(CheckSources(sources, k4K) == Refusal::Sources);
  CHECK(CheckSources(scan(1, 1 | 1ull << 63), k4K) == Refusal::FullSize);
  sources = scan(1 | 1 << 7, 1);
  CHECK(CheckSources(sources, k4K) == Refusal::None && sources.slot == 64);
  CHECK(scan(0, 0).slot == -1 && visited.empty());
}

Source
Scene(uint32_t format = WMTPixelFormatRGBA8Unorm_sRGB) {
  return {format, true, true, 1, 1, true};
}

void
MatchesTheTexture() {
  for (auto format : {WMTPixelFormatRGBA8Unorm, WMTPixelFormatBGRA8Unorm, WMTPixelFormatRGBA8Unorm_sRGB,
                      WMTPixelFormatBGRA8Unorm_sRGB, WMTPixelFormatRGB10A2Unorm, WMTPixelFormatBGR10A2Unorm}) {
    CHECK(ProcessingOf(format) == Processing::Perceptual && CheckSource(Scene(format)) == Refusal::None);
  }
  for (auto format : {WMTPixelFormatRG11B10Float, WMTPixelFormatRGBA16Float})
    CHECK(ProcessingOf(format) == Processing::Hdr && CheckSource(Scene(format)) == Refusal::None);
  for (auto format : {WMTPixelFormatInvalid, WMTPixelFormatR8Unorm, WMTPixelFormatRGBA8Uint, WMTPixelFormatBGRX8Unorm,
                      WMTPixelFormatDepth32Float, WMTPixelFormatRGBA32Float})
    CHECK(CheckSource(Scene(format)) == Refusal::Format);
  auto changed = [](auto change) {
    auto source = Scene();
    change(source);
    return CheckSource(source);
  };
  CHECK(changed([](Source &source) { source.plain_view = false; }) == Refusal::View);
  CHECK(changed([](Source &source) { source.first_level = false; }) == Refusal::Mips);
  CHECK(changed([](Source &source) { source.levels = 2; }) == Refusal::Mips);
  CHECK(changed([](Source &source) { source.samples = 4; }) == Refusal::Samples);
  CHECK(changed([](Source &source) { source.shader_read = false; }) == Refusal::Usage);
}

// a draw as the context would answer for it, counting what it is asked
struct Draw {
  Target aim;
  bool blend = false;
  Refusal pixel = Refusal::None;
  std::vector<Size> textures;
  Source texture = Scene();
  unsigned vertices = 3;

  struct {
    unsigned blend = 0, shader = 0, textures = 0, texture = 0;
  } asked{};
  PixelShader judged{};

  Target
  target() {
    return aim;
  }
  bool
  blends() {
    asked.blend++;
    return blend;
  }
  const PixelShader &
  shader() {
    asked.shader++;
    judged.refusal = pixel;
    return judged;
  }
  Sources
  sources(Size target) {
    return ScanSources((1ull << textures.size()) - 1, 0, target, [&](unsigned slot) {
      asked.textures++;
      return textures[slot];
    });
  }
  Source
  source(unsigned) {
    asked.texture++;
    return texture;
  }
};

void
FindsTheStretch() {
  for (auto mode : {Mode::On, Mode::Log}) {
    Draw stretch{Whole(k4K, k4K), false, Refusal::None, {k1080}};
    auto decision = Decide(mode, stretch);
    CHECK(decision.accepted() && decision.sources.slot == 0 && decision.sources.size == k1080);
    CHECK(decision.target.size == k4K && decision.source.format == WMTPixelFormatRGBA8Unorm_sRGB);
    // each thing wrong with it, alone, is the refusal
    auto wrong = [&](Refusal refusal, auto change) {
      Draw draw{Whole(k4K, k4K), false, Refusal::None, {k1080}};
      change(draw);
      auto decision = Decide(mode, draw);
      CHECK(!decision.accepted() && decision.refusal == refusal);
      // the log has it as a candidate all the same
      CHECK(mode == Mode::On || decision.candidate);
    };
    wrong(Refusal::Targets, [](Draw &draw) { draw.aim.targets = 2; });
    wrong(Refusal::Swapchain, [](Draw &draw) { draw.aim.swapchain = k1440; });
    wrong(Refusal::Viewport, [](Draw &draw) { draw.aim.width = 100; });
    wrong(Refusal::TargetSamples, [](Draw &draw) { draw.aim.samples = 2; });
    wrong(Refusal::Blend, [](Draw &draw) { draw.blend = true; });
    wrong(Refusal::Pin, [](Draw &draw) { draw.pixel = Refusal::Pin; });
    wrong(Refusal::Load, [](Draw &draw) { draw.pixel = Refusal::Load; });
    wrong(Refusal::Sources, [](Draw &draw) { draw.textures.push_back(k720); });
    wrong(Refusal::FullSize, [](Draw &draw) { draw.textures.push_back(k4K); });
    wrong(Refusal::Ratio, [](Draw &draw) { draw.textures[0] = {1920, 540}; });
    wrong(Refusal::Mips, [](Draw &draw) { draw.texture.levels = 3; });
    wrong(Refusal::Format, [](Draw &draw) { draw.texture.format = WMTPixelFormatR32Float; });
    // the first of two is named
    wrong(Refusal::Swapchain, [](Draw &draw) { draw.aim.swapchain = k1440, draw.blend = true; });
  }
}

// what the contexts do with a frame: which slots draw with an upscale, and what it took
struct Context {
  Mode mode = Mode::On;
  bool supported = true;
  unsigned made = 0, upscaled = 0;
  struct Upscaler {
    std::shared_ptr<int> scaler;
    explicit operator bool() const {
      return bool(scaler);
    }
  };
  Upscalers<Upscaler> upscalers{};

  bool
  Run(Draw &draw) {
    if (!MayStretch(mode, draw.vertices, 1))
      return false;
    auto decision = Decide(mode, draw);
    if (!decision.accepted() || mode != Mode::On)
      return false;
    auto upscaler = upscalers.For(
        {decision.source.format, decision.sources.size, decision.target.size},
        [&](const Shape &) { return made++, Upscaler{supported ? std::make_shared<int>(made) : nullptr}; }
    );
    upscaled += bool(upscaler);
    return bool(upscaler);
  }
};

// GW2's draws of a frame at `window` with its scene at `scene`
struct Frame {
  Draw geometry, half, stretch;
  std::vector<Draw> ui;

  Frame(Size scene, Size window) {
    Size smaller{scene.width / 2, scene.height / 2};
    geometry = {Whole(scene, window), false, Refusal::None, {{1024, 1024}, {512, 512}}};
    geometry.vertices = 3000;
    // the scene's own passes at half its size, which could be taken for a stretch
    half = {Whole(scene, window), false, Refusal::None, {smaller}};
    if (scene == window)
      half.textures.push_back(scene);
    stretch = {Whole(window, window), false, Refusal::None, {scene}};
    for (Size icon : {Size{64, 64}, Size{256, 256}, Size{1024, 1024}, k1080, window}) {
      ui.push_back({Whole(window, window), true, Refusal::None, {icon}});
      ui.back().vertices = 6;
    }
  }
};

void
UpscalesTheSceneAlone() {
  const std::pair<Size, Size> settings[]{{k1080, k4K}, {k720, k4K}, {k720, k1440}, {{1512, 982}, {3024, 1964}}};
  for (auto [scene, window] : settings) {
    Context context;
    for (unsigned i = 1; i <= 100; i++) {
      Frame frame(scene, window);
      CHECK(!context.Run(frame.geometry) && !context.Run(frame.half));
      CHECK(context.Run(frame.stretch));
      for (auto &draw : frame.ui) {
        CHECK(!context.Run(draw));
        // blending, which all of the UI does, is enough to let it go
        CHECK(!draw.asked.shader && !draw.asked.textures && !draw.asked.texture);
      }
      CHECK(context.made == 1 && context.upscaled == i && context.upscalers.size() == 1);
    }
    // the log changes nothing, and off asks nothing
    for (auto mode : {Mode::Log, Mode::Off}) {
      Context quiet{.mode = mode};
      Frame frame(scene, window);
      CHECK(!quiet.Run(frame.stretch) && !quiet.made);
      CHECK(bool(frame.stretch.asked.textures) == (mode == Mode::Log));
    }
  }
}

void
LeavesNativeAlone() {
  Context context;
  Frame frame(k4K, k4K);
  CHECK(!context.Run(frame.geometry) && !frame.geometry.asked.blend);
  // a pass over the whole scene: its textures are measured, and one of the target's size ends it
  for (auto draw : {&frame.half, &frame.stretch}) {
    CHECK(!context.Run(*draw));
    CHECK(draw->asked.textures == draw->textures.size() && !draw->asked.texture);
  }
  for (auto &draw : frame.ui)
    CHECK(!context.Run(draw) && draw.asked.blend == 1 && !draw.asked.shader && !draw.asked.textures);
  // a shader that can't be the stretch's has none of its textures looked at
  Draw loads{Whole(k4K, k4K), false, Refusal::Load, {k1080}};
  CHECK(!context.Run(loads) && loads.asked.shader == 1 && !loads.asked.textures);
  // and a target of another size not even its blending
  Draw shadow{Whole({2048, 2048}, k4K), false, Refusal::None, {{1024, 1024}}};
  CHECK(!context.Run(shadow) && !shadow.asked.blend && !shadow.asked.shader);
  CHECK(!context.made && !context.upscalers.size());
}

void
FollowsResizes() {
  Context context;
  Frame before(k1080, k4K), after(k720, k1440);
  CHECK(context.Run(before.stretch) && context.made == 1);
  // the frame between the resize and the game's new targets is stretched as the game does it
  Draw late = before.stretch;
  late.aim.swapchain = k1440;
  CHECK(!context.Run(late) && context.made == 1);
  CHECK(context.Run(after.stretch) && context.made == 2 && context.upscalers.size() == 1);
  CHECK(context.Run(after.stretch) && context.made == 2);
  CHECK(context.Run(before.stretch) && context.made == 3 && context.upscalers.size() == 1);
  // another scene size of the same window has an upscaler beside the first
  Frame third(k720, k4K);
  CHECK(context.Run(third.stretch) && context.Run(before.stretch) && context.made == 4);
  CHECK(context.upscalers.size() == 2);
  // to native: no upscale, and nothing made
  Frame native(k4K, k4K);
  CHECK(!context.Run(native.stretch) && context.made == 4);

  // the oldest goes first when there are many, and a command that holds one keeps it
  Upscalers<Context::Upscaler> many;
  auto make = [](const Shape &) { return Context::Upscaler{std::make_shared<int>(1)}; };
  auto held = many.For({1, k1080, k4K}, make).scaler;
  for (uint32_t format = 2; format <= many.kMost + 1; format++)
    many.For({format, k1080, k4K}, make);
  CHECK(many.size() == many.kMost && held.use_count() == 1);
  unsigned made = 0;
  auto counted = [&](const Shape &shape) { return made++, make(shape); };
  many.For({2, k1080, k4K}, counted);
  CHECK(!made);
  many.For({1, k1080, k4K}, counted);
  CHECK(made == 1);
  many.Resize(k4K);
  CHECK(many.size() == many.kMost);
  many.Resize(k1440);
  CHECK(!many.size());
}

void
FallsBack() {
  Context context{.supported = false};
  Frame frame(k1080, k4K), smaller(k720, k1440);
  // asked once, not once a frame
  for (unsigned i = 0; i < 100; i++)
    CHECK(!context.Run(frame.stretch));
  CHECK(context.made == 1 && !context.upscaled);
  CHECK(!context.Run(smaller.stretch) && context.made == 2);
  context.supported = true;
  CHECK(!context.Run(smaller.stretch) && context.made == 2);
  CHECK(context.Run(frame.stretch) && context.made == 3);
}

void
KeepsCounts() {
  SwapchainSize size;
  CHECK(!size.Get());
  size.Set({3024, 1964});
  CHECK((size.Get() == Size{3024, 1964}));
  // both halves change together
  std::thread resizes([&] {
    for (uint32_t i = 1; i < 20000; i++)
      size.Set({i, i});
  });
  for (unsigned i = 0; i < 20000; i++) {
    auto now = size.Get();
    CHECK(now.width == now.height || now == (Size{3024, 1964}));
  }
  resizes.join();

  Sightings sightings;
  std::atomic<unsigned> fresh{0}, last{0};
  std::vector<std::thread> threads;
  for (unsigned thread = 0; thread < 4; thread++)
    threads.emplace_back([&] {
      for (uint64_t key = 0; key < 100; key++)
        if (auto seen = sightings.Note(key)) {
          fresh++;
          last += seen == Sightings::kMost;
        }
    });
  for (auto &thread : threads)
    thread.join();
  CHECK(fresh == Sightings::kMost && last == 1 && !sightings.Note(1000) && !sightings.Note(0));
  auto key = [](uint64_t a, std::string_view b) { return Key().Add(a).Add(b).hash(); };
  CHECK(key(1, "yes") == key(1, "yes") && key(1, "yes") != key(2, "yes") && key(1, "yes") != key(1, "no"));

  Counters counters;
  CHECK(counters.Line(Mode::On).empty());
  for (unsigned frame = 0; frame < 4; frame++) {
    counters.Presented();
    counters.Candidate(true);
    counters.Upscaled();
  }
  counters.Candidate(false);
  counters.Candidate(false);
  CHECK(counters.Line(Mode::On) == "SUBSAMPLE mode=1 candidates=1.50 accepted=1.00 upscaled=1.00");
  CHECK(counters.Line(Mode::On).empty());
  counters.Presented();
  CHECK(counters.Line(Mode::Log) == "SUBSAMPLE mode=log candidates=0.00 accepted=0.00 upscaled=0.00");
  counters.Presented();
  CHECK(counters.Line(Mode::Off).empty());
}

} // namespace

int
main() {
  OffUnlessAsked();
  ScansShaders();
  RefusesBrokenShaders();
  JudgesShaders();
  AsksOnceForEachKey();
  MatchesTheTarget();
  MatchesTheScene();
  MatchesTheTexture();
  FindsTheStretch();
  UpscalesTheSceneAlone();
  LeavesNativeAlone();
  FollowsResizes();
  FallsBack();
  KeepsCounts();
  puts("subsample_metalfx_test: ok");
}
