// what MULLION_STATS, MULLION_HITCH_MS and MULLION_SESSION_HEADER write (mullion_d3d11_stats.hpp), without a GPU or
// Wine: which values turn the switches on, how frames, compiles, GPU times and presents add up, and that each line has
// the fields a session's report reads, by the patterns it reads them with. builds for the host:
//   g++ -std=c++20 -Isrc/mullion -Isrc/util -Iinclude/native/windows -Iinclude/native/directx
//     tests/gw2/d3d11_stats.cpp -o d3d11_stats && ./d3d11_stats
// with an argument it also writes a session's log there, for a report to read
#include "mullion_d3d11_stats.hpp"
#include <cstdio>
#include <fstream>
#include <limits>
#include <map>
#include <regex>
#include <vector>

static std::map<std::string, std::string> environment;

namespace mullion::env {
std::string
getEnvVar(const char *name) {
  auto found = environment.find(name);
  return found == environment.end() ? "" : found->second;
}
} // namespace mullion::env

using namespace mullion;
using namespace mullion::d3d11_stats;
using namespace std::chrono_literals;

static unsigned failures = 0, checks = 0;

static void
expect(bool ok, const std::string &what) {
  checks++;
  if (!ok && failures++ < 32)
    printf("wrong: %s\n", what.c_str());
}

static void
expect_line(const std::string &line, const std::string &expected) {
  expect(line == expected, "\n  is        " + line + "\n  should be " + expected);
}

static void
expect_match(const std::string &line, const char *pattern) {
  expect(std::regex_search("info:  " + line, std::regex(pattern)), line + "\n  has no " + pattern);
}

static void
Switches() {
  expect(SwitchOn("1"), "1 is on");
  for (auto off : {"", "0", "2", "true", "on", " 1", "1 ", "01"})
    expect(!SwitchOn(off), std::string("on for '") + off + "'");
  for (auto name : {"MULLION_LAYER_ALPHA", "MULLION_PIN_MODULE", "MULLION_GETDATA_SKIP_FLUSH"}) {
    environment.clear();
    expect(!EnvSwitch(name), std::string(name) + " is on when it is not set");
    environment[name] = "0";
    expect(!EnvSwitch(name), std::string(name) + "=0 is on");
    environment[name] = "1";
    expect(EnvSwitch(name), std::string(name) + "=1 is off");
  }
  environment.clear();

  auto off = Settings::Parse("", "", "");
  expect(!off.stats && off.hitch_ms == 0 && !off.header, "something is on by default");
  auto on = Settings::Parse("1", "", "");
  expect(on.stats && on.hitch_ms == 50 && on.header, "MULLION_STATS=1 has hitches from 50 ms and a header");
  expect(!Settings::Parse("1", "", "0").header, "MULLION_SESSION_HEADER=0 leaves the header on");
  expect(Settings::Parse("1", "0", "").hitch_ms == 0, "MULLION_HITCH_MS=0 leaves hitches on");
  auto hitch = Settings::Parse("", "33.3", "");
  expect(!hitch.stats && hitch.hitch_ms == 33.3 && !hitch.header, "MULLION_HITCH_MS alone is hitches alone");
  auto header = Settings::Parse("", "", "1");
  expect(!header.stats && header.hitch_ms == 0 && header.header, "MULLION_SESSION_HEADER alone is the header alone");
  for (auto bad : {"abc", "50ms", "-1", "nan", "inf", " "}) {
    expect(Settings::Parse("1", bad, "").hitch_ms == 50, std::string("not the default for ") + bad);
    expect(Settings::Parse("", bad, "").hitch_ms == 0, std::string("hitches on for ") + bad);
  }
}

static void
Disjoint() {
  expect(DisjointAnswersAtOnce(true, false), "skips when switched on and nothing is sampled");
  expect(!DisjointAnswersAtOnce(true, true), "skips though timestamps are sampled");
  expect(!DisjointAnswersAtOnce(false, false), "skips though switched off");
  expect(!DisjointAnswersAtOnce(false, true), "skips by default");
}

