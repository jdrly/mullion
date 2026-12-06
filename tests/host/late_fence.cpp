// contract: MULLION_LATE_FENCE_MS and MULLION-LATE-FENCE: (src/mullion/mullion_late_fence.hpp,
// docs/swtor/README.md): default 150 ms, 0 disables, invalid falls back to 150; IsLate fires only when wait exceeds
// the threshold and is disabled at 0; Line prints all fields in order under 900 bytes; Limiter allows the first 30
// lines per 10 s plus notable >=2x wait escalations and reports suppressed counts; CompileCounter counts compiles
// active at Signal or started before completion with nested scopes counted once.
#include "../../src/mullion/mullion_late_fence.hpp"
#include "../../src/util/util_switch.hpp"
#include <cstdio>
#include <limits>
#include <map>

using namespace mullion;

static unsigned failures = 0;

static void
check(bool ok, const std::string &what) {
  if (!ok)
    failures++, std::printf("failed: %s\n", what.c_str());
}

static void
equal(const std::string &got, const std::string &want) {
  check(got == want, "got\n  " + got + "\nwant\n  " + want);
}

static std::map<std::string, std::string> environment;

static std::string
fromEnvironment(const char *name) {
  auto found = environment.find(name);
  return found == environment.end() ? "" : found->second;
}

