#pragma once

// Diagnostics for slow queue fence completions (docs/swtor/README.md § Switches, § Log lines):
//
// Games can enforce short queue-sync watchdogs well below Mullion's 10 s queue watch (MULLION-GPU-HUNG). When a queue
// Signal's fence value is reached more than MULLION_LATE_FENCE_MS ms (default 150, 0 disables) after Signal was
// issued, on either the Metal 3 or Metal 4 path, the queue writes one line at warn:
//
//   MULLION-LATE-FENCE: at=20:00:44.142 wait=214ms queue=direct metal=4 seq=4812 pending=3 compiling=2
//
// Rate-limited per process to at most 30 lines in 10 s, with notable escalations (at least 2x the longest wait already
// logged in the current window) breaking through so a severe stall is never hidden behind a burst of smaller ones.
// Suppressed lines are counted and printed as `[<n> earlier lines suppressed]` on the next line written.
//
// Pure C++ (no Windows, no Metal): tests/host/late_fence.cpp builds it natively.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace mullion::late_fence {

// MULLION_LATE_FENCE_MS default and upper bound (0 disables)
constexpr unsigned kDefaultMs = 150;
constexpr unsigned kMaxMs = 60'000;
// every fork log line stays under 900 bytes (mullion_session.hpp)
constexpr size_t kLineLimit = 900;
// rate-limit window: at most kLines lines in kWindowNs, plus notable >=2x wait escalations
constexpr unsigned kLines = 30;
constexpr uint64_t kWindowNs = 10'000'000'000ull;

// MULLION_LATE_FENCE_MS grammar: 0 disables, 1 to kMaxMs sets the threshold in whole ms; unset, empty or invalid
// returns fallback
inline unsigned
ThresholdMs(const std::string &raw, const unsigned &fallback) {
  if (raw.empty() || raw[0] < '0' || raw[0] > '9')
    return fallback;
  char *end = nullptr;
  unsigned long ms = std::strtoul(raw.c_str(), &end, 10);
  return *end == '\0' && ms <= kMaxMs ? unsigned(ms) : fallback;
}

// queue kind name from D3D12_COMMAND_LIST_TYPE
inline const char *
QueueKind(uint32_t type) {
  constexpr const char *kinds[] = {"direct", "bundle", "compute", "copy"};
  return type < std::size(kinds) ? kinds[type] : "other";
}

// elapsed whole ms from Signal to fence completion
inline uint64_t
WaitMs(uint64_t signal_ns, uint64_t now_ns) {
  return now_ns > signal_ns ? (now_ns - signal_ns) / 1'000'000ull : 0;
}

// whether a fence wait exceeds the configured threshold (0 disables)
inline bool
IsLate(uint64_t wait_ms, unsigned threshold_ms) {
  return threshold_ms != 0 && wait_ms > threshold_ms;
}

// tracks pipeline compilations active at Signal or started while waiting for the fence, without depending on
// MULLION_STATS
struct CompileSnapshot {
  uint64_t active = 0;
  uint64_t started = 0;
};

struct CompileCounter {
  std::atomic<uint64_t> active{0};
  std::atomic<uint64_t> started{0};

  // read `started` before `active` (opposite of CompilingScope's enter order) so an overlapping compile is not missed
  CompileSnapshot
  Snapshot() const {
    uint64_t s = started.load(std::memory_order_relaxed);
    uint64_t a = active.load(std::memory_order_relaxed);
    return {a, s};
  }

  // pipelines compiling at Signal plus any that started before completion (at least those still active now)
  uint64_t
  Overlapped(const CompileSnapshot &at_signal) const {
    uint64_t active_now = active.load(std::memory_order_relaxed);
    uint64_t started_now = started.load(std::memory_order_relaxed);
    uint64_t delta = started_now >= at_signal.started ? started_now - at_signal.started : 0;
    uint64_t total = at_signal.active + delta;
    return total > active_now ? total : active_now;
  }
};

// this DLL's pipeline compilation counter
inline CompileCounter compiling;

