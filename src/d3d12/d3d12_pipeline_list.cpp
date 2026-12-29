#include "d3d12_pipeline_list.hpp"
#include "util_string.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_map>

namespace mullion::pipeline_list {

Sha256Digest
Sha256(std::string_view bytes) {
  // FIPS 180-4, 4.2.2 and 5.3.3
  static constexpr uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  };
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto block = [&](const uint8_t *data) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
      w[i] = uint32_t(data[4 * i]) << 24 | data[4 * i + 1] << 16 | data[4 * i + 2] << 8 | data[4 * i + 3];
    for (int i = 16; i < 64; i++)
      w[i] = w[i - 16] + w[i - 7] + (std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ w[i - 15] >> 3) +
             (std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ w[i - 2] >> 10);
    auto [a, b, c, d, e, f, g, last] = std::to_array(h);
    for (int i = 0; i < 64; i++) {
      uint32_t t1 = last + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      uint32_t t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      last = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += last;
  };
  auto data = reinterpret_cast<const uint8_t *>(bytes.data());
  size_t whole = bytes.size() / 64 * 64, left = bytes.size() - whole;
  for (size_t i = 0; i < whole; i += 64)
    block(data + i);
  uint8_t tail[128] = {};
  std::copy_n(data + whole, left, tail);
  tail[left] = 0x80;
  size_t end = left < 56 ? 64 : 128;
  for (int i = 0; i < 8; i++)
    tail[end - 1 - i] = uint8_t(uint64_t(bytes.size()) * 8 >> 8 * i);
  for (size_t i = 0; i < end; i += 64)
    block(tail + i);
  Sha256Digest digest;
  for (size_t i = 0; i < digest.size(); i++)
    digest[i] = uint8_t(h[i / 4] >> (24 - 8 * (i % 4)));
  return digest;
}

namespace {

constexpr size_t kContainerHeader = 32;
constexpr size_t kContainerSizeAt = 24;

uint32_t
Word(std::string_view bytes, size_t at) {
  uint32_t value = 0;
  for (int i = 0; i < 4; i++)
    value |= uint32_t(uint8_t(bytes[at + i])) << 8 * i;
  return value;
}

// what is read past the end, or fails a check, leaves `ok` false and reads as zero from then on
struct Reader {
  std::string_view left;
  bool ok = true;

  std::string_view
  take(size_t size) {
    if (!ok || left.size() < size) {
      ok = false;
      return {};
    }
    auto taken = left.substr(0, size);
    left.remove_prefix(size);
    return taken;
  }
  uint8_t
  byte(uint8_t most = 0xff) {
    auto taken = take(1);
    uint8_t value = ok ? uint8_t(taken[0]) : 0;
    return check(value <= most) ? value : 0;
  }
  uint32_t
  word(uint32_t most = ~0u) {
    auto taken = take(4);
    uint32_t value = ok ? Word(taken, 0) : 0;
    return check(value <= most) ? value : 0;
  }
  // an entry of a table of `count`
  uint32_t
  index(size_t count) {
    auto value = word();
    return check(value < count) ? value : 0;
  }
  bool
  check(bool holds) {
    return ok = ok && holds;
  }
};

// the last of Direct3D 12's enums (d3d12.h, dxgiformat.h)
constexpr uint8_t kLastBlend = 21;           // D3D12_BLEND_INV_ALPHA_FACTOR
constexpr uint8_t kLastBlendOperation = 5;   // D3D12_BLEND_OP_MAX
constexpr uint8_t kLastLogicOperation = 15;  // D3D12_LOGIC_OP_OR_INVERTED
constexpr uint32_t kLastFormat = 191;        // DXGI_FORMAT_A4B4G4R4_UNORM
constexpr uint8_t kPoint = 1, kTriangle = 3; // D3D12_PRIMITIVE_TOPOLOGY_TYPE
constexpr uint32_t kMostTargets = 8, kMostSamples = 32, kMostElements = 32, kMostSemantic = 64;
constexpr uint32_t kMostSignature = 64 << 10;

Shader
ReadShader(Reader &r, size_t modules) {
  Shader shader{};
  shader.stage = Stage(r.byte(uint8_t(Stage::Pixel)));
  if (auto sha1 = r.take(sizeof(Sha1Digest)); r.ok)
    memcpy(shader.sha1.data, sha1.data(), sha1.size());
  shader.size = r.word();
  r.check(shader.size >= kContainerHeader);
  shader.module = r.index(modules);
  return shader;
}

std::vector<Element>
ReadLayout(Reader &r) {
  std::vector<Element> layout;
  for (auto left = r.word(kMostElements); left && r.ok; left--) {
    Element element{};
    element.semantic = r.take(r.byte(kMostSemantic));
    r.check(!element.semantic.empty() && std::ranges::all_of(element.semantic, [](char c) {
      return c > ' ' && c <= '~';
    }));
    element.index = r.word();
    element.format = r.word(kLastFormat);
    element.slot = r.word(kMostElements - 1);
    element.offset = r.word();
    element.classification = r.word(1);
    element.rate = r.word();
    layout.push_back(std::move(element));
  }
  return layout;
}

State
ReadState(Reader &r) {
  State state{};
  auto &blend = state.blend;
  blend.enabled = r.byte(1);
  blend.logic = r.byte(1);
  for (auto [source, destination, operation] :
       {std::tuple(&blend.source, &blend.destination, &blend.operation),
        std::tuple(&blend.source_alpha, &blend.destination_alpha, &blend.operation_alpha)}) {
    *source = r.byte(kLastBlend);
    *destination = r.byte(kLastBlend);
    *operation = r.byte(kLastBlendOperation);
    r.check(!blend.enabled || (*source && *destination && *operation));
  }
  blend.logic_operation = r.byte(kLastLogicOperation);
  blend.write_mask = r.byte(0xf);
  state.alpha_to_coverage = r.byte(1);
  state.depth_bounds = r.byte(1);
  state.topology = r.byte(kTriangle);
  r.check(state.topology >= kPoint);
  state.sample_mask = r.word();
  state.samples = r.word(kMostSamples);
  r.check(state.samples);
  state.depth_format = r.word(kLastFormat);
  for (auto left = r.word(kMostTargets); left && r.ok; left--)
    state.formats.push_back(r.word(kLastFormat));
  return state;
}

} // namespace

