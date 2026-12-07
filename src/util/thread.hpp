/*
 * This file is part of DXMT, Copyright (c) 2023 Feifan He
 *
 * Derived from a part of DXVK (originally under zlib License),
 * Copyright (c) 2017 Philip Rebohle
 * Copyright (c) 2019 Joshua Ashton
 *
 * See <https://github.com/doitsujin/dxvk/blob/master/LICENSE>
 */

#pragma once

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <ratio>
#include <shared_mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <unknwn.h>

#include "util_error.hpp"


#include "./rc/util_rc.hpp"
#include "./rc/util_rc_ptr.hpp"

namespace mullion {

/**
 * \brief Thread priority
 */
enum class ThreadPriority : int32_t {
  Normal,
  Lowest,
};

namespace detail {

// Win32 INFINITE is 0xFFFFFFFFu; finite sleeps stay below it so a long wait never becomes infinite.
inline constexpr uint32_t kMaxWaitMs = 0xFFFFFFFEu;

template <typename TargetPeriod, typename Rep, typename Period>
inline uint64_t
duration_to_ticks_ceil_clamped(const std::chrono::duration<Rep, Period> &timeout, uint64_t max_ticks) {
  if (max_ticks == 0 || !(timeout > std::chrono::duration<Rep, Period>::zero()))
    return 0u;

  if constexpr (std::is_floating_point_v<Rep>) {
    const Rep ticks = std::chrono::duration_cast<std::chrono::duration<Rep, TargetPeriod>>(timeout).count();
    const Rep ceiled = std::ceil(ticks);
    if (ceiled < Rep(1))
      return 1u;
    if (!(ceiled < static_cast<Rep>(max_ticks)))
      return max_ticks;
    const uint64_t result = static_cast<uint64_t>(ceiled);
    return result > max_ticks ? max_ticks : result;
  } else {
    using Ratio = std::ratio_divide<Period, TargetPeriod>;
    constexpr uint64_t kNum = static_cast<uint64_t>(Ratio::num);
    constexpr uint64_t kDen = static_cast<uint64_t>(Ratio::den);
    const uint64_t count = static_cast<uint64_t>(timeout.count());

    if constexpr (kDen == 1) {
      if (count > max_ticks / kNum)
        return max_ticks;
      const uint64_t ticks = count * kNum;
      return ticks >= max_ticks ? max_ticks : ticks;
    } else {
      const uint64_t q = count / kDen;
      const uint64_t r = count % kDen;
      if (q > max_ticks / kNum)
        return max_ticks;
      const uint64_t whole = q * kNum;
      if (whole >= max_ticks)
        return max_ticks;
      if (r == 0)
        return whole;

      const uint64_t rem = max_ticks - whole;
      uint64_t frac = 0;
      if constexpr (kNum == 1) {
        frac = 1;
      } else if (r <= (std::numeric_limits<uint64_t>::max() - (kDen - 1)) / kNum) {
        frac = (r * kNum + (kDen - 1)) / kDen;
      } else {
        auto mul64 = [](uint64_t a, uint64_t b, uint64_t &hi, uint64_t &lo) {
          const uint64_t a0 = a & 0xFFFFFFFFu, a1 = a >> 32;
          const uint64_t b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
          const uint64_t p0 = a0 * b0;
          const uint64_t p1 = a0 * b1;
          const uint64_t p2 = a1 * b0;
          const uint64_t p3 = a1 * b1;
          const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFu) + (p2 & 0xFFFFFFFFu);
          hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
          lo = (mid << 32) | (p0 & 0xFFFFFFFFu);
        };
        uint64_t target_hi = 0, target_lo = 0;
        mul64(r, kNum, target_hi, target_lo);
        uint64_t lo_k = 1, hi_k = rem;
        while (lo_k < hi_k) {
          const uint64_t mid = lo_k + (hi_k - lo_k) / 2;
          uint64_t prod_hi = 0, prod_lo = 0;
          mul64(mid, kDen, prod_hi, prod_lo);
          if (prod_hi > target_hi || (prod_hi == target_hi && prod_lo >= target_lo))
            hi_k = mid;
          else
            lo_k = mid + 1;
        }
        frac = lo_k;
      }
      return frac >= rem ? max_ticks : whole + frac;
    }
  }
}

template <typename Rep, typename Period>
inline uint32_t
timeout_to_win32_ms(const std::chrono::duration<Rep, Period> &timeout) {
  return static_cast<uint32_t>(duration_to_ticks_ceil_clamped<std::milli>(timeout, kMaxWaitMs));
}

template <typename Clock, typename Rep, typename Period>
inline typename Clock::time_point
deadline_after(typename Clock::time_point now, const std::chrono::duration<Rep, Period> &timeout) {
  using ClockDur = typename Clock::duration;
  using ClockRep = typename Clock::rep;
  using ClockPeriod = typename Clock::period;
  static_assert(std::is_integral_v<ClockRep>, "deadline_after requires an integral clock representation");

  if (!(timeout > std::chrono::duration<Rep, Period>::zero()))
    return now;

  const ClockDur max_delta =
      now.time_since_epoch() < ClockDur::zero() ? ClockDur::max() : (Clock::time_point::max() - now);
  const uint64_t max_ticks = static_cast<uint64_t>(max_delta.count());
  const uint64_t ticks = duration_to_ticks_ceil_clamped<ClockPeriod>(timeout, max_ticks);
  return now + ClockDur(static_cast<ClockRep>(ticks));
}

template <typename Clock, typename Duration>
inline uint32_t
time_until_win32_ms(typename Clock::time_point now, const std::chrono::time_point<Clock, Duration> &time) {
  using CommonDur = std::common_type_t<typename Clock::duration, Duration>;
  using Rep = typename CommonDur::rep;

  if constexpr (std::is_integral_v<Rep> && std::is_integral_v<typename Duration::rep>) {
    using TimeScale = std::ratio_divide<typename Duration::period, typename CommonDur::period>;
    static_assert(TimeScale::den == 1);
    if constexpr (TimeScale::num > 1) {
      const auto t_count = time.time_since_epoch().count();
      if (std::cmp_greater(t_count, std::numeric_limits<Rep>::max() / TimeScale::num))
        return timeout_to_win32_ms(CommonDur::max());
      if constexpr (std::is_signed_v<typename Duration::rep>) {
        if (std::cmp_less(t_count, std::numeric_limits<Rep>::min() / TimeScale::num))
          return 0u;
      }
    }
  }

  const auto now_c = std::chrono::time_point_cast<CommonDur>(now);
  const auto time_c = std::chrono::time_point_cast<CommonDur>(time);
  if (!(now_c < time_c))
    return 0u;

  if constexpr (std::is_integral_v<Rep> && std::is_signed_v<Rep>) {
    const Rep now_count = now_c.time_since_epoch().count();
    const Rep time_count = time_c.time_since_epoch().count();
    if (now_count < 0 && time_count > std::numeric_limits<Rep>::max() + now_count)
      return timeout_to_win32_ms(CommonDur::max());
  }
  return timeout_to_win32_ms(time_c - now_c);
}

// sleeps at most once so callers (including predicate loops) re-check their condition before waiting again,
// and reports timeout only once Clock::now() reaches time (C++20 [thread.condition.condvar]).
template <typename Clock, typename Duration, typename SleepMs>
inline std::cv_status
wait_until_ms(const std::chrono::time_point<Clock, Duration> &time, SleepMs &&sleep_ms) {
  const uint32_t ms = time_until_win32_ms<Clock>(Clock::now(), time);
  if (ms == 0)
    return std::cv_status::timeout;
  if (sleep_ms(ms))
    return std::cv_status::no_timeout;
  return time_until_win32_ms<Clock>(Clock::now(), time) == 0 ? std::cv_status::timeout
                                                             : std::cv_status::no_timeout;
}

template <typename Clock, typename Duration, typename Predicate, typename SleepMs>
inline bool
wait_until_ms(const std::chrono::time_point<Clock, Duration> &time, Predicate &&pred, SleepMs &&sleep_ms) {
  while (!pred()) {
    if (wait_until_ms(time, sleep_ms) == std::cv_status::timeout)
      return pred();
  }
  return true;
}

template <typename Clock, typename Rep, typename Period, typename SleepMs>
inline std::cv_status
wait_for_ms(const std::chrono::duration<Rep, Period> &timeout, SleepMs &&sleep_ms) {
  if (!(timeout > std::chrono::duration<Rep, Period>::zero()))
    return std::cv_status::timeout;
  return wait_until_ms(deadline_after<Clock>(Clock::now(), timeout), std::forward<SleepMs>(sleep_ms));
}

template <typename Clock, typename Rep, typename Period, typename Predicate, typename SleepMs>
inline bool
wait_for_ms(const std::chrono::duration<Rep, Period> &timeout, Predicate &&pred, SleepMs &&sleep_ms) {
  if (pred())
    return true;
  if (!(timeout > std::chrono::duration<Rep, Period>::zero()))
    return false;
  const auto deadline = deadline_after<Clock>(Clock::now(), timeout);
  do {
    if (wait_until_ms(deadline, sleep_ms) == std::cv_status::timeout)
      return pred();
  } while (!pred());
  return true;
}

} // namespace detail

