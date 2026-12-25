// a display mode's frame duration paced on the screen's refreshes (PaceToScreen), held to what it is for: a frame waits
// for the first of the screen's refreshes at or after its duration (presentDrawableAfterMinimumDuration), and the
// refreshes come a little early or late. paced, it is shown for the whole refreshes inside the duration (a hundredth of
// one short counting as whole), at least one, whether the refresh it waits for comes up to 0.4 of a refresh early or
// late, and never for longer than the duration asked. a frame rate limit's duration (PaceLimitToScreen) is shown for
// the fewest whole refreshes not shorter than it (a hundredth of one over counting as none), as early or late, unless a
// limit of 60 or more would be less than 60 frames a second: its frames take turns between two counts of whole
// refreshes and average the limit. every duration where the rate is unknown is kept as it is. every sync interval of 1
// to 4 of every mode rate from 24 to 240 Hz, and every limit from 1 to 240 frames a second, on every screen rate from
// 24 to 360 Hz and the fractional rates of macOS's modes, and the rates that are not rates. and the rate a screen's
// timing gives, its mode's or, where that is none, the fastest it refreshes at, and the display mode's rate a sync
// interval counts, from the whole number Wine reports and that timing, and the rate frames are paced on, on screens of
// a fixed rate and ones that vary it, in full screen and in a window. and when the screen a window is on is read again:
// at the first frame and once a quarter of a second has passed since the last read, at any frame rate.
#include "../../src/mullion/mullion_pacing.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <limits>

