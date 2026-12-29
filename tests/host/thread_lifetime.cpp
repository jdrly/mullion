// contract: mullion::thread frees what it runs once both the thread and its owner are done with it, whichever is last,
// as std::thread does ([thread.thread.constr]). the class is thread.hpp's Windows branch, over a fake Win32 whose
// threads can end before CreateThread returns
#include <windows.h>
#include <unknwn.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>

enum { STACK_SIZE_PARAM_IS_A_RESERVATION, THREAD_PRIORITY_NORMAL, THREAD_PRIORITY_LOWEST };
#undef INFINITE
#define INFINITE 0xffffffffu
#undef WAIT_FAILED
#define WAIT_FAILED 0xffffffffu

static enum { Runs, EndsFirst, Fails } next;
static std::atomic<int> handles;
struct Handle {
  std::shared_future<void> ended;
};
static HANDLE
CreateThread(void *, size_t, DWORD (*proc)(void *), void *arg, DWORD, DWORD *) {
  if (next == Fails)
    return nullptr;
  std::promise<void> end;
  auto handle = new Handle{end.get_future().share()};
  handles++;
  std::thread([proc, arg, end = std::move(end)]() mutable {
    proc(arg);
    end.set_value();
  }).detach();
  if (next == EndsFirst)
    handle->ended.wait();
  return handle;
}
static BOOL
CloseHandle(HANDLE handle) {
  delete static_cast<Handle *>(handle);
  handles--;
  return true;
}
static DWORD
WaitForSingleObjectEx(HANDLE handle, DWORD, BOOL) {
  static_cast<Handle *>(handle)->ended.wait();
  return 0;
}

// what the rest of the branch names, which nothing here calls
struct SRWLOCK {};
using PSRWLOCK = SRWLOCK *;
#define SRWLOCK_INIT {}
void AcquireSRWLockExclusive(PSRWLOCK);
void ReleaseSRWLockExclusive(PSRWLOCK);
bool TryAcquireSRWLockExclusive(PSRWLOCK);
void AcquireSRWLockShared(PSRWLOCK);
void ReleaseSRWLockShared(PSRWLOCK);
bool TryAcquireSRWLockShared(PSRWLOCK);
struct CONDITION_VARIABLE {};
using PCONDITION_VARIABLE = CONDITION_VARIABLE *;
void InitializeConditionVariable(PCONDITION_VARIABLE);
void WakeConditionVariable(PCONDITION_VARIABLE);
void WakeAllConditionVariable(PCONDITION_VARIABLE);
bool SleepConditionVariableSRW(PCONDITION_VARIABLE, PSRWLOCK, DWORD, ULONG);
struct CRITICAL_SECTION {};
using PCRITICAL_SECTION = CRITICAL_SECTION *;
void InitializeCriticalSection(PCRITICAL_SECTION);
void DeleteCriticalSection(PCRITICAL_SECTION);
void EnterCriticalSection(PCRITICAL_SECTION);
void LeaveCriticalSection(PCRITICAL_SECTION);
bool TryEnterCriticalSection(PCRITICAL_SECTION);
struct SYSTEM_INFO {
  DWORD dwNumberOfProcessors;
};
BOOL SetThreadPriority(HANDLE, int);
void GetSystemInfo(SYSTEM_INFO *);
BOOL SwitchToThread();
DWORD GetCurrentThreadId();

// the system's headers, included above, must not see it
#define _WIN32 1
#include "../../src/util/thread.hpp"
#undef _WIN32

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  return std::printf("failed: line %d: %s\n", __LINE__, #what), 1

// a closure's capture says when the closure is destroyed
struct Closure {
  std::promise<void> destroyed;
  ~Closure() { destroyed.set_value(); }
};

static bool
Destroyed(std::future<void> &closure) {
  return closure.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
}

int
main() {
  std::atomic<int> ran = 0;
  auto make = [&](std::future<void> &destroyed, std::shared_future<void> until) {
    auto closure = std::make_shared<Closure>();
    destroyed = closure->destroyed.get_future();
    return [&ran, closure, until] {
      if (until.valid())
        until.wait();
      ran++;
    };
  };

  for (auto order : {Runs, EndsFirst}) {
    next = order;
    // joined: the owner has the last reference
    std::future<void> destroyed;
    {
      mullion::thread thread(make(destroyed, {}));
      EXPECT(thread.joinable());
      thread.join();
      EXPECT(!thread.joinable());
    }
    EXPECT(Destroyed(destroyed));

    // detached, and one assigned over another that is joined
    mullion::thread(make(destroyed, {})).detach();
    EXPECT(Destroyed(destroyed));
    mullion::thread thread(make(destroyed, {}));
    thread.join();
    std::future<void> second;
    thread = mullion::thread(make(second, {}));
    EXPECT(Destroyed(destroyed));
    thread.join();
    thread = {};
    EXPECT(Destroyed(second));
  }

  // detached and still running: the thread has the last reference
  next = Runs;
  std::promise<void> go;
  std::future<void> destroyed;
  mullion::thread(make(destroyed, go.get_future().share())).detach();
  EXPECT(destroyed.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
  go.set_value();
  EXPECT(Destroyed(destroyed));
  EXPECT(ran == 9);

  // no thread was made: the error reaches the caller, and the closure goes
  next = Fails;
  bool thrown = false;
  try {
    mullion::thread thread(make(destroyed, {}));
  } catch (const mullion::MTLD3DError &) {
    thrown = true;
  }
  EXPECT(thrown && Destroyed(destroyed) && ran == 9 && handles == 0);
  std::puts("passed");
}
