// timed condition_variable waits (src/util/thread.hpp): duration-to-Win32-millisecond conversion,
// overflow-free deadline math, and C++20 [thread.condition.condvar] wait_until/wait_for semantics
// (positive time - now, non-positive timeout handling, sub-millisecond ceiling, clamping below Win32
// INFINITE, spurious-wakeup looping, and predicate re-check on timeout).
#include "thread.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <ratio>
#include <vector>

namespace {

struct FakeClock {
  using rep = int64_t;
  using period = std::nano;
  using duration = std::chrono::nanoseconds;
  using time_point = std::chrono::time_point<FakeClock>;
  static constexpr bool is_steady = true;

  static inline int64_t current_ns = 0;

  static time_point now() noexcept { return time_point(duration(current_ns)); }
};

unsigned g_failures = 0;
unsigned g_checks = 0;

void expect(bool ok, const char *expr, int line) {
  ++g_checks;
  if (!ok) {
    if (g_failures < 32)
      std::printf("failed at line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define CHECK(x) expect(static_cast<bool>(x), #x, __LINE__)

void test_timeout_to_win32_ms() {
  using namespace std::chrono;
  using mullion::detail::kMaxWaitMs;
  using mullion::detail::timeout_to_win32_ms;

  CHECK(kMaxWaitMs == 0xFFFFFFFEu);

  // non-positive and NaN durations never wrap to a large DWORD.
  CHECK(timeout_to_win32_ms(milliseconds(0)) == 0u);
  CHECK(timeout_to_win32_ms(milliseconds(-1)) == 0u);
  CHECK(timeout_to_win32_ms(milliseconds(-10)) == 0u);
  CHECK(timeout_to_win32_ms(nanoseconds(-1)) == 0u);
  CHECK(timeout_to_win32_ms(milliseconds::min()) == 0u);
  CHECK(timeout_to_win32_ms(nanoseconds::min()) == 0u);
  CHECK(timeout_to_win32_ms(seconds::min()) == 0u);
  CHECK(timeout_to_win32_ms(duration<double>(0.0)) == 0u);
  CHECK(timeout_to_win32_ms(duration<double>(-0.0)) == 0u);
  CHECK(timeout_to_win32_ms(duration<double>(-0.001)) == 0u);
  CHECK(timeout_to_win32_ms(duration<double>(-std::numeric_limits<double>::infinity())) == 0u);
  CHECK(timeout_to_win32_ms(duration<double>(std::numeric_limits<double>::quiet_NaN())) == 0u);

  // positive sub-millisecond durations round up to 1 ms instead of truncating to 0.
  CHECK(timeout_to_win32_ms(nanoseconds(1)) == 1u);
  CHECK(timeout_to_win32_ms(nanoseconds(999999)) == 1u);
  CHECK(timeout_to_win32_ms(microseconds(1)) == 1u);
  CHECK(timeout_to_win32_ms(microseconds(500)) == 1u);
  CHECK(timeout_to_win32_ms(microseconds(999)) == 1u);
  CHECK(timeout_to_win32_ms(duration<double, std::milli>(1e-9)) == 1u);
  CHECK(timeout_to_win32_ms(duration<double, std::pico>(std::numeric_limits<double>::denorm_min())) == 1u);
  CHECK(timeout_to_win32_ms(duration<int64_t, std::ratio<1, 3000>>(1)) == 1u);

  // exact and fractional millisecond boundaries.
  CHECK(timeout_to_win32_ms(nanoseconds(1000000)) == 1u);
  CHECK(timeout_to_win32_ms(nanoseconds(1000001)) == 2u);
  CHECK(timeout_to_win32_ms(microseconds(1000)) == 1u);
  CHECK(timeout_to_win32_ms(microseconds(1001)) == 2u);
  CHECK(timeout_to_win32_ms(milliseconds(1)) == 1u);
  CHECK(timeout_to_win32_ms(milliseconds(10)) == 10u);
  CHECK(timeout_to_win32_ms(seconds(1)) == 1000u);
  CHECK(timeout_to_win32_ms(duration<int64_t, std::ratio<3, 2000>>(1)) == 2u); // 1.5 ms -> 2 ms
  CHECK(timeout_to_win32_ms(duration<int64_t, std::ratio<3, 2000>>(2)) == 3u); // 3.0 ms -> 3 ms
  CHECK(timeout_to_win32_ms(duration<double>(0.001)) == 1u);
  CHECK(timeout_to_win32_ms(duration<double>(0.0015)) == 2u);
  CHECK(timeout_to_win32_ms(duration<uint32_t, std::milli>(5u)) == 5u);
  CHECK(timeout_to_win32_ms(duration<uint64_t, std::milli>(std::numeric_limits<uint64_t>::max())) == kMaxWaitMs);

  // large durations clamp to kMaxWaitMs (< Win32 INFINITE) without overflow or DWORD wraparound.
  CHECK(timeout_to_win32_ms(milliseconds(kMaxWaitMs - 1)) == kMaxWaitMs - 1);
  CHECK(timeout_to_win32_ms(milliseconds(kMaxWaitMs - 1) + nanoseconds(1)) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(milliseconds(kMaxWaitMs)) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(milliseconds(0xFFFFFFFFLL)) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(milliseconds(0x100000000LL)) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(milliseconds::max()) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(seconds::max()) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(hours::max()) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(nanoseconds::max()) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(duration<double>(1e30)) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(duration<double>(std::numeric_limits<double>::infinity())) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(duration<double, std::milli>(4294967293.0)) == 0xFFFFFFFDu);
  CHECK(timeout_to_win32_ms(duration<double, std::milli>(4294967293.5)) == kMaxWaitMs);
  CHECK(timeout_to_win32_ms(duration<double, std::milli>(4294967295.0)) == kMaxWaitMs);

  // arbitrary large rational ratio where r * kNum exceeds uint64_t (both clamped and unclamped).
  using LargeRatio = std::ratio<1000000000001LL, 1000000000003LL>;
  CHECK(timeout_to_win32_ms(duration<int64_t, LargeRatio>(1000000000000LL)) == kMaxWaitMs);
  using HugeOverflowRatio = std::ratio<2000000000001LL, 1000000000000000LL>; // (2e12 + 1) / 1e12 ms
  CHECK(timeout_to_win32_ms(duration<int64_t, HugeOverflowRatio>(500000000LL)) == 1000000001u);
  using LargeSubMsRatio = std::ratio<1000000001LL, 1000000003000LL>;
  CHECK(timeout_to_win32_ms(duration<int64_t, LargeSubMsRatio>(1000000000LL)) == 999999999u);
  CHECK(timeout_to_win32_ms(duration<int64_t, LargeSubMsRatio>(1000000001LL)) == 1000000000u);
  CHECK(timeout_to_win32_ms(duration<int64_t, LargeSubMsRatio>(1000000002LL)) == 1000000001u);
  CHECK(timeout_to_win32_ms(duration<int64_t, LargeSubMsRatio>(1000000003LL)) == 1000000001u);
}

void test_time_until_and_deadline() {
  using namespace std::chrono;
  using mullion::detail::deadline_after;
  using mullion::detail::kMaxWaitMs;
  using mullion::detail::time_until_win32_ms;

  const auto base = FakeClock::time_point(seconds(10));

  CHECK(time_until_win32_ms<FakeClock>(base, base) == 0u);
  CHECK(time_until_win32_ms<FakeClock>(base, base - milliseconds(1)) == 0u);
  CHECK(time_until_win32_ms<FakeClock>(base, base + milliseconds(1)) == 1u);
  CHECK(time_until_win32_ms<FakeClock>(base, base + milliseconds(10)) == 10u);
  CHECK(time_until_win32_ms<FakeClock>(base, base + nanoseconds(500)) == 1u);
  CHECK(time_until_win32_ms<FakeClock>(base, base + hours(24 * 60)) == kMaxWaitMs);

  // extreme time_points never trigger signed subtraction overflow.
  CHECK(time_until_win32_ms<FakeClock>(FakeClock::time_point(-seconds(100)), FakeClock::time_point::max()) ==
        kMaxWaitMs);
  CHECK(time_until_win32_ms<FakeClock>(base, FakeClock::time_point::min()) == 0u);

  // time_points with a different duration than Clock::duration.
  using MsTP = time_point<FakeClock, milliseconds>;
  using SecTP = time_point<FakeClock, seconds>;
  using DoubleTP = time_point<FakeClock, duration<double>>;
  CHECK(time_until_win32_ms<FakeClock>(FakeClock::time_point(nanoseconds(49500000)), MsTP(milliseconds(50))) == 1u);
  CHECK(time_until_win32_ms<FakeClock>(base, SecTP::max()) == kMaxWaitMs);
  CHECK(time_until_win32_ms<FakeClock>(base, SecTP::min()) == 0u);
  CHECK(time_until_win32_ms<FakeClock>(base, DoubleTP(duration<double>(10.0025))) == 3u);

  // deadline_after saturates cleanly without signed addition overflow.
  CHECK(deadline_after<FakeClock>(base, milliseconds(0)) == base);
  CHECK(deadline_after<FakeClock>(base, milliseconds(-5)) == base);
  CHECK(deadline_after<FakeClock>(base, duration<double>(std::numeric_limits<double>::quiet_NaN())) == base);
  CHECK(deadline_after<FakeClock>(base, microseconds(500)) == base + microseconds(500));
  CHECK(deadline_after<FakeClock>(base, duration<int64_t, std::pico>(1)) == base + nanoseconds(1));
  CHECK(deadline_after<FakeClock>(base, nanoseconds::max()) == FakeClock::time_point::max());
  CHECK(deadline_after<FakeClock>(base, seconds::max()) == FakeClock::time_point::max());
  CHECK(deadline_after<FakeClock>(base, duration<double>(std::numeric_limits<double>::infinity())) ==
        FakeClock::time_point::max());
  CHECK(deadline_after<FakeClock>(FakeClock::time_point::max(), milliseconds(10)) == FakeClock::time_point::max());
  CHECK(deadline_after<FakeClock>(FakeClock::time_point(-seconds(10)), nanoseconds::max()) ==
        FakeClock::time_point(-seconds(10)) + nanoseconds::max());
}

void test_wait_until_ms() {
  using namespace std::chrono;
  using mullion::detail::kMaxWaitMs;
  using mullion::detail::wait_until_ms;

  std::vector<uint32_t> sleeps;

  // past and equal deadlines return timeout without sleeping.
  FakeClock::current_ns = 1'000'000'000LL;
  sleeps.clear();
  auto status = wait_until_ms(FakeClock::now() - milliseconds(5), [&](uint32_t ms) {
    sleeps.push_back(ms);
    return false;
  });
  CHECK(status == std::cv_status::timeout && sleeps.empty());

  status = wait_until_ms(FakeClock::now(), [&](uint32_t ms) {
    sleeps.push_back(ms);
    return false;
  });
  CHECK(status == std::cv_status::timeout && sleeps.empty());

  // future +10ms and +1ms compute positive time - now (not wrapped negative or INFINITE).
  sleeps.clear();
  status = wait_until_ms(FakeClock::now() + milliseconds(10), [&](uint32_t ms) {
    sleeps.push_back(ms);
    FakeClock::current_ns += int64_t(ms) * 1'000'000LL;
    return false;
  });
  CHECK(status == std::cv_status::timeout && sleeps.size() == 1 && sleeps[0] == 10u);

  sleeps.clear();
  status = wait_until_ms(FakeClock::now() + milliseconds(1), [&](uint32_t ms) {
    sleeps.push_back(ms);
    FakeClock::current_ns += int64_t(ms) * 1'000'000LL;
    return false;
  });
  CHECK(status == std::cv_status::timeout && sleeps.size() == 1 && sleeps[0] == 1u);

  // sub-millisecond deadline sleeps 1 ms.
  sleeps.clear();
  status = wait_until_ms(FakeClock::now() + nanoseconds(500), [&](uint32_t ms) {
    sleeps.push_back(ms);
    FakeClock::current_ns += int64_t(ms) * 1'000'000LL;
    return false;
  });
  CHECK(status == std::cv_status::timeout && sleeps.size() == 1 && sleeps[0] == 1u);

  // early timeout before Clock::now() reaches deadline reports no_timeout so callers re-check state.
  sleeps.clear();
  status = wait_until_ms(FakeClock::now() + milliseconds(10), [&](uint32_t ms) {
    sleeps.push_back(ms);
    FakeClock::current_ns += 4'000'000LL;
    return false;
  });
  CHECK(status == std::cv_status::no_timeout && sleeps.size() == 1 && sleeps[0] == 10u);

  // wait > kMaxWaitMs clamps to kMaxWaitMs and does not falsely report timeout after the first chunk.
  sleeps.clear();
  const auto sixty_days = FakeClock::now() + hours(24 * 60);
  status = wait_until_ms(sixty_days, [&](uint32_t ms) {
    sleeps.push_back(ms);
    FakeClock::current_ns += int64_t(ms) * 1'000'000LL;
    return false;
  });
  CHECK(status == std::cv_status::no_timeout && sleeps.size() == 1 && sleeps[0] == kMaxWaitMs);

  // predicate overload: already satisfied does not sleep even for a past deadline.
  sleeps.clear();
  bool ok = wait_until_ms(
      FakeClock::now() - milliseconds(5), [] { return true; },
      [&](uint32_t ms) {
        sleeps.push_back(ms);
        return false;
      });
  CHECK(ok && sleeps.empty());

  // predicate overload: loops across spurious wakeups and early timeouts until pred holds or time expires.
  FakeClock::current_ns = 1'000'000'000LL;
  sleeps.clear();
  bool ready = false;
  int calls = 0;
  ok = wait_until_ms(
      FakeClock::now() + milliseconds(10), [&] { return ready; },
      [&](uint32_t ms) {
        sleeps.push_back(ms);
        ++calls;
        if (calls == 1) {
          FakeClock::current_ns += 3'000'000LL; // spurious wakeup at 3 ms
          return true;
        }
        if (calls == 2) {
          FakeClock::current_ns += 4'000'000LL; // early timeout at 7 ms
          return false;
        }
        FakeClock::current_ns += int64_t(ms) * 1'000'000LL; // timeout at 10 ms, pred flips concurrently
        ready = true;
        return false;
      });
  CHECK(ok && sleeps.size() == 3 && sleeps[0] == 10u && sleeps[1] == 7u && sleeps[2] == 3u);

  // predicate overload: multi-chunk (> kMaxWaitMs) wait checks pred between chunks before sleeping again.
  FakeClock::current_ns = 1'000'000'000LL;
  sleeps.clear();
  ready = false;
  ok = wait_until_ms(
      FakeClock::now() + hours(24 * 60), [&] { return ready; },
      [&](uint32_t ms) {
        sleeps.push_back(ms);
        FakeClock::current_ns += int64_t(ms) * 1'000'000LL;
        ready = true; // predicate became true during lock reacquisition after chunk 1
        return false;
      });
  CHECK(ok && sleeps.size() == 1 && sleeps[0] == kMaxWaitMs);

  // predicate overload: multi-chunk wait that stays false sleeps all chunks and returns false at deadline.
  FakeClock::current_ns = 1'000'000'000LL;
  sleeps.clear();
  const int64_t total_ms = int64_t(kMaxWaitMs) + 500;
  ok = wait_until_ms(
      FakeClock::now() + milliseconds(total_ms), [] { return false; },
      [&](uint32_t ms) {
        sleeps.push_back(ms);
        FakeClock::current_ns += int64_t(ms) * 1'000'000LL;
        return false;
      });
  CHECK(!ok && sleeps.size() == 2 && sleeps[0] == kMaxWaitMs && sleeps[1] == 500u);
}

void test_wait_for_ms() {
  using namespace std::chrono;
  using mullion::detail::kMaxWaitMs;
  using mullion::detail::wait_for_ms;

  std::vector<uint32_t> sleeps;
  FakeClock::current_ns = 5'000'000'000LL;

  // non-positive and NaN timeouts never sleep.
  for (auto bad : {milliseconds(-5), milliseconds(-1), milliseconds(0)}) {
    sleeps.clear();
    auto st = wait_for_ms<FakeClock>(bad, [&](uint32_t ms) {
      sleeps.push_back(ms);
      return true;
    });
    CHECK(st == std::cv_status::timeout && sleeps.empty());
  }
  sleeps.clear();
  CHECK(wait_for_ms<FakeClock>(duration<double>(std::numeric_limits<double>::quiet_NaN()), [&](uint32_t ms) {
          sleeps.push_back(ms);
          return true;
        }) == std::cv_status::timeout &&
        sleeps.empty());

  // sub-ms positive timeout ceils to 1 ms.
  sleeps.clear();
  auto st = wait_for_ms<FakeClock>(microseconds(500), [&](uint32_t ms) {
    sleeps.push_back(ms);
    FakeClock::current_ns += int64_t(ms) * 1'000'000LL;
    return false;
  });
  CHECK(st == std::cv_status::timeout && sleeps.size() == 1 && sleeps[0] == 1u);

  // overflow-prone huge timeout clamps to kMaxWaitMs without UB.
  sleeps.clear();
  st = wait_for_ms<FakeClock>(seconds::max(), [&](uint32_t ms) {
    sleeps.push_back(ms);
    return true;
  });
  CHECK(st == std::cv_status::no_timeout && sleeps.size() == 1 && sleeps[0] == kMaxWaitMs);

  // predicate overload: already true returns true even with negative timeout.
  sleeps.clear();
  CHECK(wait_for_ms<FakeClock>(
            milliseconds(-10), [] { return true; },
            [&](uint32_t ms) {
              sleeps.push_back(ms);
              return false;
            }) &&
        sleeps.empty());

  // predicate overload: false with non-positive timeout returns false without sleeping.
  sleeps.clear();
  CHECK(!wait_for_ms<FakeClock>(
            milliseconds(-10), [] { return false; },
            [&](uint32_t ms) {
              sleeps.push_back(ms);
              return true;
            }) &&
        sleeps.empty());

  // predicate overload: spurious wakeups count down against the original deadline.
  FakeClock::current_ns = 5'000'000'000LL;
  sleeps.clear();
  int calls = 0;
  bool ok = wait_for_ms<FakeClock>(
      milliseconds(20), [] { return false; },
      [&](uint32_t ms) {
        sleeps.push_back(ms);
        ++calls;
        if (calls == 1) {
          FakeClock::current_ns += 6'000'000LL;
          return true;
        }
        if (calls == 2) {
          FakeClock::current_ns += 5'000'000LL;
          return true;
        }
        FakeClock::current_ns += int64_t(ms) * 1'000'000LL;
        return false;
      });
  CHECK(!ok && sleeps.size() == 3 && sleeps[0] == 20u && sleeps[1] == 14u && sleeps[2] == 9u);
}

void test_host_condition_variable_smoke() {
  using namespace std::chrono;
  mullion::mutex mtx;
  mullion::condition_variable cv;
  std::unique_lock<mullion::mutex> lock(mtx);

  CHECK(cv.wait_until(lock, steady_clock::now() - milliseconds(1)) == std::cv_status::timeout);
  CHECK(cv.wait_for(lock, milliseconds(-1)) == std::cv_status::timeout);
  CHECK(!cv.wait_for(lock, milliseconds(0), [] { return false; }));
  CHECK(cv.wait_for(lock, milliseconds(-1), [] { return true; }));
}

} // namespace

int main() {
  test_timeout_to_win32_ms();
  test_time_until_and_deadline();
  test_wait_until_ms();
  test_wait_for_ms();
  test_host_condition_variable_smoke();
  std::printf("%s: %u of %u checks failed\n", g_failures ? "failed" : "passed", g_failures, g_checks);
  return g_failures != 0;
}
