#include "mullion_heartbeat.hpp"
#include "mullion_memory.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <utility>

namespace mullion::heartbeat {

namespace {

using clock = std::chrono::steady_clock;

constexpr auto kIdle = std::chrono::seconds(1);       // how long without a submission counts as idle
constexpr auto kPeriod = std::chrono::seconds(1);     // how often an idle device's memory is asked to stay
constexpr auto kGiveUp = std::chrono::minutes(3);     // how long an idle game keeps its memory wired

std::atomic<int64_t> last_submission{0};

struct State {
  mullion::mutex mutex;
  mullion::condition_variable changed;
  std::map<uint64_t, std::function<void(bool)>> watched;
  uint64_t next = 0;
  bool running = false;
  mullion::thread thread;
};

State &
state() {
  static State *instance = new State; // left for the process's end, as its thread may still run then
  return *instance;
}

void Beat();

// the thread runs this module's code, and a program may unload the DLL once its devices are gone (FreeLibrary), while
// the thread still ends. from the first device on, the module stays
bool
enabled() {
  static const bool on = env::getEnvVar("MULLION_RESIDENCY_HEARTBEAT") != "0" && [] {
    HMODULE module;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&Beat), &module))
      return true;
    WARN("residency heartbeat: off, as its module cannot be kept loaded: ", GetLastError());
    return false;
  }();
  return on;
}

void
Beat() {
  env::setThreadName("mullion-residency-heartbeat");
  auto &s = state();
  std::unique_lock lock(s.mutex);
  bool kept = false;
  while (!s.watched.empty()) {
    s.changed.wait_for(lock, kPeriod, [&] { return s.watched.empty(); });
    if (s.watched.empty())
      break;
    auto idle = clock::now() - clock::time_point(clock::duration(last_submission.load(std::memory_order_relaxed)));
    // while the GPU is busy, the queues commit their sets' changes
    if (idle < kIdle) {
      kept = false;
      continue;
    }
    // while macOS is short of memory (memory::Governing), an idle game's memory is left for it to take
    bool governed = memory::Governing(), resident = idle <= kGiveUp && !governed;
    if (kept && !resident)
      TRACE_IN(Memory, "residency heartbeat: ",
               governed ? "macOS is short of memory, an idle game's memory is left to it"
                        : "idle for over 3 minutes, memory left to macOS");
    if (resident && !kept)
      TRACE_IN(Memory, "residency heartbeat: GPU idle, keeping ", s.watched.size(), " residency set(s) wired");
    kept = resident;
    // under the state's lock, so Forget waits for a set's owner to be done with it
    for (auto &[id, keep] : s.watched)
      keep(resident);
  }
  s.running = false;
}

} // namespace

uint64_t
Watch(std::function<void(bool)> keep_resident) {
  if (!enabled())
    return 0;
  auto &s = state();
  std::lock_guard lock(s.mutex);
  if (!last_submission.load(std::memory_order_relaxed))
    Submitted();
  uint64_t id = ++s.next;
  s.watched.emplace(id, std::move(keep_resident));
  if (!s.running) {
    s.running = true;
    if (s.thread.joinable())
      s.thread.join();
    s.thread = mullion::thread(Beat);
  }
  return id;
}

void
Forget(uint64_t id) {
  if (!id)
    return;
  auto &s = state();
  std::lock_guard lock(s.mutex);
  s.watched.erase(id);
  s.changed.notify_all();
}

void
Submitted() {
  last_submission.store(clock::now().time_since_epoch().count(), std::memory_order_relaxed);
}

} // namespace mullion::heartbeat
