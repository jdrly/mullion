// how presents are paced for Guild Wars 2 (mullion_gw2_pace.hpp), without a GPU, Windows or a clock: which present a
// frame gets and when it is to be shown, which frame intervals are kept by sleeping, the sleeps of a cadence, runs of
// presents without a drawable, and how a window in the background is limited. builds for the host:
//   g++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -Isrc/mullion tests/gw2/pace.cpp -o pace
//   ./pace
#include "mullion_gw2_pace.hpp"
#include <cfloat>
#include <cstdio>
#include <limits>
#include <random>
#include <string>

using namespace mullion;
using namespace mullion::gw2;

static unsigned failures = 0, checks = 0;

static void
expect(bool ok, const std::string &what) {
  checks++;
  if (!ok && failures++ < 32)
    printf("wrong: %s\n", what.c_str());
}

static bool
near(double a, double b) {
  return std::abs(a - b) < 1e-9;
}

constexpr PaceSwitches kOff{}, kPace{.pace = true}, kSync{.display_sync = true}, kBoth{true, true};
constexpr int64_t kMs = 1'000'000;

// the frame as the swap chain asks for it, with Mullion's own minimum duration (FrameDuration)
static FrameRequest
frame(unsigned interval, double mode, double screen, int cap = 0) {
  double duration = std::max(cap ? interval * 1.0 / cap : PaceToScreen(interval / mode, screen), cap ? 1.0 / cap : 0);
  return {interval, mode, screen, cap, duration};
}

static void
off() {
  for (unsigned interval = 0; interval <= 4; interval++)
    for (double rate : {30.0, 59.94, 60.0, 144.0, DBL_MAX})
      for (int cap : {0, 30, 50, 60}) {
        auto asked = frame(interval, rate, 60, cap);
        auto pacing = Pace(kOff, asked);
        expect(pacing.after == asked.duration && pacing.shown == asked.duration, "off: Mullion's own duration");
        expect(!pacing.limiter && !pacing.present.deadline && !pacing.present.display_sync &&
                   !pacing.present.relay_fences, "off: nothing else");
      }
}

static void
deadlines() {
  // one refresh of the screen, not of the mode
  expect(near(Pace(kBoth, frame(1, 60, 60)).present.deadline, 1 / 60.0), "a deadline of a 60 Hz refresh");
  expect(near(Pace(kBoth, frame(1, 120, 120)).present.deadline, 1 / 120.0), "a deadline of a 120 Hz refresh");
  expect(near(Pace(kPace, frame(0, 60, 144)).present.deadline, 1 / 144.0), "a deadline without a sync interval");
  // a deadline is never 0, endless or longer than a second, whatever the rates say
  const double odd[] = {0, -1, 0.001, 1e9, DBL_MAX, std::numeric_limits<double>::infinity(), std::nan("")};
  for (double mode : odd)
    for (double screen : odd)
      for (unsigned interval : {0u, 1u, 4u}) {
        auto pacing = Pace(kBoth, {interval, mode, screen, 0, interval / mode});
        expect(near(pacing.present.deadline, interval < 2 ? 1 / 60.0 : 0), "60 Hz is assumed for an unknown rate");
        expect(std::isfinite(pacing.after) && pacing.after >= 0 && pacing.after < 1, "a finite duration");
        expect(!pacing.limiter, "no limiter for an unknown rate");
      }
  // a mode of 0 Hz with only the deadline: no endless minimum duration
  auto zero = Pace(kPace, {1, 0, 60, 0, 1 / 0.0});
  expect(!zero.after && zero.present.display_sync && zero.present.deadline > 0, "a mode of 0 Hz");
  // a mode whose rate is unknown gives next to no minimum duration, which is none
  auto unknown = Pace(kPace, frame(1, DBL_MAX, 60));
  expect(!unknown.after && unknown.present.display_sync && unknown.present.deadline > 0, "a mode of an unknown rate");
  // a minimum duration has no deadline beside it
  for (auto &on : {kPace, kBoth})
    for (unsigned interval = 0; interval <= 4; interval++)
      for (int cap : {0, 20, 30, 50, 60, 90}) {
        auto pacing = Pace(on, frame(interval, 60, 60, cap));
        expect(!(pacing.after > 0) == (pacing.present.deadline > 0), "a minimum duration or a deadline");
        expect(!(pacing.after > 0 && pacing.limiter > 0), "a minimum duration or a limiter");
      }
  expect(!Pace(kSync, frame(1, 60, 60)).present.deadline, "no deadline without MULLION_PACE");
  expect(!Pace(kSync, frame(1, 60, 60)).present.relay_fences, "no relayed fences without MULLION_PACE");
}

