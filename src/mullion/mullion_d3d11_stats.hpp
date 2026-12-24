#pragma once

#include "mullion_statistics.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

// what D3D11 frames cost, as lines of the log that tools read by their names (STATS, ENCODE, PRESENT, GPU, COMPILE,
// HITCH and SESSION): the formats are an interface. a value that was not measured reads "-" or "unavailable", never 0
namespace mullion::d3d11_stats {

using steady = std::chrono::steady_clock;

inline double
Milliseconds(std::chrono::nanoseconds duration) {
  return duration.count() / 1e6;
}

// only "1" turns a switch on
inline bool
SwitchOn(std::string_view value) {
  return value == "1";
}

inline bool
EnvSwitch(const char *name) {
  return SwitchOn(env::getEnvVar(name));
}

struct Settings {
  // MULLION_STATS=1: every line below, each window (kWindow)
  bool stats = false;
  // MULLION_HITCH_MS: a HITCH line for each frame that takes at least this long, 0 for none; 50 with MULLION_STATS
  double hitch_ms = 0;
  // MULLION_SESSION_HEADER=1: the SESSION line on its own; with MULLION_STATS it is there unless this is 0
  bool header = false;

  static Settings
  Parse(std::string_view stats, const std::string &hitch, std::string_view header) {
    Settings parsed;
    parsed.stats = SwitchOn(stats);
    parsed.hitch_ms = parsed.stats ? 50 : 0;
    char *end = nullptr;
    double given = std::strtod(hitch.c_str(), &end);
    if (!hitch.empty() && end == hitch.c_str() + hitch.size() && std::isfinite(given) && given >= 0)
      parsed.hitch_ms = given;
    parsed.header = SwitchOn(header) || (parsed.stats && header != "0");
    return parsed;
  }
};

inline const Settings &
settings() {
  static const Settings parsed = Settings::Parse(
      env::getEnvVar("MULLION_STATS"), env::getEnvVar("MULLION_HITCH_MS"), env::getEnvVar("MULLION_SESSION_HEADER")
  );
  return parsed;
}

inline bool
Enabled() {
  return settings().stats;
}

// whether a D3D11_QUERY_TIMESTAMP_DISJOINT that ended is answered at once (MULLION_GETDATA_SKIP_FLUSH=1). its answer
// never varies; it waits only so that the timestamps inside it are there, and those not sampled are always there
inline bool
DisjointAnswersAtOnce(bool skip_flush, bool timestamps_sampled) {
  return skip_flush && !timestamps_sampled;
}

struct Average {
  double total = 0, max = 0;
  uint64_t count = 0;

  void
  Add(double value) {
    total += value;
    max = count++ ? std::max(max, value) : value;
  }

  double
  mean() const {
    return count ? total / count : 0;
  }

  std::string
  Text() const {
    return count ? std::format("{:.2f}/{:.1f}", mean(), max) : "unavailable";
  }
};

constexpr auto kWindow = std::chrono::seconds(2);

// the frames of a swap chain between two STATS lines. of its encode thread
class FrameWindow {
public:
  // `presented` is when the frame's Present was called, `frame` what it cost. the first frame only begins the window,
  // as nothing says how long it took
  void
  Add(steady::time_point presented, const FrameStatistics &frame) {
    if (!last_) {
      begin_ = presented;
      last_ = presented;
      return;
    }
    frame_ms_.Add(Milliseconds(presented - *last_));
    last_ = presented;
    command_buffers_ += frame.command_buffer_count;
    render_ += frame.render_pass_count - frame.render_pass_optimized;
    render_merged_ += frame.render_pass_optimized;
    clear_ += frame.clear_pass_count - frame.clear_pass_optimized;
    clear_merged_ += frame.clear_pass_optimized;
    resolve_merged_ += frame.resolve_pass_optimized;
    compute_ += frame.compute_pass_count;
    blit_ += frame.blit_pass_count;
    syncs_ += frame.sync_count;
    stalls_ += frame.event_stall;
    max_latency_ = frame.latency;
    drawable_.Add(Milliseconds(frame.drawable_blocking_interval));
    commit_.Add(Milliseconds(frame.commit_interval));
    sync_.Add(Milliseconds(frame.sync_interval));
    latency_.Add(Milliseconds(frame.present_latency_interval));
    prepare_.Add(Milliseconds(frame.encode_prepare_interval));
    flush_.Add(Milliseconds(frame.encode_flush_interval - frame.drawable_blocking_interval));
    encode_.Add(
        Milliseconds(frame.encode_prepare_interval + frame.encode_flush_interval - frame.drawable_blocking_interval)
    );
  }

