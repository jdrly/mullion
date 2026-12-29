// contract: a pipeline list (docs/swtor-arm64/PIPELINE-LIST.md) is read whole
// or not at all: every index lies in its table, every module is a plain file
// name of the program's own folder, and its SHA-256 is right. the shaders it
// names are found in a module by their size and SHA-1. a launch that made every
// pipeline and wrote them stamps the list Built, a later one that found them
// all in the files stamps it Verified, and another list, module, device or
// archive starts anew. the lists here are written by this file, from the
// document, and the module's shaders are made up
#include "../../src/d3d12/d3d12_pipeline_list.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace mullion;
using namespace mullion::pipeline_list;

static int wrong = 0;
#define EXPECT(what)                                                           \
  ((what) ? (void)0                                                            \
          : (void)(wrong++,                                                    \
                   std::printf("wrong: line %d: %s\n", __LINE__, #what)))

struct Writer {
  std::string bytes;
  Writer &u8(unsigned v) { return bytes += char(v), *this; }
  Writer &u32(uint32_t v) {
    for (int i = 0; i < 4; i++)
      u8(v >> 8 * i & 0xff);
    return *this;
  }
  Writer &raw(std::string_view v) { return bytes += v, *this; }
};

static std::string Seal(std::string_view body, uint32_t format = 1,
                        std::string_view magic = "D3D12PLS") {
  Writer w;
  w.raw(magic).u32(format);
  auto digest = Sha256(body);
  return w.raw({(const char *)digest.data(), digest.size()}).raw(body).bytes;
}

// a DXBC container as far as the scan reads one: its magic, and its size at
// byte 24
static std::string Container(char fill, uint32_t size) {
  std::string bytes = "DXBC" + std::string(size - 4, fill);
  for (int i = 0; i < 4; i++)
    bytes[24 + i] = char(size >> 8 * i);
  return bytes;
}

static const std::string vertex = Container('v', 96),
                         pixel = Container('p', 64), gone = Container('g', 64);

// what a test changes of the list below
struct Changes {
  std::string module = "Program-1.exe", semantic = "POSITION";
  uint32_t stage = 0, shader_module = 1, shader_size = 96, format = 28,
           blend = 5, topology = 3, samples = 1, targets = 1;
  uint32_t pipeline[5] = {0, 1, 0, 0, 0};
  std::string end;
};

static std::string Body(const Changes &c = {}) {
  Writer w;
  w.u32(2);
  for (auto &name : {std::string("engine.dll"), c.module})
    w.u8(name.size()).raw(name);
  auto sha1 = [](const std::string &code) {
    auto digest = Sha1HashState::compute(code.data(), code.size());
    return std::string((const char *)digest.data, sizeof(digest.data));
  };
  w.u32(3);
  w.u8(c.stage).raw(sha1(vertex)).u32(c.shader_size).u32(c.shader_module);
  w.u8(1).raw(sha1(pixel)).u32(64).u32(0);
  w.u8(1).raw(sha1(gone)).u32(64).u32(0);
  w.u32(1).u32(5).raw("blob!");
  w.u32(2)
      .u32(1)
      .u8(c.semantic.size())
      .raw(c.semantic)
      .u32(2)
      .u32(6)
      .u32(3)
      .u32(12)
      .u32(1)
      .u32(4);
  w.u32(0);
  w.u32(1);
  for (unsigned v :
       {1u, 0u, c.blend, 6u, 1u, 2u, 1u, 1u, 4u,
        7u}) // the blend, in D3D12_RENDER_TARGET_BLEND_DESC's order
    w.u8(v);
  w.u8(1).u8(1).u8(c.topology).u32(0xff).u32(c.samples).u32(20).u32(c.targets);
  for (uint32_t i = 0; i < c.targets; i++)
    w.u32(c.format);
  w.u32(2);
  for (auto v : c.pipeline)
    w.u32(v);
  w.u32(0).u32(~0u).u32(0).u32(1).u32(0);
  return w.raw(c.end).bytes;
}

static bool Reads(const Changes &c) {
  std::string error;
  bool read = Parse(Seal(Body(c)), error).has_value();
  if (read != error.empty())
    wrong++, printf("wrong: a refusal says why, and nothing else does (%s)\n",
                    error.c_str());
  return read;
}

static void Digests() {
  auto hex = [](std::string_view bytes) {
    std::string text;
    char two[3];
    for (auto b : Sha256(bytes))
      snprintf(two, sizeof(two), "%02x", b), text += two;
    return text;
  };
  // FIPS 180-2 appendix B's messages, and the empty one
  EXPECT(hex("") ==
         "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT(hex("abc") ==
         "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT(hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  EXPECT(hex(std::string(1000000, 'a')) ==
         "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

static void Reading() {
  std::string error;
  auto file = Seal(Body());
  auto list = Parse(file, error);
  EXPECT(list && error.empty());
  if (!list)
    return;
  EXPECT(list->digest == Sha256(Body()));
  EXPECT((list->modules ==
          std::vector<std::string>{"engine.dll", "Program-1.exe"}));
  EXPECT(list->shaders.size() == 3 && list->shaders[0].stage == Stage::Vertex &&
         list->shaders[0].size == 96 && list->shaders[0].module == 1 &&
         list->shaders[1].stage == Stage::Pixel &&
         list->shaders[1].module == 0);
  EXPECT(list->signatures == std::vector<std::string>{"blob!"});
  EXPECT(list->layouts.size() == 2 && list->layouts[0].size() == 1 &&
         list->layouts[1].empty());
  auto &e = list->layouts[0][0];
  EXPECT(e.semantic == "POSITION" && e.index == 2 && e.format == 6 &&
         e.slot == 3 && e.offset == 12 && e.classification == 1 && e.rate == 4);
  auto &s = list->states.at(0);
  EXPECT(s.blend.enabled == 1 && s.blend.logic == 0 && s.blend.source == 5 &&
         s.blend.destination == 6 && s.blend.operation == 1 &&
         s.blend.source_alpha == 2 && s.blend.destination_alpha == 1 &&
         s.blend.operation_alpha == 1 && s.blend.logic_operation == 4 &&
         s.blend.write_mask == 7);
  EXPECT(s.alpha_to_coverage && s.depth_bounds && s.topology == 3 &&
         s.sample_mask == 0xff && s.samples == 1 && s.depth_format == 20 &&
         s.formats == std::vector<uint32_t>{28});
  EXPECT(list->pipelines.size() == 2 && list->pipelines[0].vertex == 0 &&
         list->pipelines[0].pixel == 1 && list->pipelines[1].pixel == kNone &&
         list->pipelines[1].layout == 1);

  // not a list, another format, and damage: one bit anywhere, or an end cut off
  EXPECT(!Parse("", error) && !Parse(Seal(Body(), 1, "D3D12PLX"), error) &&
         !Parse(Seal(Body(), 2), error));
  for (size_t i = 0; i < file.size(); i++) {
    auto damaged = file;
    damaged[i] ^= 1;
    EXPECT(!Parse(damaged, error));
    EXPECT(!Parse(std::string_view(file).substr(0, i), error));
  }
  // a body that ends early with a digest that is right
  auto body = Body();
  for (size_t i = 0; i < body.size(); i++)
    EXPECT(!Parse(Seal(std::string_view(body).substr(0, i)), error));
  // counts no file could hold
  EXPECT(!Parse(Seal(std::string(4, '\xff')), error));
  EXPECT(!Parse(Seal(std::string(4, '\0') + std::string(4, '\xff')), error));

  EXPECT(Reads({}));
  EXPECT(!Reads({.end = "x"}));
  EXPECT(!Reads({.semantic = ""}) && !Reads({.semantic = "A B"}) &&
         !Reads({.semantic = std::string("A\0B", 3)}));
  EXPECT(!Reads({.semantic = std::string(65, 'A')}));
  EXPECT(!Reads({.stage = 1}) && !Reads({.stage = 2}) &&
         !Reads({.shader_module = 2}) && !Reads({.shader_size = 31}));
  EXPECT(!Reads({.format = 192}) && !Reads({.blend = 22}) &&
         !Reads({.blend = 0}));
  EXPECT(!Reads({.topology = 0}) && !Reads({.topology = 4}) &&
         !Reads({.samples = 0}) && !Reads({.samples = 33}));
  EXPECT(Reads({.targets = 8}) && !Reads({.targets = 9}));
  EXPECT(!Reads({.pipeline = {3, 1, 0, 0, 0}}) &&
         !Reads({.pipeline = {0, 3, 0, 0, 0}}));
  EXPECT(!Reads({.pipeline = {1, 1, 0, 0, 0}}) &&
         !Reads({.pipeline = {0, 0, 0, 0, 0}}));
  EXPECT(!Reads({.pipeline = {0, 1, 1, 0, 0}}) &&
         !Reads({.pipeline = {0, 1, 0, 2, 0}}));
  EXPECT(!Reads({.pipeline = {0, 1, 0, 0, 1}}));
}

static void Modules() {
  for (auto name : {"a", "game.exe", "Render_64-1.dll", "Two Words.exe",
                    "console.dll", "com.dll", "COM10.dll"})
    EXPECT(ModuleName(name) && Reads({.module = name}));
  for (std::string_view name :
       {"",          ".",       "..",          "../a.exe",
        "..\\a.exe", "/a.exe",  "\\a.exe",     "a/b.exe",
        "a\\b.exe",  "C:a.exe", "C:\\a.exe",   "a.exe:stream",
        ".hidden",   " a",      "a.exe.",      "a.exe ",
        ".. ",       "NUL",     "nul.dll",     "Con.exe",
        "aux",       "COM1",    "lpt9.dll",    "con .dll",
        "a\nb",      "a*",      "\xc3\xa9.exe"})
    EXPECT(!ModuleName(name) && !Reads({.module = std::string(name)}));
  EXPECT(!ModuleName(std::string_view("a\0.exe", 6)) &&
         !ModuleName(std::string(129, 'a')));
}

static void Shaders() {
  std::string error;
  auto list = *Parse(Seal(Body()), error);
  std::vector<std::string> found;
  // what is no container, one of another size, one of the right size and other
  // bytes, the shader, and one cut off by the end. the first pixel shader's
  // bytes hold no second one
  std::string noise = "DXBCDXBC" + Container('x', 80) + Container('q', 64);
  FindShaders(list, 0, noise + pixel + vertex + pixel + gone.substr(0, 63),
              found);
  EXPECT(found.size() == 3 && found[0].empty() && found[1] == pixel &&
         found[2].empty());
  // cut off by the module's end, past which nothing may be read
  std::vector<char> cut(gone.begin(), gone.begin() + 40);
  FindShaders(list, 0, {cut.data(), cut.size()}, found);
  EXPECT(found[2].empty());
  // the vertex shader is the other module's, at an odd place
  FindShaders(list, 1, "x" + vertex, found);
  EXPECT(found[0] == vertex && found[1] == pixel);
  // a container whose size runs past the end, a size below its header, and an
  // empty module
  auto long_one = pixel;
  long_one[27] = '\x7f';
  auto short_one = pixel;
  short_one[24] = 8;
  found.clear();
  FindShaders(list, 0, "DXBC", found);
  FindShaders(list, 0, "", found);
  FindShaders(list, 0, long_one + short_one, found);
  EXPECT(found == std::vector<std::string>(3));
  // shaders the list names twice are both found
  list.shaders.push_back(list.shaders[1]);
  found.clear();
  FindShaders(list, 0, pixel, found);
  EXPECT(found.size() == 4 && found[1] == pixel && found[3] == pixel);
}

static void Stamps() {
  using enum ListStamp;
  // the pipelines planned, those ready, those that missed, and whether the
  // archive's files hold them
  EXPECT(NextStamp(None, {9, 9, 9, true}) == Built);
  EXPECT(NextStamp(None, {9, 9, 0, true}) == Built);
  EXPECT(NextStamp(None, {9, 8, 9, true}) == None);
  EXPECT(NextStamp(None, {9, 9, 9, false}) == None);
  EXPECT(NextStamp(Built, {9, 9, 0, true}) == Verified);
  EXPECT(NextStamp(Built, {9, 9, 1, true}) == Built);
  // a module that could not be read has pipelines that were not looked for
  EXPECT(NextStamp(Built, {9, 9, 0, false}) == Built);
  EXPECT(NextStamp(Built, {0, 0, 0, false}) == Built);
  EXPECT(NextStamp(Built, {9, 8, 0, true}) == Built);

  EXPECT(ReadStamp(StampRecord(Built, 3), 3) == Built &&
         ReadStamp(StampRecord(Verified, 3), 5) == Verified);
  // a file of the archive is gone, or damaged
  EXPECT(ReadStamp(StampRecord(Verified, 3), 2) == None);
  auto record = StampRecord(Built, 3);
  EXPECT(ReadStamp("", 9) == None && ReadStamp(record.substr(1), 9) == None &&
         ReadStamp(record + "x", 9) == None);
  record[0] ^= 1;
  EXPECT(ReadStamp(record, 9) == None);
  record = StampRecord(ListStamp(3), 0);
  EXPECT(ReadStamp(record, 9) == None);

  // the files a stamp stands on
  char name[] = "/tmp/pipeline-list-XXXXXX";
  if (!mkdtemp(name))
    std::exit(1);
  std::filesystem::path folder(name);
  auto put = [&](const char *file, std::string_view bytes) {
    std::ofstream(folder / file, std::ios::binary) << bytes;
  };
  put("engine.dll", pixel);
  put("Program-1.exe", vertex);
  std::string error;
  auto list = *Parse(Seal(Body()), error),
       other = *Parse(Seal(Body({.format = 29})), error);
  Sha1Digest device{{1}}, another{{2}};
  auto key = [&](const Sha1Digest &device, const List &list) {
    std::vector<ModuleFile> files;
    for (auto &module : list.modules)
      files.push_back(FileOf(folder.string() + "/", module));
    return StampKey(device, list, files);
  };
  auto first = key(device, list);
  EXPECT(key(device, list) == first && key(another, list) != first &&
         key(device, other) != first);
  auto time = std::filesystem::last_write_time(folder / "engine.dll");
  std::filesystem::last_write_time(folder / "engine.dll",
                                   time + std::chrono::seconds(1));
  EXPECT(key(device, list) != first);
  std::filesystem::last_write_time(folder / "engine.dll", time);
  EXPECT(key(device, list) == first);
  put("engine.dll", pixel + "x");
  std::filesystem::last_write_time(folder / "engine.dll", time);
  EXPECT(key(device, list) != first);
  std::filesystem::remove(folder / "engine.dll");
  auto absent = FileOf(folder.string() + "/", "engine.dll");
  EXPECT(absent.name == "engine.dll" && !absent.size && !absent.time &&
         key(device, list) != first);

  auto path = (folder / "Program-1.exe").string();
  EXPECT(ReadFile(path, 96) == vertex && !ReadFile(path, 95) &&
         !ReadFile((folder / "none").string(), 1));
  put("empty", "");
  EXPECT(ReadFile((folder / "empty").string(), 0) == "");
  std::filesystem::remove_all(folder);
}

// the log of a list that is not used names its file and the reason, no folder
static void Refusals() {
  EXPECT(Refusal(R"(Z:\Users\alice\Application Support\seed.bin)",
                 "it can't be read") ==
         "d3d12.pipelineList: <redacted>/seed.bin is not used: it can't be "
         "read");
}

int main() {
  Refusals();
  Digests();
  Reading();
  Modules();
  Shaders();
  Stamps();
  return wrong != 0;
}