static void
displaySync() {
  auto vsync = Pace(kSync, frame(1, 60, 60));
  expect(!vsync.after && vsync.present.display_sync && near(vsync.shown, 1 / 60.0), "one refresh is vsync alone");
  expect(!Pace(kSync, frame(1, 59.94, 60)).after, "59.94 Hz on 60 Hz is one refresh");
  for (unsigned n = 2; n <= 4; n++) {
    auto whole = Pace(kSync, frame(n, 60, 60));
    expect(near(whole.after, (n - 0.5) / 60) && near(whole.shown, n / 60.0), "whole refreshes, half of one short");
  }
  auto capped = Pace(kBoth, frame(1, 60, 60, 30));
  expect(near(capped.after, 1.5 / 60) && !capped.limiter, "30 fps on 60 Hz keeps the minimum duration");
  auto uncapped = Pace(kSync, frame(0, 60, 60));
  expect(!uncapped.present.display_sync && !uncapped.after, "no sync interval, no vsync");
  // a 60 Hz mode on a 144 Hz screen: without the limiter two whole refreshes, as PaceToScreen has it
  auto emulated = Pace(kSync, frame(1, 60, 144));
  expect(near(emulated.after, 1.5 / 144) && near(emulated.shown, 2 / 144.0), "2.4 refreshes are 2");
  expect(near(Pace(kSync, frame(1, 60, 165)).shown, 2 / 165.0), "2.75 refreshes are 2, never longer");
}

// presents frames of `work` ns through the cadence on a screen with vsync, and returns the refreshes of each
static double
framesPerSecond(double interval, int64_t work, double refresh, unsigned *shortest, unsigned *longest) {
  Cadence cadence;
  int64_t now = 1'000 * kMs, last = 0;
  const double period = 1e9 / refresh;
  const int frames = 600;
  int64_t first = 0;
  *shortest = ~0u, *longest = 0;
  for (int i = 0; i < frames; i++) {
    now += work;
    now += cadence.Step(now, int64_t(interval * 1e9));
    auto shown = int64_t(std::ceil(now / period));
    if (i == 1)
      first = shown;
    if (i > 1) {
      *shortest = std::min(*shortest, unsigned(shown - last));
      *longest = std::max(*longest, unsigned(shown - last));
    }
    last = shown;
  }
  return (frames - 2) / ((last - first) / refresh);
}

static void
limiter() {
  for (auto &on : {kPace, kBoth}) {
    auto pacing = Pace(on, frame(1, 60, 60, 50));
    expect(near(pacing.limiter, 0.02) && !pacing.after && pacing.present.display_sync, "50 fps on 60 Hz is slept to");
    unsigned shortest, longest;
    double rate = framesPerSecond(pacing.limiter, 5 * kMs, 60, &shortest, &longest);
    expect(std::abs(rate - 50) < 0.5, "50 fps on 60 Hz are 50, not " + std::to_string(rate));
    expect(shortest == 1 && longest == 2, "its frames are shown for one refresh or two");
  }
  auto cinema = Pace(kBoth, frame(1, 144, 144, 60));
  unsigned shortest, longest;
  double rate = framesPerSecond(cinema.limiter, 3 * kMs, 144, &shortest, &longest);
  expect(std::abs(rate - 60) < 0.5 && shortest == 2 && longest == 3, "60 fps on 144 Hz");
  expect(near(Pace(kPace, frame(1, 60, 144)).limiter, 1 / 60.0), "a 60 Hz mode on a 144 Hz screen");
  auto fast = Pace(kPace, frame(0, 60, 60, 90));
  expect(near(fast.limiter, 1 / 90.0) && !fast.present.display_sync, "a cap over the refresh rate without vsync");
  expect(!Pace(kBoth, frame(1, 60, 60, 90)).limiter, "vsync alone holds a cap over the refresh rate");
  auto dropped = Pace(kSync, frame(1, 60, 60, 50));
  expect(!dropped.limiter && !dropped.after && dropped.present.display_sync, "no limiter without MULLION_PACE");
}

