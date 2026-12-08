// contract: FencePollPolicy (d3d12_fence_poll.hpp) leaves active command batches intact across one-shot
// GetCompletedValue() polls (including repeated polls separated by new Signal epochs or GPU progress), and flushes
// promptly once polls stagnate for kFlushThresholdPolls consecutive calls or kFlushThresholdUs microseconds.
#include "../../src/d3d12/d3d12_fence_poll.hpp"
#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

int
fail(const char *msg, int line) {
  fprintf(stderr, "FAIL (line %d): %s\n", line, msg);
  return 1;
}

#define EXPECT(cond)                                                                                                   \
  do {                                                                                                                 \
    if (!(cond))                                                                                                       \
      return fail(#cond, __LINE__);                                                                                    \
  } while (0)

constexpr uint64_t kUs = 1000;
constexpr uint64_t kMs = 1000 * kUs;

int
test_oneshot_and_epochs() {
  mullion::FencePollPolicy policy;
  // consecutive 1-list submissions each followed by Signal + 1-shot GetCompletedValue() poll must never flush,
  // even when completed does not advance and >1 ms passes between submissions
  for (uint32_t epoch = 1; epoch <= 32; epoch++)
    EXPECT(!policy.Observe(10, epoch, uint64_t(epoch) * 2 * kMs));
  // up to kFlushThresholdPolls - 1 polls within one epoch under 1 ms also stay intact
  for (uint8_t i = 1; i < mullion::FencePollPolicy::kFlushThresholdPolls; i++)
    EXPECT(!policy.Observe(10, 40, 100 * kMs + uint64_t(i) * 10 * kUs));
  // a new Signal epoch resets the streak
  EXPECT(!policy.Observe(10, 41, 100 * kMs + 50 * kUs));
  EXPECT(!policy.Observe(10, 41, 100 * kMs + 60 * kUs));
  return 0;
}

int
test_spin_wait_and_age_flush() {
  mullion::FencePollPolicy policy;
  const uint64_t t0 = 500 * kMs;
  for (uint8_t i = 1; i < mullion::FencePollPolicy::kFlushThresholdPolls; i++)
    EXPECT(!policy.Observe(7, 1, t0 + uint64_t(i) * kUs));
  // poll #kFlushThresholdPolls flushes immediately
  EXPECT(policy.Observe(7, 1, t0 + uint64_t(mullion::FencePollPolicy::kFlushThresholdPolls) * kUs));
  // after triggering a flush, the streak resets so tight spin loops do not hammer flush on every single call
  EXPECT(!policy.Observe(7, 1, t0 + 10 * kUs));

  // sleeping poll loop: 2nd poll after >= kFlushThresholdUs (1 ms) flushes immediately
  mullion::FencePollPolicy slow_policy;
  EXPECT(!slow_policy.Observe(7, 2, t0));
  EXPECT(!slow_policy.Observe(7, 2, t0 + 999 * kUs));
  EXPECT(slow_policy.Observe(7, 2, t0 + 1000 * kUs));
  return 0;
}

int
test_progress_and_reset() {
  mullion::FencePollPolicy policy;
  const uint64_t t0 = 10 * kMs;
  // advancing completed value resets streak and timestamp without flushing
  for (uint64_t v = 1; v <= 16; v++) {
    EXPECT(!policy.Observe(v, 3, t0 + v * 2 * kMs));
    EXPECT(!policy.Observe(v, 3, t0 + v * 2 * kMs + 100 * kUs));
  }
  // ResetIfActive clears an active streak cleanly
  policy.ResetIfActive();
  for (uint8_t i = 1; i < mullion::FencePollPolicy::kFlushThresholdPolls; i++)
    EXPECT(!policy.Observe(16, 3, t0 + 50 * kMs + uint64_t(i) * kUs));
  EXPECT(policy.Observe(16, 3, t0 + 50 * kMs + 10 * kUs));
  return 0;
}

int
test_concurrent_pollers() {
  mullion::FencePollPolicy policy;
  std::atomic<uint32_t> flushes{0};
  constexpr uint32_t threads = 4;
  constexpr uint32_t iters = 2000;
  std::vector<std::thread> workers;
  workers.reserve(threads);
  for (uint32_t t = 0; t < threads; t++) {
    workers.emplace_back([&, t] {
      for (uint32_t i = 0; i < iters; i++) {
        if (policy.Observe(42, 1, uint64_t(i) * 100 + t))
          flushes.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto &w : workers)
    w.join();
  const uint32_t got = flushes.load();
  const uint32_t total = threads * iters;
  const uint32_t exact = total / mullion::FencePollPolicy::kFlushThresholdPolls;
  EXPECT(got >= exact / 2 && got <= exact);
  return 0;
}

} // namespace

int
main() {
  if (test_oneshot_and_epochs() || test_spin_wait_and_age_flush() || test_progress_and_reset() ||
      test_concurrent_pollers())
    return 1;
  printf("passed: fence poll policy host checks\n");
  return 0;
}