#ifdef _WIN32
static_assert(detail::kMaxWaitMs == static_cast<DWORD>(INFINITE) - 1, "kMaxWaitMs must be INFINITE - 1");
/**
 * \brief Thread helper class
 *
 * This is needed mostly  for winelib builds. Wine needs to setup each thread
 * that calls Windows APIs. It means that in winelib builds, we can't let
 * standard C++ library create threads and need to use Wine for that instead. We
 * use a thin wrapper around Windows thread functions so that the rest of code
 * just has to use mullion::thread class instead of std::thread.
 */
class ThreadFn : public RcObject {
  using Proc = std::function<void()>;

public:
  ThreadFn(Proc &&proc) : m_proc(std::move(proc)) {
    // Reference for the thread function
    this->incRef();

    m_handle = ::CreateThread(nullptr, 0x100000, ThreadFn::threadProc, this,
                              STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);

    if (m_handle == nullptr)
      throw MTLD3DError("Failed to create thread");
  }

  ~ThreadFn() {
    if (this->joinable())
      std::terminate();
  }

  void detach() {
    ::CloseHandle(m_handle);
    m_handle = nullptr;
  }

  void join() {
    if (::WaitForSingleObjectEx(m_handle, INFINITE, FALSE) == WAIT_FAILED)
      throw MTLD3DError("Failed to join thread");
    this->detach();
  }