static void
steadySleep() {
  Cadence cadence;
  int64_t now = 100 * kMs;
  expect(!cadence.Step(now, 20 * kMs), "the first frame only starts it");
  for (int i = 0; i < 10; i++) {
    now += 10 * kMs;
    auto left = cadence.Step(now, 20 * kMs);
    expect(left == 10 * kMs, "10 ms of work and 10 of sleep");
    now += left;
  }
  now += 13 * kMs;
  expect(cadence.Step(now, 20 * kMs) == 7 * kMs, "an oversleep of 3 ms comes off the next sleep");
  now += 7 * kMs;
  // on the deadline, a ns before it and a ns after it
  Cadence at = cadence, before = cadence, after = cadence;
  expect(!at.Step(now + 20 * kMs, 20 * kMs), "on the deadline");
  expect(before.Step(now + 20 * kMs - 1, 20 * kMs) == 1, "a ns before the deadline");
  expect(!after.Step(now + 20 * kMs + 1, 20 * kMs), "a ns after the deadline");
  expect(before.Step(now + 25 * kMs, 20 * kMs) == 15 * kMs, "the cadence goes on from the deadline");
  expect(after.Step(now + 25 * kMs + 1, 20 * kMs) == 15 * kMs, "a late frame starts it over from now");
  expect(!cadence.Step(now + 5000 * kMs, 20 * kMs), "a hitch");
  expect(cadence.Step(now + 5000 * kMs, 20 * kMs) == 20 * kMs, "no burst makes up for a hitch");
  expect(!cadence.Step(now, 0) && !cadence.Step(now, -1) && !cadence.Step(now, 20 * kMs), "off, and started again");
  // on a clock that only goes forward no sleep is longer than the interval, whatever the frames do
  std::mt19937 random(581);
  Cadence any;
  now = 1000 * kMs;
  int64_t interval = 20 * kMs, longest = 0;
  for (int i = 0; i < 20000; i++) {
    if (!(random() % 50))
      interval = int64_t(random() % 100) * kMs;
    now += random() % 40'000'000;
    auto left = any.Step(now, interval);
    expect(left >= 0 && left <= std::max<int64_t>(interval, 0), "a sleep of at most an interval");
    longest = std::max(longest, left);
    now += left + random() % 2'000'000;
  }
  expect(longest > 0, "it slept");
}

static void
noDrawable() {
  DrawableRun run;
  expect(!run.Lost() && !run.Asked(true) && !run.Asked(true), "drawables from the first");
  expect(run.Asked(false) && run.Lost() && run.Missed() == 1, "a run begins once");
  expect(!run.Asked(false) && !run.Asked(false) && run.Lost() && run.Missed() == 3, "and goes on");
  expect(run.Asked(true) && !run.Lost() && run.Missed() == 3, "it ends with what it missed");
  expect(!run.Asked(true) && !run.Lost(), "and then nothing is lost");
  expect(run.Asked(false) && run.Missed() == 1, "the next run counts from its own start");
  DrawableRun first;
  expect(first.Asked(false) && first.Lost(), "the first present of a layer without a size");
}

struct Buffer {
  std::string presented;
  void presentDrawable(int drawable) { presented += "plain " + std::to_string(drawable); }
  void presentDrawableAfterMinimumDuration(int, double after) { presented += "after " + std::to_string(after); }
  void presentDrawableWithDeadline(int, double deadline) { presented += "deadline " + std::to_string(deadline); }
};

static void
presents() {
  auto through = [](double after, double deadline) {
    Buffer buffer;
    PresentThrough(buffer, 7, after, deadline);
    return buffer.presented;
  };
  expect(through(0, 0) == "plain 7" && through(-1, -1) == "plain 7", "a plain present");
  expect(through(0.5, 0.25) == "after 0.500000", "a minimum duration goes first");
  expect(through(0, 0.25) == "deadline 0.250000", "a deadline");
}

