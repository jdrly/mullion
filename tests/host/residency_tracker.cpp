// contract: the global residency tracker (mullion_residency_tracker.h) exposes an allocation as committed only after
// commit() completes, clears removed allocations immediately (failing safe to per-command-buffer residency on races),
// and stays exact across rehashing, tombstones, re-additions, and remove_all().
#include "../../src/winemetal/unix/mullion_residency_tracker.h"
#include <cstdio>
#include <unordered_set>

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

int
test_stage_commit_remove() {
  struct mullion_residency_tracker t;
  mullion_residency_tracker_init(&t);

  const uintptr_t a = 0x10000010u;
  const uintptr_t b = 0x10000020u;
  const uintptr_t c = 0x10000030u;

  // sentinel keys are never admitted
  mullion_residency_tracker_stage_add(&t, 0);
  mullion_residency_tracker_stage_add(&t, 1);
  mullion_residency_tracker_commit(&t);
  EXPECT(!mullion_residency_tracker_contains_committed(&t, 0));
  EXPECT(!mullion_residency_tracker_contains_committed(&t, 1));

  // staged additions are not visible until commit()
  mullion_residency_tracker_stage_add(&t, a);
  mullion_residency_tracker_stage_add(&t, b);
  EXPECT(!mullion_residency_tracker_contains_committed(&t, a));
  EXPECT(!mullion_residency_tracker_contains_committed(&t, b));

  // removing a staged addition cancels it before commit()
  mullion_residency_tracker_remove(&t, b);
  mullion_residency_tracker_commit(&t);
  EXPECT(mullion_residency_tracker_contains_committed(&t, a));
  EXPECT(!mullion_residency_tracker_contains_committed(&t, b));

  // removing a committed entry hides it immediately even before commit()
  mullion_residency_tracker_remove(&t, a);
  EXPECT(!mullion_residency_tracker_contains_committed(&t, a));

  // re-adding a removed entry requires a fresh commit()
  mullion_residency_tracker_stage_add(&t, a);
  mullion_residency_tracker_stage_add(&t, c);
  EXPECT(!mullion_residency_tracker_contains_committed(&t, a));
  EXPECT(!mullion_residency_tracker_contains_committed(&t, c));
  mullion_residency_tracker_commit(&t);
  EXPECT(mullion_residency_tracker_contains_committed(&t, a));
  EXPECT(mullion_residency_tracker_contains_committed(&t, c));

  // re-staging an already-committed entry keeps it committed
  mullion_residency_tracker_stage_add(&t, a);
  EXPECT(mullion_residency_tracker_contains_committed(&t, a));

  // remove_all clears both committed and staged entries immediately
  mullion_residency_tracker_stage_add(&t, b);
  mullion_residency_tracker_remove_all(&t);
  EXPECT(!mullion_residency_tracker_contains_committed(&t, a));
  EXPECT(!mullion_residency_tracker_contains_committed(&t, c));
  mullion_residency_tracker_commit(&t);
  EXPECT(!mullion_residency_tracker_contains_committed(&t, b));

  mullion_residency_tracker_destroy(&t);
  return 0;
}

int
test_churn_and_rehash() {
  struct mullion_residency_tracker t;
  mullion_residency_tracker_init(&t);
  std::unordered_set<uintptr_t> ref_committed;
  std::unordered_set<uintptr_t> ref_staged;

  uint64_t rng = 0xdeadbeef12345678ull;
  auto next_rng = [&]() -> uint64_t {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
  };

  for (int step = 0; step < 12000; step++) {
    const uintptr_t key = uintptr_t(((next_rng() % 512) + 1) << 4);
    const uint64_t op = next_rng() % 10;
    if (op < 5) {
      mullion_residency_tracker_stage_add(&t, key);
      if (!ref_committed.count(key))
        ref_staged.insert(key);
    } else if (op < 8) {
      mullion_residency_tracker_remove(&t, key);
      ref_staged.erase(key);
      ref_committed.erase(key);
    } else if (op == 8) {
      mullion_residency_tracker_commit(&t);
      ref_committed.insert(ref_staged.begin(), ref_staged.end());
      ref_staged.clear();
    } else if ((step % 500) == 0) {
      mullion_residency_tracker_remove_all(&t);
      ref_staged.clear();
      ref_committed.clear();
    }
    if ((step % 100) == 0) {
      for (uintptr_t k = 16; k <= 512 * 16; k += 16) {
        const bool got = mullion_residency_tracker_contains_committed(&t, k);
        const bool want = ref_committed.count(k) != 0;
        EXPECT(got == want);
      }
    }
  }

  mullion_residency_tracker_destroy(&t);
  return 0;
}

} // namespace

int
main() {
  if (test_stage_commit_remove() || test_churn_and_rehash())
    return 1;
  printf("passed: residency tracker host checks\n");
  return 0;
}