  bool joinable() const { return m_handle != nullptr; }

  void set_priority(ThreadPriority priority) {
    int32_t value;
    switch (priority) {
    default:
    case ThreadPriority::Normal:
      value = THREAD_PRIORITY_NORMAL;
      break;
    case ThreadPriority::Lowest:
      value = THREAD_PRIORITY_LOWEST;
      break;
    }
    ::SetThreadPriority(m_handle, int32_t(value));
  }

private:
  Proc m_proc;
  HANDLE m_handle;

  static DWORD WINAPI threadProc(void *arg) {
    auto thread = reinterpret_cast<ThreadFn *>(arg);
    thread->m_proc();
    thread->decRef();
    return 0;
  }
};

/**
 * \brief RAII thread wrapper
 *
 * Wrapper for \c ThreadFn that can be used
 * as a drop-in replacement for \c std::thread.
 */
class thread {

public:
  thread() {}

  explicit thread(std::function<void()> &&func)
      : m_thread(new ThreadFn(std::move(func))) {}

  thread(thread &&other) : m_thread(std::move(other.m_thread)) {}

  thread &operator=(thread &&other) {
    m_thread = std::move(other.m_thread);
    return *this;
  }

  void detach() { m_thread->detach(); }

  void join() { m_thread->join(); }

  bool joinable() const { return m_thread != nullptr && m_thread->joinable(); }

  void set_priority(ThreadPriority priority) {
    m_thread->set_priority(priority);
  }

  static uint32_t hardware_concurrency() {
    SYSTEM_INFO info = {};
    ::GetSystemInfo(&info);
    return info.dwNumberOfProcessors;
  }

private:
  Rc<ThreadFn> m_thread;
};

namespace this_thread {
inline void yield() { SwitchToThread(); }

inline uint32_t get_id() { return uint32_t(GetCurrentThreadId()); }

bool isInModuleDetachment();
} // namespace this_thread

/**
 * \brief SRW-based mutex implementation
 *
 * Drop-in replacement for \c std::mutex that uses Win32
 * SRW locks, which are implemented with \c futex in wine.
 */
class mutex {

public:
  using native_handle_type = PSRWLOCK;

  mutex() {}

  mutex(const mutex &) = delete;
  mutex &operator=(const mutex &) = delete;

  void lock() { AcquireSRWLockExclusive(&m_lock); }

  void unlock() { ReleaseSRWLockExclusive(&m_lock); }

  bool try_lock() { return TryAcquireSRWLockExclusive(&m_lock); }

  native_handle_type native_handle() { return &m_lock; }

private:
  SRWLOCK m_lock = SRWLOCK_INIT;
};

/**
 * \brief SRW-based shared mutex implementation
 */
class shared_mutex {

public:
  using native_handle_type = PSRWLOCK;

  shared_mutex() {}

  shared_mutex(const shared_mutex &) = delete;
  shared_mutex &operator=(const shared_mutex &) = delete;

  void lock() { AcquireSRWLockExclusive(&m_lock); }

  void lock_shared() { AcquireSRWLockShared(&m_lock); }

  void unlock() { ReleaseSRWLockExclusive(&m_lock); }

  void unlock_shared() { ReleaseSRWLockShared(&m_lock); }

  bool try_lock() { return TryAcquireSRWLockExclusive(&m_lock); }

  bool try_lock_shared() { return TryAcquireSRWLockShared(&m_lock); }

  native_handle_type native_handle() { return &m_lock; }

private:
  SRWLOCK m_lock = SRWLOCK_INIT;
};

/**
 * \brief Recursive mutex implementation
 *
 * Drop-in replacement for \c std::recursive_mutex that
 * uses Win32 critical sections.
 */