static FrameStatistics
Frame() {
  FrameStatistics frame;
  frame.command_buffer_count = 1;
  frame.render_pass_count = 24;
  frame.render_pass_optimized = 4;
  frame.clear_pass_count = 3;
  frame.clear_pass_optimized = 2;
  frame.resolve_pass_optimized = 1;
  frame.compute_pass_count = 5;
  frame.blit_pass_count = 6;
  frame.sync_count = 2;
  frame.sync_interval = 1ms;
  frame.commit_interval = 500us;
  frame.event_stall = 1;
  frame.latency = 3;
  frame.encode_prepare_interval = 1ms;
  frame.encode_flush_interval = 5ms;
  frame.drawable_blocking_interval = 2ms;
  frame.present_latency_interval = 4ms;
  return frame;
}

static FrameWindow
Window() {
  FrameWindow window;
  steady::time_point now{1s};
  window.Add(now, Frame());
  for (int i = 0; i < 199; i++)
    window.Add(now += 10ms, Frame());
  expect(!window.Due(), "a window of 1.99 s is due");
  auto slow = Frame();
  slow.command_buffer_count = 3;
  slow.encode_flush_interval = 25ms;
  window.Add(now += 40ms, slow);
  expect(window.Due(), "a window of 2.03 s is not due");
  return window;
}

static void
Windows() {
  FrameWindow empty;
  expect(!empty.Due(), "an empty window is due");
  empty.Add(steady::time_point{5s}, Frame());
  expect(!empty.Due(), "a window of one frame, which has no duration, is due");

  auto window = Window();
  expect_line(
      window.Stats(1),
      "STATS fps=98.5 ms=10.2/40.0 cb=1.01 rp=20.0(+4.0 merged) clear=1.0 drawable=2.00/2.0 commit=0.50/0.5 "
      "sync=2.0x 1.00/1.0 stall=200 encode=1.00+3.10/24.0 latency=4.0/4.0 maxlatency=3 interval=1"
  );
  expect_line(
      window.Encode(),
      "ENCODE enc=render:20.0,compute:5.0,blit:6.0,clear:1.0 merged=render:4.0,clear:2.0,resolve:1.0 "
      "prepare=1.00/1.0 flush=3.10/23.0"
  );
  window.Restart();
  expect(!window.Due(), "a window is due as it begins");
  auto early = window;
  early.Add(steady::time_point{1s} + 1990ms + 40ms + 10ms, Frame());
  expect(!early.Due(), "a window of 10 ms after another is due");
  window.Add(steady::time_point{1s} + 1990ms + 40ms + 2s, Frame());
  expect(window.Due(), "a window after another loses its first frame");
  expect_match(window.Stats(0), "STATS fps=0\\.5 ms=2000\\.0/2000\\.0 cb=1\\.00 ");
}

static void
Compiles() {
  CompileCounters counters;
  expect(counters.Line().empty(), "a line with nothing compiled");
  counters.Ran({.variant = true}, true, 10ms);
  counters.Library(false);
  counters.Ran({.variant = true}, true, 2ms);
  counters.Library(true);
  counters.Ran({.variant = true, .failed = true}, true, 1ms);
  counters.Ran({}, false, 1ms); // waits for a shader, and is run again
  counters.Ran({}, true, 7ms);
  counters.Waited(1500us);
  counters.Waited(600us);
  counters.FrameEnded();
  counters.Waited(1ms);
  counters.FrameEnded();
  counters.FrameEnded();
  expect_line(
      counters.Line(),
      "COMPILE variants=3 air=1/1 built=1 failed=1 build=shader:13/10.0 pipeline:7/7.0 wait=3x 3.1/1.5 slow=1"
  );
  expect(counters.Line().empty(), "counts are in two lines");
}

static void
Gpu() {
  GpuFrames frames;
  int a, b;
  const uint64_t ms = 1'000'000;
  expect(frames.Line(&a).empty(), "a line of an unknown queue");
  frames.Completed(&a, false, 100 * ms, 104 * ms);
  expect(frames.Line(&a).empty(), "a line before a frame ended");
  frames.Completed(&a, true, 103 * ms, 108 * ms); // overlaps the buffer before it
  frames.Completed(&b, true, 500 * ms, 501 * ms);
  frames.Completed(&a, true, 110 * ms, 114 * ms);
  expect_line(frames.Line(&a), "GPU gpuspan=6.00/8.0 gpugap=2.00/2.0 frames=2 incomplete=0 buffers=1.50 missing=0");
  expect_line(frames.Line(&b), "GPU gpuspan=1.00/1.0 gpugap=unavailable frames=1 incomplete=0 buffers=1.00 missing=0");
  expect(frames.Line(&a).empty(), "frames are in two lines");

  // a buffer without times leaves its frame without a span, and the next one without a gap
  frames.Completed(&a, false, 120 * ms, 121 * ms);
  frames.Completed(&a, true, 0, 0);
  expect_line(
      frames.Line(&a), "GPU gpuspan=unavailable gpugap=unavailable frames=0 incomplete=1 buffers=2.00 missing=1"
  );
  frames.Completed(&a, true, 130 * ms, 133 * ms);
  expect_line(frames.Line(&a), "GPU gpuspan=3.00/3.0 gpugap=unavailable frames=1 incomplete=0 buffers=1.00 missing=0");

  frames.Completed(&a, true, 132 * ms, 135 * ms);
  expect_match(frames.Line(&a), "gpugap=0\\.00/0\\.0 "); // overlaps the frame before it
  frames.Completed(&b, true, 600 * ms, 601 * ms);
  frames.Forget(&b);
  expect(frames.Line(&b).empty(), "a queue that is gone has a line");
}