  bool
  Due() const {
    return frame_ms_.count && *last_ - begin_ >= kWindow;
  }

  std::string
  Stats(unsigned interval) const {
    const double frames = frame_ms_.count;
    return std::format(
        "STATS fps={:.1f} ms={:.1f}/{:.1f} cb={:.2f} rp={:.1f}(+{:.1f} merged) clear={:.1f} drawable={:.2f}/{:.1f} "
        "commit={:.2f}/{:.1f} sync={:.1f}x {:.2f}/{:.1f} stall={} encode={:.2f}+{:.2f}/{:.1f} latency={:.1f}/{:.1f} "
        "maxlatency={} interval={}",
        1000 * frames / frame_ms_.total, frame_ms_.mean(), frame_ms_.max, command_buffers_ / frames, render_ / frames,
        render_merged_ / frames, clear_ / frames, drawable_.mean(), drawable_.max, commit_.mean(), commit_.max,
        syncs_ / frames, sync_.mean(), sync_.max, stalls_, prepare_.mean(), flush_.mean(), encode_.max, latency_.mean(),
        latency_.max, max_latency_, interval
    );
  }

  std::string
  Encode() const {
    const double frames = frame_ms_.count;
    return std::format(
        "ENCODE enc=render:{:.1f},compute:{:.1f},blit:{:.1f},clear:{:.1f} merged=render:{:.1f},clear:{:.1f},"
        "resolve:{:.1f} prepare={} flush={}",
        render_ / frames, compute_ / frames, blit_ / frames, clear_ / frames, render_merged_ / frames,
        clear_merged_ / frames, resolve_merged_ / frames, prepare_.Text(), flush_.Text()
    );
  }

  // the next window begins with the last frame's Present
  void
  Restart() {
    auto last = last_;
    *this = {};
    last_ = last;
    begin_ = last.value_or(steady::time_point{});
  }

private:
  steady::time_point begin_;
  std::optional<steady::time_point> last_;
  Average frame_ms_, drawable_, commit_, sync_, latency_, prepare_, flush_, encode_;
  uint64_t command_buffers_ = 0, render_ = 0, render_merged_ = 0, clear_ = 0, clear_merged_ = 0, resolve_merged_ = 0,
           compute_ = 0, blit_ = 0, syncs_ = 0, stalls_ = 0;
  uint32_t max_latency_ = 0;
};

// a time in all and the longest, from any thread
struct SharedTime {
  std::atomic<uint64_t> count{0}, total_ns{0}, max_ns{0};

  void
  Add(steady::duration took) {
    uint64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(took).count();
    count.fetch_add(1, std::memory_order_relaxed);
    total_ns.fetch_add(ns, std::memory_order_relaxed);
    for (uint64_t seen = max_ns.load(std::memory_order_relaxed);
         ns > seen && !max_ns.compare_exchange_weak(seen, ns, std::memory_order_relaxed);)
      ;
  }

  struct Taken {
    uint64_t count;
    double total_ms, max_ms;
  };

  Taken
  Take() {
    return {
        count.exchange(0, std::memory_order_relaxed), total_ns.exchange(0, std::memory_order_relaxed) / 1e6,
        max_ns.exchange(0, std::memory_order_relaxed) / 1e6
    };
  }
};

// what the task on this compile thread turned out to be
struct TaskKind {
  bool variant = false, failed = false;
};

inline TaskKind &
ThisTask() {
  static thread_local TaskKind kind;
  return kind;
}

// D3D11's shader variants and pipelines, and what the encode thread waited for them
class CompileCounters {
public:
  static constexpr uint64_t kSlowFrameNs = 2'000'000;