class recursive_mutex {

public:
  using native_handle_type = PCRITICAL_SECTION;

  recursive_mutex() { InitializeCriticalSection(&m_lock); }

  ~recursive_mutex() { DeleteCriticalSection(&m_lock); }

  recursive_mutex(const recursive_mutex &) = delete;
  recursive_mutex &operator=(const recursive_mutex &) = delete;

  void lock() { EnterCriticalSection(&m_lock); }

  void unlock() { LeaveCriticalSection(&m_lock); }

  bool try_lock() { return TryEnterCriticalSection(&m_lock); }

  native_handle_type native_handle() { return &m_lock; }

private:
  CRITICAL_SECTION m_lock;
};

/**
 * \brief SRW-based condition variable implementation
 *
 * Drop-in replacement for \c std::condition_variable that
 * uses Win32 condition variables on SRW locks.
 */
class condition_variable {

public:
  using native_handle_type = PCONDITION_VARIABLE;

  condition_variable() { InitializeConditionVariable(&m_cond); }

  condition_variable(condition_variable &) = delete;

  condition_variable &operator=(condition_variable &) = delete;

  void notify_one() { WakeConditionVariable(&m_cond); }

  void notify_all() { WakeAllConditionVariable(&m_cond); }

  void wait(std::unique_lock<mullion::mutex> &lock) {
    auto srw = lock.mutex()->native_handle();
    SleepConditionVariableSRW(&m_cond, srw, INFINITE, 0);
  }

  template <typename Predicate>
  void wait(std::unique_lock<mullion::mutex> &lock, Predicate pred) {
    while (!pred())
      wait(lock);
  }

  template <typename Clock, typename Duration>
  std::cv_status
  wait_until(std::unique_lock<mullion::mutex> &lock,
             const std::chrono::time_point<Clock, Duration> &time) {
    auto srw = lock.mutex()->native_handle();
    return detail::wait_until_ms(time, [&](uint32_t ms) {
      return SleepConditionVariableSRW(&m_cond, srw, static_cast<DWORD>(ms), 0) != 0;
    });
  }

  template <typename Clock, typename Duration, typename Predicate>
  bool wait_until(std::unique_lock<mullion::mutex> &lock,
                  const std::chrono::time_point<Clock, Duration> &time,
                  Predicate pred) {
    auto srw = lock.mutex()->native_handle();
    return detail::wait_until_ms(time, pred, [&](uint32_t ms) {
      return SleepConditionVariableSRW(&m_cond, srw, static_cast<DWORD>(ms), 0) != 0;
    });
  }

  template <typename Rep, typename Period>
  std::cv_status wait_for(std::unique_lock<mullion::mutex> &lock,
                          const std::chrono::duration<Rep, Period> &timeout) {
    auto srw = lock.mutex()->native_handle();
    return detail::wait_for_ms<std::chrono::steady_clock>(timeout, [&](uint32_t ms) {
      return SleepConditionVariableSRW(&m_cond, srw, static_cast<DWORD>(ms), 0) != 0;
    });
  }

  template <typename Rep, typename Period, typename Predicate>
  bool wait_for(std::unique_lock<mullion::mutex> &lock,
                const std::chrono::duration<Rep, Period> &timeout,
                Predicate pred) {
    auto srw = lock.mutex()->native_handle();
    return detail::wait_for_ms<std::chrono::steady_clock>(timeout, pred, [&](uint32_t ms) {
      return SleepConditionVariableSRW(&m_cond, srw, static_cast<DWORD>(ms), 0) != 0;
    });
  }

  native_handle_type native_handle() { return &m_cond; }

private:
  CONDITION_VARIABLE m_cond;
};

#else
class thread : public std::thread {
public:
  using std::thread::thread;

  void set_priority(ThreadPriority priority) {
    ::sched_param param = {};
    int32_t policy;
    switch (priority) {
    default:
    case ThreadPriority::Normal:
      policy = SCHED_OTHER;
      break;
    case ThreadPriority::Lowest:
#ifdef __APPLE__
      policy = SCHED_FIFO; /* No SCHED_IDLE on macOS */
#else
      policy = SCHED_IDLE;
#endif
      break;
    }
    ::pthread_setschedparam(this->native_handle(), policy, &param);
  }
};

using mutex = std::mutex;
using shared_mutex = std::shared_mutex;
using recursive_mutex = std::recursive_mutex;
using condition_variable = std::condition_variable;

namespace this_thread {
inline void yield() { std::this_thread::yield(); }

uint32_t get_id();

inline bool isInModuleDetachment() { return false; }
} // namespace this_thread
#endif

struct null_mutex {
  void lock() {}
  void unlock() noexcept {}
  bool try_lock() { return true; }
};

} // namespace mullion
