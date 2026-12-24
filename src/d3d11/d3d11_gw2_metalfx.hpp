#pragma once

#include "sha1/sha1_util.hpp"
#include "util_env.hpp"
#include "winemetal.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// MULLION_SUBSAMPLE_METALFX: MetalFX for GW2's Render Sampling: Subsample, after my DXMT fork's. the game then renders
// its 3D scene smaller than the back buffer, stretches it with one full-screen draw over a target of the back buffer's
// size and draws its UI on top at full size. the contexts find that one draw and have it sample a MetalFX upscale of
// the scene instead of the scene: the game's pixel shader still runs, and the UI is never touched. a draw that isn't
// clearly the stretch runs as it would without the switch. what needs neither Direct3D nor Metal is here, so tests/gw2
// builds it alone
namespace mullion::subsample {

// log: the draws that could be the stretch are logged, and nothing else changes
enum class Mode : uint8_t { Off, Log, On };

struct Settings {
  Mode mode = Mode::Off;
  // MULLION_SUBSAMPLE_METALFX_PS: what the SHA-1 of the stretch's pixel shader begins with, in lower-case hex. empty
  // takes any
  std::string pin;
  // MULLION_SUBSAMPLE_METALFX was something else than a mode, which is off
  bool unknown = false;

  static Settings
  Parse(std::string_view mode, std::string_view pin) {
    Settings parsed;
    parsed.mode = mode == "1" ? Mode::On : mode == "log" ? Mode::Log : Mode::Off;
    parsed.unknown = parsed.mode == Mode::Off && !mode.empty() && mode != "0";
    parsed.pin = pin;
    for (char &c : parsed.pin)
      c = c >= 'A' && c <= 'F' ? c - 'A' + 'a' : c;
    return parsed;
  }
};

// read once
inline const Settings &
settings() {
  static const Settings parsed =
      Settings::Parse(env::getEnvVar("MULLION_SUBSAMPLE_METALFX"), env::getEnvVar("MULLION_SUBSAMPLE_METALFX_PS"));
  return parsed;
}

inline bool
Enabled() {
  return settings().mode != Mode::Off;
}

struct Size {
  uint32_t width = 0, height = 0;
  bool operator==(const Size &) const = default;
  explicit operator bool() const {
    return width && height;
  }
};

// why a draw isn't the stretch, by the names the log has for it
enum class Refusal : uint8_t {
  None, Targets, Swapchain, Viewport, TargetSamples, Blend, Pin, Unparsed, Load, Sources, FullSize, Ratio, View, Mips,
  Samples, Format, Usage, MetalFX,
};

inline const char *
NameOf(Refusal refusal) {
  switch (refusal) {
  case Refusal::None: return "";
  case Refusal::Targets: return "rtvs";
  case Refusal::Swapchain: return "swapchain";
  case Refusal::Viewport: return "viewport";
  case Refusal::TargetSamples: return "rtv_msaa";
  case Refusal::Blend: return "blend";
  case Refusal::Pin: return "pin";
  case Refusal::Unparsed: return "ps_unparsed";
  case Refusal::Load: return "ps_load";
  case Refusal::Sources: return "srvs";
  case Refusal::FullSize: return "fullsize";
  case Refusal::Ratio: return "ratio";
  case Refusal::View: return "view";
  case Refusal::Mips: return "mips";
  case Refusal::Samples: return "msaa";
  case Refusal::Format: return "format";
  case Refusal::Usage: return "usage";
  case Refusal::MetalFX: return "metalfx";
  }
  return "";
}

// the instructions of a pixel shader's DXBC that say whether it can read an upscaled texture
struct Counts {
  bool parsed = false;
  // sample* and gather4*, which take normalized coordinates and so read the same place of a larger texture
  uint32_t sample = 0;
  // ld and ld_ms, which take texel coordinates and would read another place
  uint32_t load = 0;
  uint32_t resinfo = 0;
  // declarations included
  uint32_t total = 0;
};

// D3D10_SB_OPCODE_TYPE's
enum Opcode : uint32_t {
  kLd = 45, kLdMs = 46, kCustomData = 53, kResinfo = 61, kSample = 69, kSampleB = 74, kGather4 = 109, kGather4C = 126,
  kGather4PoC = 128, kGather4Feedback = 219, kGather4PoCFeedback = 222, kLdFeedback = 223, kLdMsFeedback = 224,
  kSampleLFeedback = 228, kSampleCLzFeedback = 229, kSampleClampFeedback = 230, kSampleCClampFeedback = 233,
};

// bytecode that isn't whole comes back unparsed
inline Counts
ScanShader(const void *bytecode, size_t length) {
  auto bytes = static_cast<const uint8_t *>(bytecode);
  auto word = [&](uint64_t offset) {
    uint32_t value;
    std::memcpy(&value, bytes + offset, sizeof(value));
    return value;
  };
  // the header: "DXBC", the checksum, 1, the container's size and how many chunks it has, then their offsets
  constexpr uint64_t kHeader = 32;
  if (!bytes || length < kHeader || std::memcmp(bytes, "DXBC", 4))
    return {};
  const uint32_t chunks = word(28);
  if (kHeader + uint64_t(chunks) * 4 > length)
    return {};
  for (uint32_t i = 0; i < chunks; i++) {
    const uint64_t chunk = word(kHeader + uint64_t(i) * 4);
    if (chunk + 8 > length)
      return {};
    if (std::memcmp(bytes + chunk, "SHDR", 4) && std::memcmp(bytes + chunk, "SHEX", 4))
      continue;
    const uint32_t size = word(chunk + 4);
    const uint64_t code = chunk + 8;
    if (code + size > length || size < 8)
      return {};
    // the program's version, its length in dwords, then the instructions
    const uint32_t dwords = word(code + 4);
    if (dwords > size / 4)
      return {};
    Counts counts;
    for (uint64_t at = 2; at < dwords;) {
      const uint32_t token = word(code + at * 4), opcode = token & 0x7ff;
      uint32_t instruction = token >> 24 & 0x7f;
      if (opcode == kCustomData)
        instruction = at + 1 < dwords ? word(code + (at + 1) * 4) : 0;
      if (!instruction || instruction > dwords - at)
        return {};
      counts.total++;
      counts.load += opcode == kLd || opcode == kLdMs || opcode == kLdFeedback || opcode == kLdMsFeedback;
      counts.resinfo += opcode == kResinfo;
      counts.sample += (opcode >= kSample && opcode <= kSampleB) || opcode == kGather4 ||
                       (opcode >= kGather4C && opcode <= kGather4PoC) ||
                       (opcode >= kGather4Feedback && opcode <= kGather4PoCFeedback) || opcode == kSampleLFeedback ||
                       opcode == kSampleCLzFeedback ||
                       (opcode >= kSampleClampFeedback && opcode <= kSampleCClampFeedback);
      at += instruction;
    }
    counts.parsed = true;
    return counts;
  }
  return {};
}

struct PixelShader {
  Counts counts;
  Refusal refusal = Refusal::Unparsed;
};

inline PixelShader
JudgeShader(const Counts &counts, const Sha1Digest &sha1, std::string_view pin) {
  if (!pin.empty() && !sha1.string().starts_with(pin))
    return {counts, Refusal::Pin};
  return {counts, !counts.parsed ? Refusal::Unparsed : counts.load ? Refusal::Load : Refusal::None};
}

// the pixel shaders the process has made while the switch is on, on whatever thread
class ShaderTable {
public:
  void
  Note(const Sha1Digest &sha1, const void *bytecode, size_t length) {
    {
      std::lock_guard lock(mutex_);
      if (counts_.contains(sha1))
        return;
    }
    auto counts = ScanShader(bytecode, length);
    std::lock_guard lock(mutex_);
    counts_.emplace(sha1, counts);
  }