static void
Presents() {
  PresentTimes times;
  expect(times.Line().empty(), "a line with nothing presented");
  times.Pace(60, 1 / 60.);
  times.Shown(0, 0);
  const double refresh = 1 / 60.;
  double now = 100;
  times.Encoded(1, now);
  times.Shown(1, now + 0.010);
  times.Encoded(2, now + 0.005);
  times.Shown(2, now + 0.010 + refresh);
  times.Shown(2, now + 0.010 + refresh); // the same frame asked for twice
  // queued before frame 2 was shown, and two refreshes late
  times.Encoded(3, now + 0.020);
  times.Shown(3, now + 0.010 + 4 * refresh);
  // encoded after frame 3 was shown, one refresh late
  times.Encoded(4, now + 0.090);
  times.Shown(4, now + 0.010 + 6 * refresh);
  // frame 5 went by between two asks
  times.Encoded(5, now + 0.115);
  times.Encoded(6, now + 0.120);
  times.Shown(6, now + 0.010 + 9 * refresh);
  times.NoDrawable();
  expect_line(
      times.Line(),
      "PRESENT presented=29.7/56.7/56.7 missed=2 starved=1 target=1x16.67 n=5 dropped=- unseen=1 nodrawable=1"
  );
  expect(times.Line().empty(), "presents are in two lines");

  const double inf = std::numeric_limits<double>::infinity();
  for (auto [rate, seconds] : {std::pair{60., 0.}, {0., 1 / 60.}, {inf, 1 / 60.}, {-1., 1 / 60.}, {60., 1.5 / 60}}) {
    PresentTimes unpaced;
    unpaced.Pace(rate, seconds);
    unpaced.Encoded(1, 1);
    unpaced.Shown(1, 1.01);
    unpaced.Encoded(2, 1.02);
    unpaced.Shown(2, 1.5);
    expect_match(unpaced.Line(), " missed=- starved=- target=- n=2 ");
  }
  PresentTimes half;
  half.Pace(120, 2 / 120.);
  half.Encoded(1, 1);
  half.Shown(1, 1.01);
  half.Encoded(2, 1.005);
  half.Shown(2, 1.01 + 2 / 120.);
  expect_match(half.Line(), " missed=0 starved=0 target=2x8\\.33 ");
  half.Encoded(3, 2);
  expect_match(half.Line(), "PRESENT presented=- .* n=0 ");

  // more frames than a window holds
  PresentTimes many;
  for (uint64_t i = 1; i <= 5000; i++) {
    many.Encoded(i, i);
    many.Shown(i, i + 0.001);
  }
  expect_match(many.Line(), "presented=1\\.0/1\\.0/1\\.0 .* n=1024 ");
}