// counts one active pipeline compile per thread (nested scopes on the same thread count once)
class CompilingScope {
public:
  explicit CompilingScope(CompileCounter &counter = compiling) {
    if (Inside())
      return;
    Inside() = true;
    counter_ = &counter;
    counter_->active.fetch_add(1, std::memory_order_relaxed);
    counter_->started.fetch_add(1, std::memory_order_relaxed);
  }
  CompilingScope(const CompilingScope &) = delete;
  CompilingScope &operator=(const CompilingScope &) = delete;
  ~CompilingScope() {
    if (!counter_)
      return;
    counter_->active.fetch_sub(1, std::memory_order_relaxed);
    Inside() = false;
  }

private:
  static bool &
  Inside() {
    thread_local bool inside = false;
    return inside;
  }
  CompileCounter *counter_ = nullptr;
};

// at most kLines lines in a window of kWindowNs, always allowing the first event and notable waits (>= 2x the longest
// wait already logged in the current window); `suppressed` returns how many lines were left out since the last line
class Limiter {
public:
  bool
  Allow(uint64_t now_ns, uint64_t wait_ms, uint64_t &suppressed) {
    std::lock_guard lock(mutex_);
    if (!started_ || now_ns < start_ns_ || now_ns - start_ns_ >= kWindowNs) {
      started_ = true;
      start_ns_ = now_ns;
      count_ = 0;
      max_wait_ms_ = 0;
    }
    const bool notable = count_ >= kLines && max_wait_ms_ > 0 && wait_ms / 2 >= max_wait_ms_;
    if (count_ >= kLines && !notable) {
      dropped_++;
      return false;
    }
    count_++;
    if (wait_ms > max_wait_ms_)
      max_wait_ms_ = wait_ms;
    suppressed = dropped_;
    dropped_ = 0;
    return true;
  }

private:
  std::mutex mutex_;
  bool started_ = false;
  uint64_t start_ns_ = 0, dropped_ = 0, max_wait_ms_ = 0;
  unsigned count_ = 0;
};

struct Time {
  unsigned hour = 0, minute = 0, second = 0, millisecond = 0;
};

struct Event {
  Time at;
  uint64_t wait_ms = 0;
  const char *queue = "direct";
  unsigned metal = 3;
  uint64_t seq = 0;
  uint64_t pending = 0;
  uint64_t compiling = 0;
  uint64_t suppressed = 0;
};

inline std::string
Line(const Event &event) {
  char line[256];
  std::snprintf(
      line, sizeof(line),
      "MULLION-LATE-FENCE: at=%02u:%02u:%02u.%03u wait=%llums queue=%s metal=%u seq=%llu pending=%llu compiling=%llu",
      event.at.hour % 100, event.at.minute % 100, event.at.second % 100, event.at.millisecond % 1000,
      (unsigned long long)event.wait_ms, event.queue ? event.queue : "other", event.metal,
      (unsigned long long)event.seq, (unsigned long long)event.pending, (unsigned long long)event.compiling
  );
  if (!event.suppressed)
    return line;
  return std::string(line) + " [" + std::to_string(event.suppressed) + " earlier lines suppressed]";
}

struct Settings {
  unsigned completion_ms;
  unsigned pending_ms;

  explicit Settings(const std::string &raw)
      : completion_ms(ThresholdMs(raw, kDefaultMs)), pending_ms(ThresholdMs(raw, 0)) {}
};

using Phase = std::atomic<const char *>;

struct Progress {
  Phase submit{"idle"};
  Phase commit{"idle"};
  std::atomic<bool> gate_wait{false};
};

struct Pending {
  uint64_t id = 0, start_ns = 0, value = 0;
  std::optional<uint64_t> seq = {};
  const char *phase = "hold";
  bool reported = false;
};

struct Snapshot {
  Pending signal;
  uint64_t wait_ms = 0, dropped = 0;
  const char *submit = "idle", *commit = "idle";
  bool gate_wait = false;
};