  Counts
  Find(const Sha1Digest &sha1) const {
    std::lock_guard lock(mutex_);
    auto found = counts_.find(sha1);
    return found == counts_.end() ? Counts{} : found->second;
  }

private:
  mutable std::mutex mutex_;
  std::unordered_map<Sha1Digest, Counts> counts_;
};
inline ShaderTable shaders;

// a context's own answers for the last values of something its device keeps for as long as it lives, by address: no
// lock and no allocation for one it was asked before
template <typename Value, size_t Slots> class Memo {
  static_assert(std::has_single_bit(Slots));

public:
  template <typename Make>
  const Value &
  Get(const void *key, Make &&make) {
    auto &slot = slots_[(uint64_t(uintptr_t(key)) * 0x9e3779b97f4a7c15ull >> 32) & (Slots - 1)];
    if (slot.key != key || !key) {
      slot.value = make();
      slot.key = key;
    }
    return slot.value;
  }

private:
  struct Slot {
    const void *key = nullptr;
    Value value{};
  };
  std::array<Slot, Slots> slots_{};
};

// a triangle or two, once: anything larger is let go without another look
constexpr uint32_t kStretchVertices = 6;

constexpr bool
MayStretch(Mode mode, uint32_t vertices, uint32_t instances) {
  return mode != Mode::Off && vertices <= kStretchVertices && instances == 1;
}

struct Target {
  unsigned targets = 0;
  Size size, swapchain;
  uint32_t samples = 1;
  unsigned viewports = 0;
  float x = 0, y = 0, width = 0, height = 0;
};

inline Refusal
CheckTarget(const Target &target) {
  if (target.targets != 1)
    return Refusal::Targets;
  if (!target.size || target.size != target.swapchain)
    return Refusal::Swapchain;
  if (target.viewports < 1 || target.x != 0 || target.y != 0 || target.width != float(target.size.width) ||
      target.height != float(target.size.height))
    return Refusal::Viewport;
  return target.samples > 1 ? Refusal::TargetSamples : Refusal::None;
}

// the scene is at least 1.25 and at most 4 times smaller than the target, alike on both axes. one more than 8 times
// smaller is an icon or a lookup table, and no candidate
constexpr uint32_t kLeastRatioNumerator = 5, kLeastRatioDenominator = 4;
constexpr double kMostRatio = 4, kRatioTolerance = 0.02;
constexpr uint32_t kCandidateRatio = 8;

// the textures a draw's pixel shader declares and has bound
struct Sources {
  // the first that could be the scene, or -1
  int slot = -1;
  Size size;
  // how many are smaller than the target by the least ratio, and how many cover it
  uint32_t smaller = 0, full = 0;
};

// `size_of` gives the size of a slot's 2D texture, or 0 for anything else. `low` and `high` are t0 to t63 and t64 to
// t127
template <typename SizeOf>
Sources
ScanSources(uint64_t low, uint64_t high, Size target, SizeOf &&size_of) {
  Sources sources;
  auto smaller = [](uint32_t source, uint32_t target) {
    return uint64_t(source) * kLeastRatioNumerator <= uint64_t(target) * kLeastRatioDenominator;
  };
  for (unsigned base = 0; base < 128; base += 64)
    for (uint64_t mask = base ? high : low; mask; mask &= mask - 1) {
      const unsigned slot = base + std::countr_zero(mask);
      const Size size = size_of(slot);
      if (!size)
        continue;
      if (size.width >= target.width && size.height >= target.height) {
        sources.full++;
      } else if (smaller(size.width, target.width) && smaller(size.height, target.height)) {
        sources.smaller++;
        if (sources.slot < 0 && uint64_t(size.width) * kCandidateRatio >= target.width &&
            uint64_t(size.height) * kCandidateRatio >= target.height) {
          sources.slot = int(slot);
          sources.size = size;
        }
      }
    }
  return sources;
}

inline Refusal
CheckSources(const Sources &sources, Size target) {
  // two small textures: nothing says which is the scene
  if (sources.smaller != 1)
    return Refusal::Sources;
  // a composite with an image of the target's size, as bloom is added
  if (sources.full)
    return Refusal::FullSize;
  const double x = double(target.width) / sources.size.width, y = double(target.height) / sources.size.height;
  if (x > kMostRatio || y > kMostRatio || std::abs(x - y) > kRatioTolerance * x)
    return Refusal::Ratio;
  return Refusal::None;
}

enum class Processing : uint8_t { None, Perceptual, Hdr };

// how MetalFX reads a color format. those not here it isn't asked for: it ends the process over some it can't take,
// and over an sRGB format read as anything but perceptual. one with a swizzle of Mullion's (BGRX) would lose it
inline Processing
ProcessingOf(uint32_t format) {
  switch (format) {
  case WMTPixelFormatRGBA8Unorm:
  case WMTPixelFormatRGBA8Unorm_sRGB:
  case WMTPixelFormatBGRA8Unorm:
  case WMTPixelFormatBGRA8Unorm_sRGB:
  case WMTPixelFormatRGB10A2Unorm:
  case WMTPixelFormatBGR10A2Unorm:
    return Processing::Perceptual;
  case WMTPixelFormatRG11B10Float:
  case WMTPixelFormatRGBA16Float:
    return Processing::Hdr;
  default:
    return Processing::None;
  }
}

struct Source {
  uint32_t format = 0;
  // the view is of one 2D image, and of the texture's first level
  bool plain_view = false, first_level = false;
  uint32_t levels = 1, samples = 1;
  bool shader_read = false;
};

inline Refusal
CheckSource(const Source &source) {
  if (!source.plain_view)
    return Refusal::View;
  if (!source.first_level || source.levels != 1)
    return Refusal::Mips;
  if (source.samples != 1)
    return Refusal::Samples;
  if (ProcessingOf(source.format) == Processing::None)
    return Refusal::Format;
  return source.shader_read ? Refusal::None : Refusal::Usage;
}

struct Decision {
  // one of the draw's textures could be the scene
  bool candidate = false;
  // the first of the checks it failed
  Refusal refusal = Refusal::None;
  Target target;
  Sources sources;
  Source source;

