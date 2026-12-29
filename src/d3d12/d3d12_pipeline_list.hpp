#pragma once
#include "sha1/sha1_util.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// d3d12.pipelineList: a file that names pipelines a program will ask for, by what it tells Direct3D 12 and the SHA-1 of
// its shaders, which are found in the program's own files (docs/swtor-arm64/PIPELINE-LIST.md has the format). what is
// here takes bytes from outside, and nothing of Metal, Windows or the device
namespace mullion::pipeline_list {

using Sha256Digest = std::array<uint8_t, 32>;
Sha256Digest Sha256(std::string_view bytes);

constexpr char kMagic[8] = {'D', '3', 'D', '1', '2', 'P', 'L', 'S'};
constexpr uint32_t kFormat = 1;
constexpr size_t kHeaderSize = sizeof(kMagic) + sizeof(kFormat) + sizeof(Sha256Digest);
constexpr uint64_t kMostListBytes = 16 << 20;
constexpr uint64_t kMostModuleBytes = 1 << 30;
constexpr uint32_t kMostModules = 16;
// a pipeline without a pixel shader names this one
constexpr uint32_t kNone = ~0u;

enum class Stage : uint8_t { Vertex = 0, Pixel = 1 };

struct Shader {
  Stage stage;
  Sha1Digest sha1;
  uint32_t size;
  uint32_t module;
};

// D3D12_INPUT_ELEMENT_DESC
struct Element {
  std::string semantic;
  uint32_t index, format, slot, offset, classification, rate;
};

// D3D12_RENDER_TARGET_BLEND_DESC
struct Blend {
  uint8_t enabled, logic, source, destination, operation, source_alpha, destination_alpha, operation_alpha,
      logic_operation, write_mask;
};

struct State {
  Blend blend;
  bool alpha_to_coverage, depth_bounds;
  uint8_t topology;
  uint32_t sample_mask, samples, depth_format;
  std::vector<uint32_t> formats;
};

struct Pipeline {
  uint32_t vertex, pixel, signature, layout, state;
};

struct List {
  Sha256Digest digest;
  std::vector<std::string> modules;
  std::vector<Shader> shaders;
  std::vector<std::string> signatures;
  std::vector<std::vector<Element>> layouts;
  std::vector<State> states;
  // the likely ones first
  std::vector<Pipeline> pipelines;
};

// the list a file holds, or none with what is wrong with it in `error`: every index is then within its table, every
// value one Direct3D has, and every module name ModuleName's
std::optional<List> Parse(std::string_view file, std::string &error);

// what the log says of a list that is not used: its file, not its folder
std::string Refusal(std::string_view path, std::string_view why);

// whether `name` is a file's name and nothing else: no folder, drive, stream or device
bool ModuleName(std::string_view name);

// puts the shaders of the list's module `index` that `module` holds as DXBC containers into `found`, one for each of
// the list's shaders, empty where none is found
void FindShaders(const List &list, uint32_t index, std::string_view module, std::vector<std::string> &found);

// a module's file, as its shaders depend on it: of no size and time when it is not there
struct ModuleFile {
  std::string name;
  uint64_t size = 0;
  int64_t time = 0;
};
ModuleFile FileOf(const std::string &folder, const std::string &name);

// a file's bytes, none when it cannot be read or has more than `most`
std::optional<std::string> ReadFile(const std::string &path, uint64_t most);

// what is known of a list's pipelines in the program's archive: nothing; that a launch made them all and wrote them;
// that a later launch found them all in the files. the last needs no list any more
enum class ListStamp : uint32_t { None, Built, Verified };

// a stamp as it is stored, with the archive files it stands on
std::string StampRecord(ListStamp stamp, uint32_t files);
// the stamp a record holds while the archive has `files` files: with fewer than it stood on, some of its pipelines are
// gone
ListStamp ReadStamp(std::string_view record, uint32_t files);
// what names the stamp: `device` for all that the pipelines are made by, the list and the files its shaders are from
Sha1Digest StampKey(const Sha1Digest &device, const List &list, const std::vector<ModuleFile> &files);

// a launch's work on a list: the pipelines it had to make, those there after it, those not in the archive's files
// before it, and whether the archive's files now hold all that the list has
struct Outcome {
  size_t planned, ready, missed;
  bool written;
};
ListStamp NextStamp(ListStamp stamp, const Outcome &outcome);

} // namespace mullion::pipeline_list