inline std::string
PendingLine(const Snapshot &snapshot, Time at, const char *queue, unsigned metal, uint64_t ordinal, uint64_t suppressed) {
  const auto &s = snapshot.signal;
  char line[512];
  std::snprintf(
      line, sizeof(line),
      "MULLION-LATE-FENCE-PENDING: at=%02u:%02u:%02u.%03u wait=%llums queue=%s metal=%u ordinal=%llu "
      "signal=%llu value=%llu seq=%s phase=%s gate=%u submit=%s commit=%s dropped=%llu",
      at.hour, at.minute, at.second, at.millisecond, (unsigned long long)snapshot.wait_ms, queue, metal,
      (unsigned long long)ordinal, (unsigned long long)s.id, (unsigned long long)s.value,
      s.seq ? std::to_string(*s.seq).c_str() : "-", s.phase, unsigned(snapshot.gate_wait), snapshot.submit,
      snapshot.commit, (unsigned long long)snapshot.dropped
  );
  if (!suppressed)
    return line;
  return std::string(line) + " [" + std::to_string(suppressed) + " earlier lines suppressed]";
}

class Monitor {
public:
  static constexpr unsigned kCapacity = 64;

  Monitor(unsigned pending_ms, const Progress *progress) : threshold_(pending_ms), progress_(progress) {}

  uint64_t
  Begin(uint64_t start_ns, uint64_t value) {
    if (!threshold_)
      return 0;
    std::lock_guard lock(mutex_);
    for (unsigned i = 0; i < kCapacity; ++i) {
      auto id = ++next_;
      auto &slot = signals_[id % kCapacity];
      if (!slot.id) {
        slot = {id, start_ns, value};
        ++waiting_;
        if (idle_)
          changed_.notify_one();
        return id;
      }
    }
    ++dropped_;
    return 0;
  }

  void
  Mark(uint64_t id, const char *phase, std::optional<uint64_t> seq = {}) {
    std::lock_guard lock(mutex_);
    auto &s = signals_[id % kCapacity];
    if (id && s.id == id) {
      s.phase = phase;
      if (seq)
        s.seq = seq;
    }
  }

  void
  Complete(uint64_t id) {
    std::lock_guard lock(mutex_);
    auto &s = signals_[id % kCapacity];
    if (id && s.id == id) {
      if (!s.reported)
        --waiting_;
      s = {};
    }
  }

  void
  Enqueue(const Event &event) {
    std::lock_guard lock(mutex_);
    if (count_ == kCapacity) {
      lost_ += event.suppressed + 1;
      return;
    }
    auto &out = completed_[(first_ + count_++) % kCapacity];
    out = event;
    out.suppressed += std::exchange(lost_, 0);
    changed_.notify_one();
  }

  void
  Stop() {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    changed_.notify_one();
  }

  template <typename Now, typename Warn, typename Report>
  void
  Run(Now now, Warn warn, Report report) {
    std::unique_lock lock(mutex_);
    for (;;) {
      if (count_) {
        auto event = completed_[first_];
        first_ = (first_ + 1) % kCapacity;
        --count_;
        lock.unlock();
        warn(event);
        lock.lock();
        continue;
      }
      if (stopped_)
        return;
      if (!waiting_) {
        idle_ = true;
        changed_.wait(lock);
        idle_ = false;
        continue;
      }
      Snapshot snapshot;
      auto delay = Next(now(), snapshot);
      if (delay) {
        changed_.wait_for(lock, std::chrono::milliseconds(delay));
        continue;
      }
      lock.unlock();
      report(snapshot);
      lock.lock();
    }
  }

private:
  unsigned
  Next(uint64_t now_ns, Snapshot &snapshot) {
    unsigned delay = threshold_ + 1;
    for (auto &s : signals_) {
      if (!s.id || s.reported)
        continue;
      auto wait = WaitMs(s.start_ns, now_ns);
      if (IsLate(wait, threshold_)) {
        s.reported = true;
        --waiting_;
        snapshot = {s, wait, dropped_, progress_->submit.load(), progress_->commit.load(), progress_->gate_wait.load()};
        return 0;
      }
      delay = std::min(delay, threshold_ + 1 - unsigned(wait));
    }
    return delay;
  }

  const unsigned threshold_;
  const Progress *progress_;
  std::mutex mutex_;
  std::condition_variable changed_;
  bool stopped_ = false, idle_ = false;
  Pending signals_[kCapacity];
  uint64_t next_ = 0, dropped_ = 0, lost_ = 0;
  unsigned waiting_ = 0, first_ = 0, count_ = 0;
  Event completed_[kCapacity];
};

} // namespace mullion::late_fence