int
main() {
  unsigned failures = 0, checks = 0;
  auto expect = [&](bool ok, double duration, double rate, double paced, const char *what) {
    checks++;
    if (!ok && failures++ < 16)
      printf("duration %.9f s at %.3f Hz: %.9f s, %s\n", duration, rate, paced, what);
  };
  // the refreshes a frame of `duration` is shown for when its refresh comes `early` of a refresh before its time:
  // the first refresh at or after the duration ends the frame, and a frame is shown for one at least
  auto shown = [](double duration, double rate, double early) {
    return std::max(std::ceil(duration * rate + early - 1e-9), 1.0);
  };
  auto check = [&](double duration, double rate) {
    const double paced = mullion::PaceToScreen(duration, rate);
    const double whole = std::max(std::floor(duration * rate + 0.01), 1.0);
    expect(paced <= duration, duration, rate, paced, "longer than asked");
    for (double early : {-0.4, 0.0, 0.4})
      expect(shown(paced, rate, early) == whole, duration, rate, paced,
             "not shown for the whole refreshes inside the duration");
  };
  // the frames a second of a limit's first `frames` frames on a screen, each held to the whole refreshes around its duration
  auto limited = [&](double duration, double rate, int frames = 1000) {
    double owed = 0, refreshes = 0;
    for (int frame = 0; frame < frames; frame++) {
      const double paced = mullion::PaceLimitToScreen(duration, rate, owed), count = shown(paced, rate, 0);
      expect(count >= std::floor(duration * rate + 1e-9) && count <= std::max(std::ceil(duration * rate), 1.0), duration,
             rate, paced, "a limit's frame not one of the whole refreshes around its duration");
      for (double early : {-0.4, 0.4})
        expect(shown(paced, rate, early) == count, duration, rate, paced, "a limit's refresh missed, early or late");
      refreshes += count;
    }
    return frames * rate / refreshes;
  };
  auto check_limit = [&](int limit, double rate) {
    const double duration = 1.0 / limit, fps = limited(duration, rate, 120);
    const double whole = rate / std::max(std::ceil(duration * rate - 0.01), 1.0);
    if (limit < 60 || whole >= 59.4 || rate < limit)
      expect(std::abs(fps - whole) < 1e-6, duration, rate, fps, "a limit not the fewest whole refreshes not shorter");
    else
      // 120 frames are at most one refresh off
      expect(std::abs(120 * rate / limit - 120 * rate / fps) < 1 + 1e-6, duration, rate, fps,
             "a limit of 60 or more not held where it can be");
  };
  // the rates macOS gives its modes (Wine truncates each to a whole number), and ProMotion's
  const std::array fractional{23.976, 47.952, 59.94, 119.88, 143.856, 164.835, 239.76};
  for (int screen = 24; screen <= 360 + int(fractional.size()); screen++) {
    const double rate = screen <= 360 ? screen : fractional[screen - 361];
    for (int mode = 24; mode <= 240; mode++)
      for (int interval = 1; interval <= 4; interval++)
        check(double(interval) / mode, rate);
    for (int limit = 1; limit <= 240; limit++)
      check_limit(limit, rate);
  }
  const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
  for (double rate : {0.0, -60.0, 22.9, nan, inf}) {
    expect(mullion::PaceToScreen(1.0 / 60, rate) == 1.0 / 60, 1.0 / 60, rate, mullion::PaceToScreen(1.0 / 60, rate),
           "changed where the screen's rate is unknown");
    double owed = 0.4, limit = mullion::PaceLimitToScreen(1.0 / 60, rate, owed);
    expect(limit == 1.0 / 60 && owed == 0.4, 1.0 / 60, rate, limit, "a limit changed where the screen's rate is unknown");
  }
  for (double duration : {0.0, -1.0, inf}) {
    double owed = 0, paced = mullion::PaceToScreen(duration, 144);
    double limit = mullion::PaceLimitToScreen(duration, 144, owed);
    expect(paced == duration && limit == duration, duration, 144, paced, "changed a duration that is none");
  }
  // the cases it was written for: a 60 Hz mode on a 144 Hz screen, two refreshes and not three; a mode Wine reports as
  // 119 Hz on a 119.88 Hz screen, one refresh and not two; a 60 Hz mode on a 120 Hz screen, two refreshes however
  // early or late the third comes
  for (auto [duration, rate, refreshes] : {std::array{1.0 / 60, 144.0, 2.0}, std::array{1.0 / 119, 119.88, 1.0},
                                           std::array{1.0 / 60, 120.0, 2.0}})
    for (double early : {-0.4, 0.0, 0.4})
      expect(shown(mullion::PaceToScreen(duration, rate), rate, early) == refreshes, duration, rate,
             mullion::PaceToScreen(duration, rate), "not the refreshes its case asks");
  // the limits a player sets, 0 for none (a sync interval of 1), on the screens there are: a limit of 60 is never less
  // than 60 where the screen can show it, and one of 40 on a 60 Hz screen is 30 (mullion.conf)
  struct Limited {
    double rate;
    int limit;
    double fps;
  };
  for (auto [rate, limit, fps] : std::initializer_list<Limited>{
           {60, 0, 60},         {60, 30, 30},         {60, 40, 30},         {60, 45, 30},
           {60, 60, 60},        {60, 90, 60},         {60, 120, 60},        {120, 0, 120},
           {120, 30, 30},       {120, 45, 40},        {120, 60, 60},        {120, 90, 60},
           {120, 120, 120},     {144, 0, 144},        {144, 30, 28.8},      {144, 45, 36},
           {144, 60, 60},       {144, 90, 72},        {144, 120, 72},       {165, 60, 60},
           {100, 60, 60},       {75, 60, 60},         {50, 60, 50},         {59.94, 0, 59.94},
           {59.94, 30, 29.97},  {59.94, 45, 29.97},   {59.94, 60, 59.94},   {59.94, 90, 59.94},
           {59.94, 120, 59.94}, {119.88, 0, 119.88},  {119.88, 30, 29.97},  {119.88, 45, 39.96},
           {119.88, 60, 59.94}, {119.88, 90, 59.94},  {119.88, 120, 119.88}, {143.856, 60, 60},
       }) {
    const double shown_fps = limit ? limited(1.0 / limit, rate) : rate / shown(mullion::PaceToScreen(1 / rate, rate), rate, 0);
    expect(std::abs(shown_fps - fps) < 0.1, limit ? 1.0 / limit : 0, rate, shown_fps, "not the frame rate of its limit");
  }
  // the turns of 60 frames a second on a 144 Hz screen: 12 refreshes for 5 frames, as even as they go
  {
    double owed = 0;
    for (double refreshes : {2, 2, 3, 2, 3, 2, 2, 3, 2, 3}) {
      double paced = mullion::PaceLimitToScreen(1.0 / 60, 144, owed);
      expect(shown(paced, 144, 0) == refreshes, 1.0 / 60, 144, paced, "a turn out of order");
    }
    // what is left of a refresh is less than one, so on another screen it changes no frame of whole refreshes
    double paced = mullion::PaceLimitToScreen(1.0 / 60, 144, owed);
    expect(owed > 0 && owed < 1, 1.0 / 60, 144, paced, "more than a refresh owed");
    for (int frame = 0; frame < 100; frame++)
      expect(shown(mullion::PaceLimitToScreen(1.0 / 60, 120, owed), 120, 0) == 2, 1.0 / 60, 120, owed,
             "a frame of another screen's rate changed by the last one's");
  }
  // the screen's rate (ScreenRefreshRate): its mode's, exact, or where the mode gives none, as a ProMotion panel's
  // may, the fastest it refreshes at (NSScreen minimumRefreshInterval); none where it gives neither
  for (auto [mode, interval, rate] : {std::array{119.88, 1.0 / 120, 119.88}, std::array{59.94, 1.0 / 59.94, 59.94},
                                      std::array{0.0, 1.0 / 120, 120.0}, std::array{0.0, 0.0, 0.0}})
    expect(std::abs(mullion::ScreenRefreshRate(mode, interval) - rate) < 1e-9, interval, mode,
           mullion::ScreenRefreshRate(mode, interval), "not the screen's rate");
  // the display mode's rate (DisplayModeRate) from the whole number Wine reports and the screen's timing: the screen's
  // own mode at its exact rate (Wine truncates 119.88 to 119, 59.94 to 59, 47.952 to 47), the screen's rate where its
  // mode gives none and Wine reports its 60 (a ProMotion panel's may), or where Wine reports none (0, or 1: the
  // hardware's default); a mode Wine emulates at another rate as it is; and 60 Hz, the hardware's default, where
  // neither is known
  for (auto [reported, mode, screen, rate] :
       {std::array{119.0, 119.88, 119.88, 119.88}, std::array{59.0, 59.94, 59.94, 59.94},
        std::array{47.0, 47.952, 47.952, 47.952}, std::array{144.0, 144.0, 144.0, 144.0},
        std::array{60.0, 0.0, 120.0, 120.0}, std::array{0.0, 60.0, 60.0, 60.0}, std::array{1.0, 59.94, 59.94, 59.94},
        std::array{60.0, 144.0, 144.0, 60.0}, std::array{60.0, 0.0, 0.0, 60.0}, std::array{0.0, 0.0, 0.0, 60.0}})
    expect(mullion::DisplayModeRate(reported, mode, screen) == rate, reported, screen,
           mullion::DisplayModeRate(reported, mode, screen), "not the display mode's rate");
  // and so a sync interval of 1 of a mode Wine reports as 119 Hz on a 119.88 Hz screen is one refresh, as is one of
  // its 60 on a 120 Hz ProMotion panel whose mode gives no rate
  for (auto [reported, mode, screen] : {std::array{119.0, 119.88, 119.88}, std::array{60.0, 0.0, 120.0}}) {
    double paced = mullion::PaceToScreen(1 / mullion::DisplayModeRate(reported, mode, screen), screen);
    for (double early : {-0.4, 0.0, 0.4})
      expect(shown(paced, screen, early) == 1, 1 / reported, screen, paced, "a sync interval of 1 not one refresh");
  }
  // the rate a frame is paced on (PacingRate): a fixed rate's own, where the shortest and longest refresh intervals
  // are the same or unknown; the steps of a varying screen's update granularity once its shortest interval has passed
  // (NSScreen displayUpdateGranularity); and where that step is 0 (adaptive sync), none in full screen, where the
  // screen updates as soon as a frame's duration has passed, and the screen's own in a window, which is composited
  struct Varying {
    double rate, minimum, maximum, granularity;
    bool full_screen;
    double pacing;
  };
  for (auto [rate, minimum, maximum, granularity, full_screen, pacing] : std::initializer_list<Varying>{
           {59.94, 1 / 59.94, 1 / 59.94, 1 / 59.94, false, 59.94},
           {59.94, 1 / 59.94, 1 / 59.94, 1 / 59.94, true, 59.94},
           {60.0, 0.0, 0.0, 0.0, true, 60.0},
           {120.0, 1 / 120.0, 1 / 24.0, 1 / 120.0, true, 120.0},
           {120.0, 1 / 120.0, 1 / 10.0, 1 / 240.0, false, 240.0},
           {144.0, 1 / 144.0, 1 / 48.0, 0.0, true, 0.0},
           {144.0, 1 / 144.0, 1 / 48.0, 0.0, false, 144.0},
       })
    expect(std::abs(mullion::PacingRate(rate, minimum, maximum, granularity, full_screen) - pacing) < 1e-6, minimum,
           rate, mullion::PacingRate(rate, minimum, maximum, granularity, full_screen), "not the rate to pace on");
  // so every limit in full screen on a 48 to 144 Hz adaptive sync screen is exact (100 not 72, 50 not 48), and in a
  // window it is a 144 Hz screen's
  for (int limit : {30, 45, 50, 60, 90, 100, 120}) {
    double owed = 0;
    double paced = mullion::PaceLimitToScreen(1.0 / limit, mullion::PacingRate(144, 1 / 144.0, 1 / 48.0, 0, true), owed);
    expect(paced == 1.0 / limit, 1.0 / limit, 144, paced, "a limit changed on an adaptive sync screen in full screen");
  }
  expect(std::abs(limited(1.0 / 60, mullion::PacingRate(144, 1 / 144.0, 1 / 48.0, 0, false)) - 60) < 0.1, 1.0 / 60, 144,
         0, "a limit of 60 in a window on an adaptive sync screen not 60");
  // and on a ProMotion panel, whose mode may give no rate, the steps it updates at show each limit
  for (double granularity : {1 / 120.0, 1 / 240.0}) {
    const double rate = mullion::PacingRate(mullion::ScreenRefreshRate(0, 1 / 120.0), 1 / 120.0, 1 / 24.0, granularity, false);
    for (auto [limit, fps] : {std::array{30.0, 30.0}, std::array{60.0, 60.0}, std::array{120.0, 120.0}})
      expect(std::abs(limited(1 / limit, rate) - fps) < 0.1, 1 / limit, rate, fps, "a limit not held on a ProMotion panel");
  }
  // when the screen is read again (ScreenRereadDue): at the first frame; at a frame kScreenReread or more after the last
  // read, whatever the frame rate, so a 30 frames a second game moved to another screen is paced on it after at most
  // kScreenReread and one frame, not 64 frames (2.1 s); not at the frames before; and where the clock gave a time that
  // is not one
  for (double fps : {1.0, 10.0, 30.0, 60.0, 144.0, 480.0}) {
    double read = 0, now = 0;
    unsigned reads = 0;
    for (unsigned frame = 0; frame < 4096; frame++, now += 1 / fps)
      if (mullion::ScreenRereadDue(frame == 0, now - read)) {
        expect(frame == 0 || now - read >= mullion::kScreenReread - 1e-9, now - read, fps, now,
               "the screen read again early");
        expect(frame == 0 || now - read < mullion::kScreenReread + 1 / fps + 1e-9, now - read, fps, now,
               "the screen read again late");
        read = now, reads++;
      }
    expect(reads > 1, 4096 / fps, fps, reads, "the screen never read again");
  }
  expect(mullion::ScreenRereadDue(false, -1) && mullion::ScreenRereadDue(false, NAN), -1, 0, 0,
         "a time that is not one read as recent");
  printf("%s: %u of %u checks wrong\n", failures ? "failed" : "passed", failures, checks);
  return failures != 0;
}
