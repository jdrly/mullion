// contract: a wait for a fence is warned of once, when it is 150 ms old and still goes on, and never when it ended
// before; the waits behind a stall already warned of add no warning, and one that outlasts it gets its own; and the
// timer runs only while a wait needs it (d3d12_outstanding_waits.hpp)
#include "../../src/d3d12/d3d12_outstanding_waits.hpp"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace mullion;
using namespace std::chrono_literals;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

struct Fence {};
using Waits = OutstandingWaits<Fence>;
static const Waits::Clock::time_point start{};

struct Fixture {
  Waits waits;
  std::shared_ptr<Fence> fence = std::make_shared<Fence>();
  std::optional<Waits::Clock::duration> next;

  std::shared_ptr<void>
  Wait(uint64_t target, std::chrono::milliseconds at, bool sets_timer) {
    auto pending = std::make_shared<int>();
    EXPECT(waits.Add(fence, target, pending, start + at) == sets_timer);
    return pending;
  }
  auto
  Look(std::chrono::milliseconds at) {
    return waits.Look(start + at, next);
  }
};

static void
Threshold() {
  Fixture f;
  auto wait = f.Wait(7, 0ms, true);
  EXPECT(f.Look(149ms).empty() && f.next == 1ms);
  auto overdue = f.Look(150ms);
  EXPECT(overdue.size() == 1 && overdue[0].fence == f.fence && overdue[0].target == 7);
  EXPECT(overdue[0].waited == 150ms && overdue[0].waiters == 1);
  // once, and the timer rests
  EXPECT(!f.next && f.Look(1000ms).empty() && !f.next);
}

static void
Ended() {
  Fixture f;
  auto wait = f.Wait(1, 0ms, true);
  wait.reset();
  EXPECT(f.Look(150ms).empty() && !f.next);
  // the timer rests, so the next wait sets it, and one beside it does not
  auto first = f.Wait(2, 200ms, true), second = f.Wait(3, 260ms, false);
  first.reset();
  EXPECT(f.Look(350ms).empty() && f.next == 60ms);
  EXPECT(f.Look(410ms).size() == 1);
}

static void
OneStall() {
  Fixture f;
  auto first = f.Wait(5, 0ms, true), same = f.Wait(5, 10ms, false), later = f.Wait(6, 20ms, false);
  auto overdue = f.Look(160ms);
  EXPECT(overdue.size() == 1 && overdue[0].target == 5 && overdue[0].waiters == 3);
  EXPECT(f.Look(320ms).empty() && f.next);
  // the fence gets to 5, and not to 6
  first.reset(), same.reset();
  overdue = f.Look(470ms);
  EXPECT(overdue.size() == 1 && overdue[0].target == 6 && overdue[0].waited == 450ms && overdue[0].waiters == 1);
}

static void
OtherStalls() {
  Fixture f;
  // a value that never comes hides no stall of a lower one
  auto never = f.Wait(UINT64_MAX, 0ms, true);
  EXPECT(f.Look(150ms).size() == 1);
  auto wait = f.Wait(1, 200ms, true);
  EXPECT(f.Look(350ms).size() == 1);
  // nor does one fence's another's
  auto other = std::make_shared<Fence>();
  auto pending = std::make_shared<int>();
  EXPECT(f.waits.Add(other, 9, pending, start + 400ms));
  auto overdue = f.Look(550ms);
  EXPECT(overdue.size() == 1 && overdue[0].fence == other && overdue[0].waiters == 1);
  // a fence that is gone is not warned of, or kept
  overdue.clear();
  auto left = std::make_shared<int>();
  f.waits.Add(other, 8, left, start + 600ms);
  other.reset();
  EXPECT(f.Look(750ms).empty() && !f.next);
}

// with a clock and threads: a wait that goes on is warned of once while it does, and one that ends before kOverdue never.
// a loaded machine makes any sleep longer, so only the soonest of the warnings has to be on time
static void
Real() {
  Waits waits;
  auto fence = std::make_shared<Fence>();
  std::atomic_bool stop = false, set = false;
  std::array<std::atomic<int>, 21> warned{};
  auto soonest = std::chrono::milliseconds::max();
  std::thread timer([&] {
    std::optional<Waits::Clock::duration> next;
    while (!stop) {
      if (!next && !set.exchange(false)) {
        std::this_thread::sleep_for(1ms);
        continue;
      }
      std::this_thread::sleep_for(next.value_or(Waits::kOverdue));
      for (auto &overdue : waits.Look(Waits::Clock::now(), next)) {
        soonest = std::min(soonest, overdue.waited);
        warned[overdue.target]++;
      }
    }
  });
  auto wait = [&](uint64_t target, std::chrono::milliseconds time, bool until_warned) {
    auto pending = std::make_shared<int>();
    auto began = Waits::Clock::now();
    if (waits.Add(fence, target, pending, began))
      set = true;
    std::this_thread::sleep_for(time);
    while (until_warned && !warned[target] && Waits::Clock::now() - began < 10s)
      std::this_thread::sleep_for(1ms);
    pending.reset();
    return Waits::Clock::now() - began;
  };
  std::vector<uint64_t> brief;
  for (uint64_t target = 1; target <= 20; target += 2) {
    wait(target, 220ms, true);
    EXPECT(warned[target] == 1);
    if (wait(target + 1, 100ms, false) < Waits::kOverdue)
      brief.push_back(target + 1);
  }
  stop = true;
  timer.join();
  for (uint64_t target = 1; target <= 20; target += 2)
    EXPECT(warned[target] == 1);
  for (auto target : brief)
    EXPECT(!warned[target]);
  EXPECT(!brief.empty() && soonest < 200ms);
}

static void
Cost() {
  Waits waits;
  auto fence = std::make_shared<Fence>();
  constexpr int kWaits = 100000;
  auto began = Waits::Clock::now();
  std::optional<Waits::Clock::duration> next;
  for (int i = 0; i < kWaits; i++) {
    waits.Add(fence, i, std::make_shared<int>(), Waits::Clock::now());
    if (i % 1000 == 999)
      waits.Look(Waits::Clock::now(), next);
  }
  std::printf("%.0f ns a wait\n", std::chrono::duration<double, std::nano>(Waits::Clock::now() - began).count() / kWaits);
}

int
main() {
  Threshold();
  Ended();
  OneStall();
  OtherStalls();
  Real();
  Cost();
  std::printf("passed\n");
}