int
main() {
  // MULLION_LATE_FENCE_MS grammar and sw::Switch registration
  {
    sw::Registry registry(fromEnvironment);
    sw::Switch<unsigned> threshold{"MULLION_LATE_FENCE_MS", late_fence::kDefaultMs, late_fence::ThresholdMs, registry};
    check(late_fence::kDefaultMs == 150, "default threshold is 150 ms");
    check(threshold() == 150, "unset gives default 150");
    check(registry.list() == std::vector<std::pair<std::string, std::string>>{{"MULLION_LATE_FENCE_MS", "150"}},
          "header lists default 150");

    environment["MULLION_LATE_FENCE_MS"] = "0";
    check(threshold() == 0, "0 disables");
    check(registry.list()[0].second == "0", "header lists 0 when disabled");

    environment["MULLION_LATE_FENCE_MS"] = "250";
    check(threshold() == 250, "250 ms parsed");

    environment["MULLION_LATE_FENCE_MS"] = "1";
    check(threshold() == 1, "1 ms minimum positive threshold");

    environment["MULLION_LATE_FENCE_MS"] = "60000";
    check(threshold() == 60000, "60000 ms maximum threshold");

    for (auto bad : {"", "-1", "+10", " 10", "abc", "150ms", "60001", "99999999999999999999"}) {
      environment["MULLION_LATE_FENCE_MS"] = bad;
      check(threshold() == 150, std::string("invalid '") + bad + "' falls back to 150");
    }
    environment.clear();
  }

  // elapsed ms calculation, threshold comparison (> threshold), and disable (0)
  {
    constexpr uint64_t kMs = 1'000'000ull;
    check(late_fence::WaitMs(1000 * kMs, 1000 * kMs) == 0, "zero elapsed");
    check(late_fence::WaitMs(1000 * kMs, 900 * kMs) == 0, "backwards clock clamps to 0");
    check(late_fence::WaitMs(1000 * kMs, 1150 * kMs + 999'999) == 150, "150.999999 ms is 150 whole ms");
    check(late_fence::WaitMs(1000 * kMs, 1151 * kMs) == 151, "151 ms");

    check(!late_fence::IsLate(0, 150), "0 ms is not late at 150");
    check(!late_fence::IsLate(149, 150), "149 ms is not late at 150");
    check(!late_fence::IsLate(150, 150), "150 ms does not exceed 150");
    check(late_fence::IsLate(151, 150), "151 ms exceeds 150");
    check(!late_fence::IsLate(151, 0), "0 disables at 151 ms");
    check(!late_fence::IsLate(10000, 0), "0 disables at 10000 ms");
    check(!late_fence::IsLate(50, 50), "50 ms does not exceed 50");
    check(late_fence::IsLate(51, 50), "51 ms exceeds 50");
  }

  // queue kind names
  {
    check(std::string(late_fence::QueueKind(0)) == "direct", "type 0 is direct");
    check(std::string(late_fence::QueueKind(1)) == "bundle", "type 1 is bundle");
    check(std::string(late_fence::QueueKind(2)) == "compute", "type 2 is compute");
    check(std::string(late_fence::QueueKind(3)) == "copy", "type 3 is copy");
    check(std::string(late_fence::QueueKind(4)) == "other", "unknown type is other");
  }

  // MULLION-LATE-FENCE: line format and 900-byte limit
  {
    late_fence::Event event;
    event.at = {20, 0, 44, 142};
    event.wait_ms = 214;
    event.queue = "direct";
    event.metal = 4;
    event.seq = 4812;
    event.pending = 3;
    event.compiling = 2;
    equal(late_fence::Line(event),
          "MULLION-LATE-FENCE: at=20:00:44.142 wait=214ms queue=direct metal=4 seq=4812 pending=3 compiling=2");

    event.at = {2, 5, 9, 7};
    event.wait_ms = 320;
    event.queue = "compute";
    event.metal = 3;
    event.seq = 99;
    event.pending = 1;
    event.compiling = 0;
    event.suppressed = 12;
    equal(late_fence::Line(event),
          "MULLION-LATE-FENCE: at=02:05:09.007 wait=320ms queue=compute metal=3 seq=99 pending=1 compiling=0 "
          "[12 earlier lines suppressed]");

    event.queue = nullptr;
    event.wait_ms = event.seq = event.pending = event.compiling = event.suppressed =
        std::numeric_limits<uint64_t>::max();
    auto biggest = late_fence::Line(event);
    check(biggest.size() < late_fence::kLineLimit, "largest numbers stay under 900 bytes: " + std::to_string(biggest.size()));
    check(biggest.find(" queue=other ") != std::string::npos, "null queue falls back to other");
  }

  // rate limiter: first 30 in 10 s allowed, storm suppressed, notable >=2x waits break through, window resets
  {
    late_fence::Limiter limiter;
    uint64_t t = 1'000'000'000ull;
    uint64_t suppressed = 99;
    for (unsigned i = 0; i < late_fence::kLines; i++) {
      check(limiter.Allow(t + i * 1'000'000ull, 160 + (i == 10 ? 40 : 0), suppressed) && suppressed == 0,
            "first 30 events in window are allowed without suppression");
    }
    // max_wait_ms_ in window is now 200; events below 400 are suppressed
    for (unsigned i = 0; i < 5; i++)
      check(!limiter.Allow(t + 1'000'000'000ull + i * 1'000'000ull, 200 + i * 30, suppressed),
            "non-escalating events past 30 are suppressed");
    // 400 ms is >= 2x 200 ms: notable escalation breaks through with suppressed=5
    check(limiter.Allow(t + 2'000'000'000ull, 400, suppressed) && suppressed == 5,
          "2x wait escalation breaks through with 5 suppressed");
    // 799 ms is < 2x 400 ms: suppressed
    check(!limiter.Allow(t + 3'000'000'000ull, 799, suppressed), "sub-2x wait after escalation is suppressed");
    // 800 ms is >= 2x 400 ms: breaks through with suppressed=1
    check(limiter.Allow(t + 4'000'000'000ull, 800, suppressed) && suppressed == 1,
          "second 2x escalation breaks through with 1 suppressed");
    // one more suppressed before window ends
    check(!limiter.Allow(t + 5'000'000'000ull, 200, suppressed), "suppressed before window end");
    // after 10 s, window resets and reports the 1 suppressed line
    check(limiter.Allow(t + late_fence::kWindowNs, 160, suppressed) && suppressed == 1,
          "new window allows event and reports prior suppressed count");
    check(limiter.Allow(t + late_fence::kWindowNs + 1'000'000ull, 160, suppressed) && suppressed == 0,
          "subsequent event in new window has 0 suppressed");
  }

  // compilation overlap tracking and nested scopes
  {
    late_fence::CompileCounter counter;
    auto s0 = counter.Snapshot();
    check(counter.Overlapped(s0) == 0, "no compiles gives 0");
    {
      late_fence::CompilingScope outer(counter);
      late_fence::CompilingScope inner(counter);
      check(counter.active.load() == 1 && counter.started.load() == 1, "nested scope counts once");
      auto during = counter.Snapshot();
      check(counter.Overlapped(during) == 1, "active compile at Signal counted");
    }
    check(counter.active.load() == 0, "active returns to 0 after scope");
    check(counter.Overlapped(s0) == 1, "compile that ran entirely during wait counted");
    {
      late_fence::CompilingScope second(counter);
    }
    check(counter.Overlapped(s0) == 2, "two compiles during wait counted");
  }

  if (failures)
    return 1;
  std::printf("late_fence: all passed\n");
  return 0;
}