  // a task's run ended. a pipeline whose shaders are not there yet runs again, so only its last run (`finished`)
  // counts it, and each adds its time
  void
  Ran(const TaskKind &kind, bool finished, steady::duration took) {
    if (kind.variant) {
      shader_.Add(took);
      failed_.fetch_add(kind.failed, std::memory_order_relaxed);
    } else if (finished) {
      pipeline_.Add(took);
    }
  }

  // a variant's library, from the shader cache or converted
  void
  Library(bool cached) {
    (cached ? hits_ : misses_).fetch_add(1, std::memory_order_relaxed);
  }

  void
  Waited(steady::duration took) {
    wait_.Add(took);
    frame_wait_ns_.fetch_add(
        std::chrono::duration_cast<std::chrono::nanoseconds>(took).count(), std::memory_order_relaxed
    );
  }

  void
  FrameEnded() {
    if (frame_wait_ns_.exchange(0, std::memory_order_relaxed) >= kSlowFrameNs)
      slow_.fetch_add(1, std::memory_order_relaxed);
  }

  // what happened since the last line; nothing when nothing did
  std::string
  Line() {
    auto shader = shader_.Take(), pipeline = pipeline_.Take(), wait = wait_.Take();
    auto hits = hits_.exchange(0, std::memory_order_relaxed), misses = misses_.exchange(0, std::memory_order_relaxed);
    auto failed = failed_.exchange(0, std::memory_order_relaxed), slow = slow_.exchange(0, std::memory_order_relaxed);
    if (!shader.count && !pipeline.count && !wait.count)
      return {};
    return std::format(
        "COMPILE variants={} air={}/{} built={} failed={} build=shader:{:.0f}/{:.1f} pipeline:{:.0f}/{:.1f} "
        "wait={}x {:.1f}/{:.1f} slow={}",
        shader.count, hits, misses, pipeline.count, failed, shader.total_ms, shader.max_ms, pipeline.total_ms,
        pipeline.max_ms, wait.count, wait.total_ms, wait.max_ms, slow
    );
  }

private:
  SharedTime shader_, pipeline_, wait_;
  std::atomic<uint64_t> hits_{0}, misses_{0}, failed_{0}, slow_{0}, frame_wait_ns_{0};
};

inline CompileCounters compile;

// the GPU time of each command queue's frames, which may be of several command buffers: from the first one's start to
// the last one's end, and from the end of the frame before
class GpuFrames {
public:
  // a command buffer of `queue` completed, in the order they were committed. times in ns, 0 where Metal has none
  void
  Completed(const void *queue, bool ends_frame, uint64_t start_ns, uint64_t end_ns) {
    std::lock_guard lock(mutex_);
    auto &of = queues_[queue];
    of.buffers++;
    if (!start_ns || end_ns < start_ns) {
      of.missing++;
      of.frame_missing = true;
    } else {
      of.start = of.start ? std::min(of.start, start_ns) : start_ns;
      of.end = std::max(of.end, end_ns);
    }
    if (!ends_frame)
      return;
    if (of.frame_missing) {
      of.incomplete++;
      of.last_end = 0;
    } else {
      of.span.Add((of.end - of.start) / 1e6);
      // the GPU may start a frame's first buffer before the last of the frame before ends
      if (of.last_end)
        of.gap.Add(of.start > of.last_end ? (of.start - of.last_end) / 1e6 : 0);
      of.last_end = of.end;
    }
    of.start = of.end = 0;
    of.frame_missing = false;
  }

  // the frames since the last line; nothing when no frame ended
  std::string
  Line(const void *queue) {
    std::lock_guard lock(mutex_);
    auto found = queues_.find(queue);
    if (found == queues_.end())
      return {};
    auto &of = found->second;
    const uint64_t frames = of.span.count + of.incomplete;
    if (!frames)
      return {};
    auto line = std::format(
        "GPU gpuspan={} gpugap={} frames={} incomplete={} buffers={:.2f} missing={}", of.span.Text(), of.gap.Text(),
        of.span.count, of.incomplete, double(of.buffers) / frames, of.missing
    );
    of.span = of.gap = {};
    of.incomplete = of.buffers = of.missing = 0;
    return line;
  }