  bool
  accepted() const {
    return candidate && refusal == Refusal::None;
  }
};

// whether a small full-screen draw is the stretch. `facts` reads the context's state when it is asked, and is asked
// for the cheapest first: target(), blends(), shader(), sources(target size), source(slot). with the upscale on, the
// first refusal ends it. at Render Sampling: Native the game's small draws are the UI's, which blend, and passes that
// read textures of the target's size, so nothing is upscaled and a shader's textures are at most measured. the log
// wants every candidate, so it goes on for as long as the draw may be one
template <typename Facts>
Decision
Decide(Mode mode, Facts &&facts) {
  Decision decision;
  auto refuse = [&](Refusal refusal) {
    if (decision.refusal == Refusal::None)
      decision.refusal = refusal;
    return mode != Mode::Log && decision.refusal != Refusal::None;
  };
  decision.target = facts.target();
  if (!decision.target.size || refuse(CheckTarget(decision.target)))
    return decision;
  if (refuse(facts.blends() ? Refusal::Blend : Refusal::None))
    return decision;
  if (refuse(facts.shader().refusal))
    return decision;
  decision.sources = facts.sources(decision.target.size);
  if (decision.sources.slot < 0)
    return decision;
  decision.candidate = true;
  if (refuse(CheckSources(decision.sources, decision.target.size)))
    return decision;
  decision.source = facts.source(unsigned(decision.sources.slot));
  refuse(CheckSource(decision.source));
  return decision;
}

struct Shape {
  uint32_t format = 0;
  Size input, output;
  bool operator==(const Shape &) const = default;
};

// a context's upscalers, one for each shape of stretch. `Upscaler` converts to false where MetalFX gave none: that is
// kept too, so the game's own stretch runs and MetalFX isn't asked again each frame. a new output size drops them all,
// and what MetalFX refused is asked again. the commands in flight hold what they use
template <typename Upscaler> class Upscalers {
public:
  void
  Resize(Size output) {
    if (output == output_)
      return;
    output_ = output;
    kept_.clear();
  }

  // the reference is good until the next call
  template <typename Make>
  Upscaler &
  For(const Shape &shape, Make &&make) {
    Resize(shape.output);
    for (auto &[kept, upscaler] : kept_)
      if (kept == shape)
        return upscaler;
    if (kept_.size() == kMost)
      kept_.erase(kept_.begin());
    return kept_.emplace_back(shape, make(shape)).second;
  }

  size_t
  size() const {
    return kept_.size();
  }

  static constexpr size_t kMost = 4;

private:
  Size output_;
  std::vector<std::pair<Shape, Upscaler>> kept_;
};

// the size of the swap chain's buffers that was made or presented last
class SwapchainSize {
public:
  void
  Set(Size size) {
    packed_.store(uint64_t(size.width) << 32 | size.height, std::memory_order_relaxed);
  }
  Size
  Get() const {
    auto packed = packed_.load(std::memory_order_relaxed);
    return {uint32_t(packed >> 32), uint32_t(packed)};
  }

private:
  std::atomic<uint64_t> packed_{0};
};
inline SwapchainSize swapchain_size;

// what tells one kind of candidate from another, for the log to have each once
class Key {
public:
  Key &
  Add(uint64_t value) {
    hash_ = (hash_ ^ value) * 1099511628211ull;
    return *this;
  }
  Key &
  Add(std::string_view value) {
    return Add(std::hash<std::string_view>{}(value));
  }
  uint64_t
  hash() const {
    return hash_;
  }

private:
  uint64_t hash_ = 14695981039346656037ull;
};

class Sightings {
public:
  static constexpr unsigned kMost = 64;