static std::string
Hitch() {
  HitchTimer timer;
  steady::time_point top{10s};
  FrameStatistics waits;
  expect(timer.Begin(top, waits, 1, 50).empty(), "the first Present has a hitch");
  // Present itself commits, and waits for the GPU
  waits.command_buffer_count = 1;
  waits.commit_interval = 3ms;
  timer.Submitted(top + 4ms, waits);
  timer.End(top + 24ms);
  // the next frame's statistics begin empty
  FrameStatistics next;
  next.command_buffer_count = 1;
  next.commit_interval = 1ms;
  next.sync_count = 2;
  next.sync_interval = 30ms;
  auto line = timer.Begin(top + 80ms, next, 2, 50);
  expect_line(line, "HITCH frame=2 ms=80.0 dxmt(ms/calls): commit=4.0/2 sync=30.0/2 present=4.0/1 presentwait=20.0/1");
  // what the frame before waited for ahead of its Present is not counted again
  next.command_buffer_count = 2;
  timer.Submitted(top + 81ms, next);
  timer.End(top + 81ms);
  expect_line(
      timer.Begin(top + 140ms, {}, 3, 50),
      "HITCH frame=3 ms=60.0 dxmt(ms/calls): commit=0.0/1 sync=0.0/0 present=1.0/1 presentwait=0.0/1"
  );
  expect(timer.Begin(top + 180ms, {}, 4, 50).empty(), "a frame of 40 ms is a hitch");
  expect_match(timer.Begin(top + 230ms, {}, 5, 50), "HITCH frame=5 ms=50\\.0 dxmt.*: commit=0\\.0/0 sync=0\\.0/0 ");
  timer.Reset();
  expect(timer.Begin(top + 5s, {}, 6, 50).empty(), "the time a window was occluded is a hitch");
  return line;
}

static std::string
Session() {
  SessionInfo info{
      .version = "Mullion: D3D11 FL11_1", .settings = Settings::Parse("1", "", ""), .skip_flush = "1",
      .layer_alpha = "", .pin_module = "0", .remote_layer = "a b", .release_pool = "", .timestamps_sampled = false,
      .sample_nan_to_zero = true, .cpus = 10, .refresh_rate = 119.98
  };
  auto line = SessionLine(info);
  expect_line(
      line,
      "SESSION GW2 fork Mullion  D3D11 FL11_1: DXMT_STATS=1 MULLION_STATS=1 MULLION_HITCH_MS=50 "
      "MULLION_GETDATA_SKIP_FLUSH=1 MULLION_LAYER_ALPHA=- MULLION_PIN_MODULE=0 MULLION_REMOTE_LAYER=a_b "
      "MULLION_RELEASE_POOL=- d3d11.timestampQueries=False d3d11.sampleNaNToZero=True cpus=10 refresh=120"
  );
  info.refresh_rate = std::numeric_limits<double>::max();
  expect(SessionLine(info).ends_with(" refresh=unknown"), "a refresh rate that is none");
  return line;
}

int
main(int argc, char **argv) {
  Switches();
  Disjoint();
  Windows();
  Compiles();
  Gpu();
  Presents();
  auto hitch = Hitch(), session = Session();

  // the lines a report reads, by its own patterns
  auto window = Window();
  CompileCounters counters;
  counters.Ran({.variant = true}, true, 10ms);
  counters.Ran({}, true, 7ms);
  counters.Waited(3ms);
  counters.FrameEnded();
  GpuFrames frames;
  frames.Completed(&frames, true, 1'000'000, 4'000'000);
  PresentTimes times;
  times.Pace(60, 1 / 60.);
  times.Encoded(1, 1);
  times.Shown(1, 1.012);
  std::vector<std::string> lines{session, window.Stats(1), window.Encode(), counters.Line(),
                                 frames.Line(&frames), times.Line(), hitch};
  expect_match(lines[0], "GW2 fork .*: DXMT_STATS=.* cpus=[0-9]+ refresh=[0-9.]+");
  expect_match(lines[1], "info: +STATS fps=[0-9.]+ ms=[0-9.]+/[0-9.]+ cb=[0-9.]+ rp=[0-9.]+.* "
                         "encode=[0-9.]+\\+[0-9.]+/");
  expect_match(lines[2], "info: +ENCODE enc=");
  expect_match(lines[3], "info: +COMPILE variants=[0-9]+ .*built=[0-9]+ failed=[0-9]+ .*"
                         "wait=[0-9]+x [0-9.]+/[0-9.]+ slow=[0-9]+");
  expect_match(lines[4], "info: +GPU .*frames=[0-9]+");
  expect_match(lines[5], "info: +PRESENT presented=[0-9.]+/[0-9.]+/[0-9.]+ missed=[0-9]+ .*dropped=");
  expect_match(lines[6], "info: +HITCH frame=[0-9]+ ms=[0-9.]+ .*dxmt\\(ms/calls\\): ([a-z]+=[0-9.]+/[0-9]+ ?)+$");
  if (argc > 1) {
    std::ofstream log(argv[1]);
    for (auto &line : lines)
      log << "info:  " << line << "\n";
  }
  printf("%s: %u of %u checks wrong\n", failures ? "failed" : "passed", failures, checks);
  return failures != 0;
}