  void
  Forget(const void *queue) {
    std::lock_guard lock(mutex_);
    queues_.erase(queue);
  }

private:
  struct Queue {
    uint64_t start = 0, end = 0, last_end = 0, incomplete = 0, buffers = 0, missing = 0;
    bool frame_missing = false;
    Average span, gap;
  };

  mullion::mutex mutex_;
  std::unordered_map<const void *, Queue> queues_;
};

inline GpuFrames gpu;

// when a presenter's frames reached the screen, in host seconds. of the encode thread, which asks at each frame for
// the last one shown: a frame that two asks have between them was shown unseen, and has no time
class PresentTimes {
public:
  // a frame is to be shown for `seconds`, on a screen of `refresh_rate` Hz. without a sync interval, or where the
  // screen's rate is unknown, no refresh counts as skipped
  void
  Pace(double refresh_rate, double seconds) {
    double refreshes = seconds * refresh_rate;
    paced_ = refresh_rate >= 24 && refresh_rate <= 1000 && std::isfinite(refreshes) && refreshes >= 0.99 &&
             std::abs(refreshes - std::round(refreshes)) < 0.05;
    refresh_rate_ = paced_ ? refresh_rate : 0;
    refreshes_ = paced_ ? unsigned(std::lround(refreshes)) : 0;
  }

  void
  Encoded(uint64_t number, double now) {
    encoded_[number % kFrames] = {number, now};
    frames_++;
  }

  // the last frame shown, 0 for none yet
  void
  Shown(uint64_t number, double time) {
    if (!number || number <= shown_)
      return;
    auto &encoded = encoded_[number % kFrames];
    bool known = encoded.number == number;
    if (known && latencies_ < latency_ms_.size())
      latency_ms_[latencies_++] = float(std::max(0.0, time - encoded.time) * 1000);
    if (shown_)
      unseen_ += number - shown_ - 1;
    if (shown_ && number == shown_ + 1 && paced_ && known) {
      auto on_screen = std::lround((time - shown_time_) * refresh_rate_);
      if (on_screen > long(refreshes_))
        (encoded.time <= shown_time_ ? missed_ : starved_) += on_screen - refreshes_;
    }
    shown_ = number;
    shown_time_ = time;
  }

  void
  NoDrawable() {
    no_drawable_++;
  }

  // the frames since the last line; nothing when none was encoded. Metal does not say which frames it dropped (a
  // frame unseen may have been shown), so `dropped` has no value
  std::string
  Line() {
    if (!frames_ && !no_drawable_)
      return {};
    std::string presented = "-";
    if (latencies_) {
      auto begin = latency_ms_.begin(), end = begin + latencies_;
      std::sort(begin, end);
      double total = 0;
      for (auto at = begin; at != end; ++at)
        total += *at;
      presented = std::format(
          "{:.1f}/{:.1f}/{:.1f}", total / latencies_, latency_ms_[(latencies_ * 95 + 99) / 100 - 1],
          latency_ms_[latencies_ - 1]
      );
    }
    auto line = std::format("PRESENT presented={} ", presented);
    if (paced_)
      line += std::format(
          "missed={} starved={} target={}x{:.2f} ", missed_, starved_, refreshes_, 1000 / refresh_rate_
      );
    else
      line += "missed=- starved=- target=- ";
    line += std::format("n={} dropped=- unseen={} nodrawable={}", latencies_, unseen_, no_drawable_);
    latencies_ = 0;
    frames_ = missed_ = starved_ = unseen_ = no_drawable_ = 0;
    return line;
  }

private:
  static constexpr size_t kFrames = 64;

  struct Frame {
    uint64_t number = 0;
    double time = 0;
  };