std::string
Refusal(std::string_view path, std::string_view why) {
  return str::format("d3d12.pipelineList: ", str::redactPath(path), " is not used: ", why);
}

bool
ModuleName(std::string_view name) {
  if (name.empty() || name.size() > 128 || name.front() == '.' || name.front() == ' ')
    return false;
  if (!std::ranges::all_of(name, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' ||
               c == '-' || c == ' ';
      }))
    return false;
  // Windows drops these from a name's end
  if (name.back() == '.' || name.back() == ' ')
    return false;
  std::string stem(name.substr(0, name.find('.')));
  while (stem.ends_with(' '))
    stem.pop_back();
  for (auto &c : stem)
    c = c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
  if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL")
    return false;
  return !(
      stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && stem[3] >= '0' && stem[3] <= '9'
  );
}

std::optional<List>
Parse(std::string_view file, std::string &error) {
  if (file.size() < kHeaderSize || memcmp(file.data(), kMagic, sizeof(kMagic))) {
    error = "it is not a pipeline list";
    return {};
  }
  if (auto format = Word(file, sizeof(kMagic)); format != kFormat) {
    error = str::format("it has format ", format, ", and this build reads ", kFormat);
    return {};
  }
  auto body = file.substr(kHeaderSize);
  List list;
  list.digest = Sha256(body);
  if (memcmp(list.digest.data(), file.data() + kHeaderSize - list.digest.size(), list.digest.size())) {
    error = "its SHA-256 is not the one it names: it is cut short or damaged";
    return {};
  }
  Reader r{body};
  auto table = [&](auto &entries, uint32_t most, auto &&read) {
    for (auto left = r.word(most); left && r.ok; left--)
      entries.push_back(read());
  };
  table(list.modules, kMostModules, [&] {
    std::string name(r.take(r.byte()));
    r.check(ModuleName(name));
    return name;
  });
  if (!r.ok) {
    error = "a module is not named by a plain file name";
    return {};
  }
  table(list.shaders, ~0u, [&] { return ReadShader(r, list.modules.size()); });
  table(list.signatures, ~0u, [&] { return std::string(r.take(r.word(kMostSignature))); });
  table(list.layouts, ~0u, [&] { return ReadLayout(r); });
  table(list.states, ~0u, [&] { return ReadState(r); });
  table(list.pipelines, ~0u, [&] {
    Pipeline pipeline{};
    pipeline.vertex = r.index(list.shaders.size());
    r.check(r.ok && list.shaders[pipeline.vertex].stage == Stage::Vertex);
    pipeline.pixel = r.word();
    if (pipeline.pixel != kNone)
      r.check(pipeline.pixel < list.shaders.size() && list.shaders[pipeline.pixel].stage == Stage::Pixel);
    pipeline.signature = r.index(list.signatures.size());
    pipeline.layout = r.index(list.layouts.size());
    pipeline.state = r.index(list.states.size());
    return pipeline;
  });
  if (!r.check(r.left.empty())) {
    error = "its tables don't hold together";
    return {};
  }
  return list;
}

