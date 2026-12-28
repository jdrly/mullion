#pragma once

// what mullion-prewarm.exe does with IMullionPrewarm, apart from Windows: tests/host/prewarm.cpp runs it on a fake.
// mullion_prewarm.cpp has its command line and its output

#include "d3d11_prewarm.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mullion::prewarm {

using Clock = std::chrono::steady_clock;

enum Exit : int { kDone = 0, kError = 1, kUsage = 2, kCancelled = 3 };

struct Options {
  std::wstring seed; // empty for none
  std::array<BYTE, 32> seed_sha256{};
  std::optional<std::chrono::seconds> timeout;
};

inline std::optional<Options>
ParseOptions(const std::vector<std::wstring> &arguments) {
  Options options;
  bool sha256 = false;
  for (size_t i = 0; i < arguments.size(); i += 2) {
    if (i + 1 == arguments.size() || arguments[i + 1].empty())
      return {};
    auto &name = arguments[i], &value = arguments[i + 1];
    if (name == L"--seed") {
      options.seed = value;
    } else if (name == L"--seed-sha256") {
      if (value.size() != 64 || value.find_first_not_of(L"0123456789abcdefABCDEF") != value.npos)
        return {};
      for (size_t byte = 0; byte < 32; byte++)
        options.seed_sha256[byte] = BYTE(std::stoul(value.substr(2 * byte, 2), nullptr, 16));
      sha256 = true;
    } else if (name == L"--timeout") {
      if (value.size() > 9 || value.find_first_not_of(L"0123456789") != value.npos || !std::stoul(value))
        return {};
      options.timeout = std::chrono::seconds(std::stoul(value));
    } else {
      return {};
    }
  }
  if (options.seed.empty() == sha256)
    return {};
  return options;
}

// up to `size` bytes, as they come: 0 at the end of the input, less than 0 when it can't be read
using Read = std::function<int64_t(void *to, size_t size)>;

enum class StreamEnd { Whole, Stopped, Truncated, Malformed, Unreadable };

// gw2-shader-extract's stream (jdrly/gw2-on-mac, src/helpers): a record per shader, its SHA-1 (20 bytes), its length (4
// bytes, little-endian) and its bytes. a record of 24 zero bytes ends it, without which it was cut short
inline StreamEnd
ReadShaders(
    const Read &read, const std::atomic<bool> &stop, const std::function<void(const std::vector<BYTE> &)> &shader
) {
  constexpr uint32_t kMaxShader = 64 << 20;
  StreamEnd failure{};
  auto fill = [&](std::vector<BYTE> &bytes) {
    for (size_t have = 0;;) {
      if (stop) {
        failure = StreamEnd::Stopped;
        return false;
      }
      if (have == bytes.size())
        return true;
      int64_t got = read(bytes.data() + have, bytes.size() - have);
      if (got <= 0) {
        failure = got ? StreamEnd::Unreadable : StreamEnd::Truncated;
        return false;
      }
      have += size_t(got);
    }
  };
  std::vector<BYTE> header(24), bytes;
  while (fill(header)) {
    if (std::all_of(header.begin(), header.end(), [](BYTE byte) { return !byte; }))
      return StreamEnd::Whole;
    uint32_t size = header[20] | uint32_t(header[21]) << 8 | uint32_t(header[22]) << 16 | uint32_t(header[23]) << 24;
    if (!size || size > kMaxShader)
      return StreamEnd::Malformed;
    bytes.resize(size);
    if (!fill(bytes))
      break;
    shader(bytes);
  }
  return failure;
}

struct Result {
  Exit exit;
  bool reading = false; // a thread still waits for the input, and has the interface
};