  std::array<Frame, kFrames> encoded_{};
  std::array<float, 1024> latency_ms_{};
  size_t latencies_ = 0;
  uint64_t frames_ = 0, missed_ = 0, starved_ = 0, unseen_ = 0, no_drawable_ = 0;
  uint64_t shown_ = 0;
  double shown_time_ = 0, refresh_rate_ = 0;
  unsigned refreshes_ = 0;
  bool paced_ = false;
};

// what the application's thread waited for inside Mullion, from one Present to the next. of the presenting thread
class HitchTimer {
public:
  // Present is called: `waits` is what the frame waited for since the last PresentBoundary. returns the line of a
  // frame that took at least `hitch_ms`, or nothing
  std::string
  Begin(steady::time_point now, const FrameStatistics &waits, uint64_t frame, double hitch_ms) {
    std::string line;
    if (last_ && Milliseconds(now - *last_) >= hitch_ms)
      line = std::format(
          "HITCH frame={} ms={:.1f} dxmt(ms/calls): commit={:.1f}/{} sync={:.1f}/{} present={:.1f}/1 "
          "presentwait={:.1f}/1",
          frame, Milliseconds(now - *last_), Milliseconds(carried_.commit + waits.commit_interval),
          carried_.commits + waits.command_buffer_count, Milliseconds(carried_.sync + waits.sync_interval),
          carried_.syncs + waits.sync_count, Milliseconds(present_), Milliseconds(boundary_)
      );
    last_ = submitted_ = now;
    before_ = Waits(waits);
    carried_ = {};
    present_ = boundary_ = {};
    return line;
  }

  // the frame's commands are committed: its statistics end here, and what Present itself waited for is part of the
  // interval that began with it
  void
  Submitted(steady::time_point now, const FrameStatistics &waits) {
    Waits after(waits);
    carried_.commit = after.commit - before_.commit;
    carried_.sync = after.sync - before_.sync;
    carried_.commits = after.commits - before_.commits;
    carried_.syncs = after.syncs - before_.syncs;
    present_ = now - *last_;
    submitted_ = now;
  }

  // PresentBoundary returned
  void
  End(steady::time_point now) {
    boundary_ = now - submitted_;
  }

  // the next frame's interval is not one of the frames shown (an occluded window)
  void
  Reset() {
    last_.reset();
  }

private:
  struct Waits {
    clock::duration commit{}, sync{};
    uint32_t commits = 0, syncs = 0;

    Waits() = default;
    explicit Waits(const FrameStatistics &from) :
        commit(from.commit_interval),
        sync(from.sync_interval),
        commits(from.command_buffer_count),
        syncs(from.sync_count) {}
  };

  std::optional<steady::time_point> last_;
  steady::time_point submitted_;
  steady::duration present_{}, boundary_{};
  Waits before_, carried_;
};

struct SessionInfo {
  std::string version;
  Settings settings;
  std::string skip_flush, layer_alpha, pin_module, remote_layer, release_pool;
  bool timestamps_sampled = true, sample_nan_to_zero = true;
  unsigned cpus = 0;
  // 0 where unknown
  double refresh_rate = 0;
};

// a value as a token of the line: readers split it at spaces
inline std::string
Token(const std::string &value) {
  std::string token = value.empty() ? "-" : value;
  for (char &c : token)
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
      c = '_';
  return token;
}

// begins a session in the log. readers find it by "GW2 fork <version>: DXMT_STATS=", the version up to the first colon
inline std::string
SessionLine(const SessionInfo &info) {
  std::string version = info.version;
  std::replace(version.begin(), version.end(), ':', ' ');
  return std::format(
      "SESSION GW2 fork {}: DXMT_STATS={} MULLION_STATS={} MULLION_HITCH_MS={:g} MULLION_GETDATA_SKIP_FLUSH={} "
      "MULLION_LAYER_ALPHA={} MULLION_PIN_MODULE={} MULLION_REMOTE_LAYER={} MULLION_RELEASE_POOL={} "
      "d3d11.timestampQueries={} d3d11.sampleNaNToZero={} cpus={} refresh={}",
      version, int(info.settings.stats), int(info.settings.stats), info.settings.hitch_ms, Token(info.skip_flush),
      Token(info.layer_alpha), Token(info.pin_module), Token(info.remote_layer), Token(info.release_pool),
      info.timestamps_sampled ? "True" : "False", info.sample_nan_to_zero ? "True" : "False", info.cpus,
      info.refresh_rate > 0 && info.refresh_rate <= 1000 ? std::format("{:.0f}", info.refresh_rate) : "unknown"
  );
}

} // namespace mullion::d3d11_stats