void
FindShaders(const List &list, uint32_t index, std::string_view module, std::vector<std::string> &found) {
  found.resize(list.shaders.size());
  std::unordered_multimap<uint32_t, size_t> wanted;
  for (size_t i = 0; i < list.shaders.size(); i++)
    if (list.shaders[i].module == index)
      wanted.emplace(list.shaders[i].size, i);
  for (size_t at = 0; !wanted.empty() && (at = module.find("DXBC", at)) != module.npos;) {
    auto left = module.substr(at);
    at += 4;
    if (left.size() < kContainerHeader)
      return;
    auto size = Word(left, kContainerSizeAt);
    if (size > left.size() || !wanted.contains(size))
      continue;
    auto sha1 = Sha1HashState::compute(left.data(), size);
    auto [first, last] = wanted.equal_range(size);
    bool taken = false;
    for (auto entry = first; entry != last;)
      if (list.shaders[entry->second].sha1 == sha1) {
        found[entry->second] = left.substr(0, size);
        entry = wanted.erase(entry);
        taken = true;
      } else {
        ++entry;
      }
    if (taken)
      at += size - 4;
  }
}

ModuleFile
FileOf(const std::string &folder, const std::string &name) {
  std::filesystem::path path(str::topath((folder + name).c_str()));
  std::error_code no_size, no_time;
  auto size = std::filesystem::file_size(path, no_size);
  auto time = std::filesystem::last_write_time(path, no_time);
  if (no_size || no_time)
    return {name};
  return {name, size, int64_t(time.time_since_epoch().count())};
}

std::optional<std::string>
ReadFile(const std::string &path, uint64_t most) {
  std::ifstream file(std::filesystem::path(str::topath(path.c_str())), std::ios::binary | std::ios::ate);
  if (!file)
    return {};
  auto size = std::streamoff(file.tellg());
  if (size < 0 || uint64_t(size) > most)
    return {};
  std::string bytes(size_t(size), '\0');
  file.seekg(0);
  if (!file.read(bytes.data(), size))
    return {};
  return bytes;
}

namespace {
constexpr char kStampMagic[8] = {'P', 'S', 'O', 'S', 'T', 'A', 'M', 'P'};
struct StoredStamp {
  char magic[8];
  uint32_t stamp;
  uint32_t files;
};
} // namespace

std::string
StampRecord(ListStamp stamp, uint32_t files) {
  StoredStamp stored{{}, uint32_t(stamp), files};
  memcpy(stored.magic, kStampMagic, sizeof(kStampMagic));
  return {reinterpret_cast<const char *>(&stored), sizeof(stored)};
}

ListStamp
ReadStamp(std::string_view record, uint32_t files) {
  StoredStamp stored;
  if (record.size() != sizeof(stored))
    return ListStamp::None;
  memcpy(&stored, record.data(), sizeof(stored));
  if (memcmp(stored.magic, kStampMagic, sizeof(kStampMagic)) || stored.stamp > uint32_t(ListStamp::Verified) ||
      stored.files > files)
    return ListStamp::None;
  return ListStamp(stored.stamp);
}

Sha1Digest
StampKey(const Sha1Digest &device, const List &list, const std::vector<ModuleFile> &files) {
  Sha1HashState h;
  h.update(kStampMagic);
  h.update(device);
  h.update(list.digest);
  for (auto &[name, size, time] : files) {
    h.update(uint64_t(name.size()));
    h.update(name.data(), name.size());
    h.update(size);
    h.update(time);
  }
  return h.final();
}

ListStamp
NextStamp(ListStamp stamp, const Outcome &outcome) {
  if (outcome.ready < outcome.planned)
    return stamp;
  switch (stamp) {
  case ListStamp::None:
    return outcome.written ? ListStamp::Built : ListStamp::None;
  case ListStamp::Built:
    return outcome.missed || !outcome.written ? ListStamp::Built : ListStamp::Verified;
  case ListStamp::Verified:
    break;
  }
  return stamp;
}

} // namespace mullion::pipeline_list
