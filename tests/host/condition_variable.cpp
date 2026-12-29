// contract: a timed wait of mullion::condition_variable ends when its condition holds or its time has come, as
// std::condition_variable's does ([thread.condition.condvar]), whatever wakes the thread between: "Condition variables
// are subject to spurious wakeups" (SleepConditionVariableSRW). the class is thread.hpp's Windows branch, over a fake
// Win32 whose every timed sleep is back early, with success and nothing notified, as Wine's is at any alert
#include <windows.h>
#include <unknwn.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <thread>

struct SRWLOCK {
  std::shared_mutex mutex;
};
using PSRWLOCK = SRWLOCK *;
#define SRWLOCK_INIT {}
static void AcquireSRWLockExclusive(PSRWLOCK lock) { lock->mutex.lock(); }
static void ReleaseSRWLockExclusive(PSRWLOCK lock) { lock->mutex.unlock(); }
[[maybe_unused]] static bool TryAcquireSRWLockExclusive(PSRWLOCK lock) { return lock->mutex.try_lock(); }
[[maybe_unused]] static void AcquireSRWLockShared(PSRWLOCK lock) { lock->mutex.lock_shared(); }
[[maybe_unused]] static void ReleaseSRWLockShared(PSRWLOCK lock) { lock->mutex.unlock_shared(); }
[[maybe_unused]] static bool TryAcquireSRWLockShared(PSRWLOCK lock) { return lock->mutex.try_lock_shared(); }

using CONDITION_VARIABLE = std::condition_variable_any;
using PCONDITION_VARIABLE = CONDITION_VARIABLE *;
#undef INFINITE
#define INFINITE 0xffffffffu
static constexpr DWORD kEarly = 5;
static std::atomic<int> sleeps, early;
static void InitializeConditionVariable(PCONDITION_VARIABLE) {}
[[maybe_unused]] static void WakeConditionVariable(PCONDITION_VARIABLE changed) { changed->notify_one(); }
static void WakeAllConditionVariable(PCONDITION_VARIABLE changed) { changed->notify_all(); }
static bool
SleepConditionVariableSRW(PCONDITION_VARIABLE changed, PSRWLOCK lock, DWORD ms, ULONG) {
  sleeps++;
  if (ms == INFINITE) {
    changed->wait(lock->mutex);
    return true;
  }
  if (changed->wait_for(lock->mutex, std::chrono::milliseconds(std::min(ms, kEarly))) == std::cv_status::no_timeout)
    return true;
  if (ms <= kEarly)
    return false;
  early++;
  return true;
}

// what the rest of the branch names, which nothing here calls
struct CRITICAL_SECTION {};
using PCRITICAL_SECTION = CRITICAL_SECTION *;
struct SYSTEM_INFO {
  DWORD dwNumberOfProcessors;
};
enum { STACK_SIZE_PARAM_IS_A_RESERVATION, THREAD_PRIORITY_NORMAL, THREAD_PRIORITY_LOWEST };
void InitializeCriticalSection(PCRITICAL_SECTION);
void DeleteCriticalSection(PCRITICAL_SECTION);
void EnterCriticalSection(PCRITICAL_SECTION);
void LeaveCriticalSection(PCRITICAL_SECTION);
bool TryEnterCriticalSection(PCRITICAL_SECTION);
HANDLE CreateThread(void *, size_t, DWORD (*)(void *), void *, DWORD, DWORD *);
BOOL CloseHandle(HANDLE);
DWORD WaitForSingleObjectEx(HANDLE, DWORD, BOOL);
BOOL SetThreadPriority(HANDLE, int);
void GetSystemInfo(SYSTEM_INFO *);
BOOL SwitchToThread();
DWORD GetCurrentThreadId();

// the system's headers, included above, must not see it
#define _WIN32 1
#include "../../src/util/thread.hpp"
#undef _WIN32

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)

int
main() {
  mullion::mutex mutex;
  mullion::condition_variable changed;
  std::unique_lock lock(mutex);

  // nothing is notified: a timeout only once the time has come
  auto began = Clock::now();
  EXPECT(!changed.wait_for(lock, 60ms, [] { return false; }));
  EXPECT(Clock::now() - began >= 60ms && early > 1);
  began = Clock::now(), early = 0;
  EXPECT(!changed.wait_until(lock, began + 60ms, [] { return false; }));
  EXPECT(Clock::now() - began >= 60ms && early > 1);

  // without a condition the caller looks for itself, and is told which it was
  auto time = Clock::now() + 60ms;
  EXPECT(changed.wait_until(lock, time) == std::cv_status::no_timeout && Clock::now() < time);
  while (changed.wait_until(lock, time) == std::cv_status::no_timeout)
    ;
  EXPECT(Clock::now() >= time);
  EXPECT(changed.wait_until(lock, time) == std::cv_status::timeout);

  // the part of a millisecond that is left is slept, not spun
  sleeps = 0;
  EXPECT(!changed.wait_for(lock, 1500us, [] { return false; }));
  EXPECT(sleeps >= 1 && sleeps <= 3);

  // a time that has come still looks at the condition, and one that holds waits for nothing
  sleeps = 0;
  EXPECT(changed.wait_for(lock, 0ms, [] { return true; }) && !changed.wait_for(lock, 0ms, [] { return false; }));
  EXPECT(changed.wait_until(lock, time, [] { return true; }) && changed.wait_for(lock, 1h, [] { return true; }));
  EXPECT(sleeps == 0);

  // the condition comes true on another thread, after early wakeups
  bool ready = false;
  early = 0, began = Clock::now();
  std::thread notifier([&] {
    std::this_thread::sleep_for(30ms);
    std::lock_guard lock(mutex);
    ready = true;
    changed.notify_all();
  });
  EXPECT(changed.wait_for(lock, 20s, [&] { return ready; }));
  EXPECT(early > 0 && Clock::now() - began < 10s);
  lock.unlock();
  notifier.join();

  // and one that watches as the queue's watch for a stuck command buffer does: each is done in time, none is reported
  uint64_t watched = 0;
  bool stop = false;
  int reported = 0;
  std::thread watch([&] {
    std::unique_lock lock(mutex);
    while (!stop)
      if (auto seq = watched; !changed.wait_for(lock, 5s, [&] { return stop || watched != seq; }))
        reported++;
  });
  for (int i = 0; i < 8; i++) {
    std::this_thread::sleep_for(12ms);
    std::lock_guard lock(mutex);
    watched++;
    changed.notify_all();
  }
  {
    std::lock_guard lock(mutex);
    stop = true;
    changed.notify_all();
  }
  watch.join();
  EXPECT(reported == 0);
  std::puts("passed");
}