static void
backgroundSettings() {
  auto unset = BackgroundSettings::Parse("", "", "");
  expect(!unset.any() && unset.policy == BackgroundPolicy::Focus && unset.policy_known, "off by default");
  auto set = BackgroundSettings::Parse("30", "10", "occlusion");
  expect(set.fps == 30 && set.fps_minimized == 10 && set.policy == BackgroundPolicy::Occlusion, "30 and 10");
  for (auto text : {"0", "-5", "abc", "30fps", "1001", "99999999999999999999", " "})
    expect(!BackgroundSettings::Rate(text), std::string("no rate: ") + text);
  expect(BackgroundSettings::Rate("1") == 1 && BackgroundSettings::Rate("1000") == 1000, "the ends of the range");
  auto unknown = BackgroundSettings::Parse("30", "", "sometimes");
  expect(!unknown.policy_known && unknown.policy == BackgroundPolicy::Focus, "an unknown policy is focus");
}

static void
background() {
  constexpr uint32_t own = 40, steam = 50, other = 60;
  unsigned asked = 0;
  auto in_steam = [&](uint32_t process) { return asked++, process == steam; };
  auto limit = [&](const BackgroundSettings &settings, bool minimized, bool occluded, uint32_t foreground) {
    return LimitInBackground(settings, minimized, occluded, foreground, own, in_steam);
  };
  using enum BackgroundReason;
  const auto off = BackgroundSettings{}, focus = BackgroundSettings{30, 10},
             occlusion = BackgroundSettings{30, 10, BackgroundPolicy::Occlusion};
  for (bool minimized : {false, true})
    for (bool occluded : {false, true})
      for (uint32_t foreground : {0u, own, other})
        expect(limit(off, minimized, occluded, foreground) == BackgroundLimit{}, "off: never limited");
  expect(limit(focus, false, false, own) == BackgroundLimit{} && !asked, "in front");
  expect(limit(focus, false, false, other) == BackgroundLimit{30, OtherProcess}, "behind another process");
  expect(limit(focus, false, false, 0) == BackgroundLimit{30, NoForeground}, "no window in front");
  expect(limit(focus, false, false, steam) == BackgroundLimit{}, "in front with the process that has the window");
  expect(limit(focus, true, true, other) == BackgroundLimit{10, Minimized}, "minimized");
  expect(limit({30, 0}, true, true, other) == BackgroundLimit{30, OtherProcess}, "minimized without its own rate");
  expect(limit({0, 10}, false, true, other) == BackgroundLimit{}, "only minimized windows are limited");
  expect(limit(occlusion, false, false, other) == BackgroundLimit{}, "visible behind another process");
  expect(limit(occlusion, false, true, own) == BackgroundLimit{30, Occluded}, "not visible, in front all the same");
  expect(limit(occlusion, true, true, own) == BackgroundLimit{10, Minimized}, "minimized under either policy");

  // in front, Cmd+Tab, minimized, back
  BackgroundThrottle throttle;
  int64_t now = 1000 * kMs;
  auto present = [&](BackgroundLimit to, bool changes) {
    now += kMs;
    expect(throttle.Change(to, now) == changes, "a transition is seen once");
    auto left = throttle.Step(now);
    now += left;
    return left;
  };
  expect(!present({}, false) && !present({}, false), "no sleep in front");
  expect(present({30, OtherProcess}, true) == 33'333'333, "a whole interval at first");
  expect(present({30, OtherProcess}, false) == 32'333'333, "then what the frame left of it");
  expect(present({30, NoForeground}, true) == 33'333'333, "another reason starts over");
  expect(present({10, Minimized}, true) == 100 * kMs, "minimized");
  expect(present({10, Minimized}, false) == 99 * kMs, "and minimized still");
  expect(!present({}, true) && !present({}, false), "no sleep once it is back");
  now += 60'000 * kMs;
  expect(present({30, OtherProcess}, true) == 33'333'333, "the time in front is not made up for");
}

int
main() {
  off();
  deadlines();
  displaySync();
  limiter();
  steadySleep();
  noDrawable();
  presents();
  backgroundSettings();
  background();
  printf("%u checks, %u wrong\n", checks, failures);
  return failures != 0;
}