  // 1 for the first new key, up to kMost, and 0 for one seen before or past them
  unsigned
  Note(uint64_t key) {
    if (full_.load(std::memory_order_relaxed))
      return 0;
    std::lock_guard lock(mutex_);
    auto end = seen_.begin() + count_;
    if (count_ == kMost || std::find(seen_.begin(), end, key) != end)
      return 0;
    *end = key;
    full_.store(++count_ == kMost, std::memory_order_relaxed);
    return count_;
  }

private:
  std::atomic<bool> full_{false};
  std::mutex mutex_;
  std::array<uint64_t, kMost> seen_{};
  unsigned count_ = 0;
};
inline Sightings sightings;

// MULLION_STATS' line, per frame since the last
class Counters {
public:
  void
  Candidate(bool accepted) {
    candidates_.fetch_add(1, std::memory_order_relaxed);
    if (accepted)
      accepted_.fetch_add(1, std::memory_order_relaxed);
  }
  void
  Upscaled() {
    upscaled_.fetch_add(1, std::memory_order_relaxed);
  }
  void
  Presented() {
    frames_.fetch_add(1, std::memory_order_relaxed);
  }

  std::string
  Line(Mode mode) {
    auto take = [](std::atomic<uint32_t> &count) { return double(count.exchange(0, std::memory_order_relaxed)); };
    const double frames = take(frames_), candidates = take(candidates_), accepted = take(accepted_),
                 upscaled = take(upscaled_);
    if (mode == Mode::Off || !frames)
      return {};
    return std::format(
        "SUBSAMPLE mode={} candidates={:.2f} accepted={:.2f} upscaled={:.2f}", mode == Mode::On ? "1" : "log",
        candidates / frames, accepted / frames, upscaled / frames
    );
  }

private:
  std::atomic<uint32_t> candidates_{0}, accepted_{0}, upscaled_{0}, frames_{0};
};
inline Counters counters;

} // namespace mullion::subsample