// the whole run, from the cache's line on. `stop` ends it early, as the deadline does: what is being built is finished
// and stored, the rest is left out
inline Result
Run(IMullionPrewarm &prewarm, const std::string &seed, const std::array<BYTE, 32> &seed_sha256, Read read,
    const std::atomic<bool> &stop, std::optional<Clock::time_point> deadline, std::FILE *out, std::FILE *err) {
  constexpr auto kPoll = std::chrono::milliseconds(100);
  auto stopped = [&] { return stop || (deadline && Clock::now() >= *deadline); };
  Result result{kDone};
  auto failed = [&](const char *what, HRESULT hr) {
    std::fprintf(err, "mullion-prewarm: %s failed: 0x%08x\n", what, unsigned(hr));
    result.exit = kError;
    return result;
  };

  auto info = std::make_unique<MULLION_PREWARM_CACHE_INFO>();
  info->Size = sizeof(*info);
  if (HRESULT hr = prewarm.GetCacheInfo(info.get()); FAILED(hr))
    return failed("GetCacheInfo", hr);
  std::fprintf(
      out, "@cache metal=%s shader=%s recipe=%s airconv=%u\n", info->MetalCachePath, info->ShaderStorePath,
      info->RecipeStorePath, unsigned(info->AirconvVersion)
  );
  std::fflush(out);

  if (!seed.empty())
    if (HRESULT hr = prewarm.LoadSeed(seed.data(), seed.size(), seed_sha256.data()); FAILED(hr))
      return failed("LoadSeed", hr);

  // on a thread of its own, because nothing ends a read that waits for input
  struct Stream {
    Read read;
    std::atomic<bool> stop = false;
    unsigned refused = 0;
    std::promise<StreamEnd> end;
  };
  auto stream = std::make_shared<Stream>();
  stream->read = std::move(read);
  auto end = stream->end.get_future();
  std::thread([stream, &prewarm] {
    stream->end.set_value(ReadShaders(stream->read, stream->stop, [&](const std::vector<BYTE> &bytes) {
      stream->refused += FAILED(prewarm.ProvideShader(bytes.data(), bytes.size()));
    }));
  }).detach();
  while (end.wait_for(kPoll) != std::future_status::ready && !stopped())
    ;

  bool cancelled = stopped();
  UINT queued = 0;
  if (cancelled) {
    stream->stop = true;
    result.reading = end.wait_for(kPoll) != std::future_status::ready;
    prewarm.Cancel();
  } else {
    const char *problem = nullptr;
    switch (end.get()) {
    case StreamEnd::Whole:
    case StreamEnd::Stopped:
      break;
    case StreamEnd::Truncated:
      problem = "the shaders end before their last record";
      break;
    case StreamEnd::Malformed:
      problem = "a shader is empty or over 64 MiB";
      break;
    case StreamEnd::Unreadable:
      problem = "the shaders can't be read";
      break;
    }
    if (problem) {
      std::fprintf(err, "mullion-prewarm: %s\n", problem);
      return {kError};
    }
    if (stream->refused)
      std::fprintf(err, "mullion-prewarm: %u shaders were refused\n", stream->refused);
    if (HRESULT hr = prewarm.EnqueueReplay(&queued); FAILED(hr))
      return failed("EnqueueReplay", hr);
  }

  MULLION_PREWARM_PROGRESS progress{};
  for (std::optional<UINT> printed;;) {
    progress.Size = sizeof(progress);
    if (HRESULT hr = prewarm.PollProgress(&progress); FAILED(hr))
      return failed("PollProgress", hr);
    if (UINT done = progress.Built + progress.Failed; printed != done) {
      std::fprintf(out, "@progress %u %u\n", unsigned(done), unsigned(queued));
      std::fflush(out);
      printed = done;
    }
    if (!progress.Pending)
      break;
    if (!cancelled && stopped()) {
      cancelled = true;
      prewarm.Cancel();
    }
    std::this_thread::sleep_for(kPoll);
  }
  HRESULT stored = prewarm.Flush();
  std::fprintf(
      err, "mullion-prewarm: %s%u of %u pipelines built, %u failed, %u skipped\n", cancelled ? "cancelled, " : "",
      unsigned(progress.Built), unsigned(queued), unsigned(progress.Failed), unsigned(progress.Skipped)
  );
  if (FAILED(stored))
    return failed("Flush", stored);
  if (cancelled)
    result.exit = kCancelled;
  return result;
}

} // namespace mullion::prewarm
