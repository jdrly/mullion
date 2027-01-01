// contract: Metal 4 command buffer residency sets (metal4_ptr_set) and per-encoder blit/acceleration-structure
// hazard tracking (metal4_hazard_tracker) in src/winemetal/unix/mullion_metal4_state.h maintain exact pointer
// membership across growth, tombstones, rehash, and ownership transfers, and emit encoder barriers on RAW/WAW/WAR
// overlaps, stage switches, tracker overflow, force_barrier, TLAS reads, and aliasable heap accesses without
// emitting barriers for disjoint ranges or overflowing uint64 range arithmetic.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "unix/mullion_metal4_state.h"

#define EXPECT(what)                                                                                                   \
  do {                                                                                                                 \
    if (!(what)) {                                                                                                     \
      std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what);                                                  \
      std::_Exit(1);                                                                                                   \
    }                                                                                                                  \
  } while (0)

enum : uint64_t {
  StageDispatch = 1ull << 0,
  StageBlit = 1ull << 1,
  StageAccel = 1ull << 2,
  StageAllCompute = StageDispatch | StageBlit | StageAccel,
};

static void *
Ptr(uintptr_t n) {
  return reinterpret_cast<void *>(n * 64u);
}

static void
TestPtrSetEmptyAndNull() {
  struct metal4_ptr_set set = {};
  EXPECT(set.capacity == 0 && set.count == 0 && set.used == 0 && set.entries == nullptr);
  EXPECT(!metal4_ptr_set_contains(&set, nullptr));
  EXPECT(!metal4_ptr_set_contains(&set, Ptr(1)));
  EXPECT(!metal4_ptr_set_contains(&set, METAL4_PTR_TOMBSTONE));
  EXPECT(!metal4_ptr_set_remove(&set, nullptr));
  EXPECT(!metal4_ptr_set_remove(&set, Ptr(1)));
  EXPECT(!metal4_ptr_set_remove(&set, METAL4_PTR_TOMBSTONE));

  // inserting NULL is a no-op returning true; inserting the tombstone sentinel is rejected
  EXPECT(metal4_ptr_set_insert(&set, nullptr));
  EXPECT(set.count == 0 && set.used == 0 && set.capacity == 0);
  EXPECT(!metal4_ptr_set_insert(&set, METAL4_PTR_TOMBSTONE));
  EXPECT(set.count == 0 && set.used == 0 && set.capacity == 0);

  metal4_ptr_set_clear(&set);
  metal4_ptr_set_destroy(&set);
  EXPECT(set.capacity == 0 && set.count == 0 && set.used == 0);
}

static void
TestPtrSetDuplicatesGrowAndRehash() {
  struct metal4_ptr_set set = {};
  // insert 100 distinct pointers, triggering multiple capacity doublings (16 -> 32 -> 64 -> 128 -> 256)
  for (uintptr_t i = 1; i <= 100; i++) {
    EXPECT(metal4_ptr_set_insert(&set, Ptr(i)));
    EXPECT(set.count == i);
  }
  EXPECT(set.capacity >= 256);

  // duplicate inserts keep count and used unchanged
  size_t used_before = set.used;
  for (uintptr_t i = 1; i <= 100; i++) {
    EXPECT(metal4_ptr_set_insert(&set, Ptr(i)));
    EXPECT(metal4_ptr_set_contains(&set, Ptr(i)));
  }
  EXPECT(set.count == 100 && set.used == used_before);
  EXPECT(!metal4_ptr_set_contains(&set, Ptr(101)));

  // remove half, verify remaining entries are still reachable across tombstones
  for (uintptr_t i = 1; i <= 100; i += 2)
    EXPECT(metal4_ptr_set_remove(&set, Ptr(i)));
  EXPECT(set.count == 50);
  // removing an already-removed pointer returns false
  EXPECT(!metal4_ptr_set_remove(&set, Ptr(1)));
  EXPECT(!metal4_ptr_set_contains(&set, METAL4_PTR_TOMBSTONE));
  for (uintptr_t i = 1; i <= 100; i++)
    EXPECT(metal4_ptr_set_contains(&set, Ptr(i)) == ((i % 2) == 0));

  // churn inserts/removes at low live count to trigger tombstone-only in-place rehash without unbounded growth
  struct metal4_ptr_set churn = {};
  EXPECT(metal4_ptr_set_insert(&churn, Ptr(1)));
  size_t cap = churn.capacity;
  EXPECT(cap == 16);
  for (uintptr_t i = 2; i < 64; i++) {
    EXPECT(metal4_ptr_set_insert(&churn, Ptr(i)));
    EXPECT(metal4_ptr_set_remove(&churn, Ptr(i)));
  }
  EXPECT(churn.count == 1);
  EXPECT(churn.capacity == cap);
  EXPECT(metal4_ptr_set_contains(&churn, Ptr(1)));

  // re-inserting an existing element behind a tombstone must not duplicate it
  for (uintptr_t i = 1; i <= 6; i++)
    EXPECT(metal4_ptr_set_insert(&churn, Ptr(1000 + i)));
  for (uintptr_t i = 1; i <= 3; i++)
    EXPECT(metal4_ptr_set_remove(&churn, Ptr(1000 + i)));
  size_t count_before = churn.count;
  for (uintptr_t i = 4; i <= 6; i++)
    EXPECT(metal4_ptr_set_insert(&churn, Ptr(1000 + i)));
  EXPECT(churn.count == count_before);

  // clear resets count and used while keeping backing storage reusable
  size_t cap_before_clear = set.capacity;
  metal4_ptr_set_clear(&set);
  EXPECT(set.count == 0 && set.used == 0 && set.capacity == cap_before_clear);
  EXPECT(!metal4_ptr_set_contains(&set, Ptr(2)));
  EXPECT(metal4_ptr_set_insert(&set, Ptr(2)));
  EXPECT(set.count == 1 && metal4_ptr_set_contains(&set, Ptr(2)));

  metal4_ptr_set_destroy(&set);
  metal4_ptr_set_destroy(&churn);
}

static void
TestPtrSetTransfer() {
  // empty -> empty transfer
  struct metal4_ptr_set a = {}, b = {};
  metal4_ptr_set_transfer(&b, &a);
  EXPECT(a.count == 0 && a.capacity == 0 && a.entries == nullptr);
  EXPECT(b.count == 0 && b.capacity == 0 && b.entries == nullptr);

  // populated -> empty transfer
  for (uintptr_t i = 1; i <= 20; i++)
    EXPECT(metal4_ptr_set_insert(&a, Ptr(i)));
  void **orig_entries = a.entries;
  metal4_ptr_set_transfer(&b, &a);
  EXPECT(a.count == 0 && a.used == 0 && a.capacity == 0 && a.entries == nullptr);
  EXPECT(b.count == 20 && b.entries == orig_entries);
  for (uintptr_t i = 1; i <= 20; i++)
    EXPECT(metal4_ptr_set_contains(&b, Ptr(i)));

  // self-transfer is a no-op
  metal4_ptr_set_transfer(&b, &b);
  EXPECT(b.count == 20 && b.entries == orig_entries);

  // empty -> populated transfer frees old destination backing storage cleanly
  metal4_ptr_set_transfer(&b, &a);
  EXPECT(b.count == 0 && b.capacity == 0 && b.entries == nullptr);

  // single-element carried -> allocations ownership transfer pattern
  struct metal4_ptr_set carried = {}, allocations = {};
  for (uintptr_t i = 1; i <= 10; i++)
    EXPECT(metal4_ptr_set_insert(&carried, Ptr(i)));
  for (uintptr_t i = 1; i <= 5; i++) {
    EXPECT(metal4_ptr_set_remove(&carried, Ptr(i)));
    EXPECT(metal4_ptr_set_insert(&allocations, Ptr(i)));
  }
  EXPECT(carried.count == 5 && allocations.count == 5);
  for (uintptr_t i = 1; i <= 5; i++)
    EXPECT(!metal4_ptr_set_contains(&carried, Ptr(i)) && metal4_ptr_set_contains(&allocations, Ptr(i)));
  for (uintptr_t i = 6; i <= 10; i++)
    EXPECT(metal4_ptr_set_contains(&carried, Ptr(i)) && !metal4_ptr_set_contains(&allocations, Ptr(i)));

  metal4_ptr_set_destroy(&carried);
  metal4_ptr_set_destroy(&allocations);
}

static void
TestRangeEndOverflowClamping() {
  EXPECT(metal4_range_end(0, 0) == 0);
  EXPECT(metal4_range_end(100, 50) == 150);
  EXPECT(metal4_range_end(0, UINT64_MAX) == UINT64_MAX);
  EXPECT(metal4_range_end(UINT64_MAX, 0) == UINT64_MAX);
  EXPECT(metal4_range_end(UINT64_MAX, 1) == UINT64_MAX);
  EXPECT(metal4_range_end(UINT64_MAX - 10, 20) == UINT64_MAX);
  EXPECT(metal4_range_end(100, UINT64_MAX) == UINT64_MAX);

  // buffer range calc near UINT64_MAX clamps without wraparound
  auto non_heap = metal4_buffer_range_calc(Ptr(1), nullptr, false, 0, 0, 0, UINT64_MAX - 8, 64);
  EXPECT(non_heap.key == Ptr(1) && non_heap.start == UINT64_MAX - 8 && non_heap.end == UINT64_MAX && !non_heap.is_heap);

  auto heap_overflow = metal4_buffer_range_calc(Ptr(1), Ptr(2), true, UINT64_MAX - 16, 128, 128, 8, 64);
  EXPECT(heap_overflow.key == Ptr(2) && heap_overflow.start == UINT64_MAX - 8 && heap_overflow.end == UINT64_MAX &&
         heap_overflow.is_heap);

  // offset past buffer span falls back to full buffer placement range
  auto past_end = metal4_buffer_range_calc(Ptr(1), Ptr(2), true, 1024, 256, 256, 512, 64);
  EXPECT(past_end.key == Ptr(2) && past_end.start == 1024 && past_end.end == 1280 && past_end.is_heap);

  // zero length or null buffer produces empty range
  auto zero_len = metal4_buffer_range_calc(Ptr(1), nullptr, false, 0, 0, 0, 0, 0);
  EXPECT(zero_len.key == nullptr && zero_len.start == 0 && zero_len.end == 0);
}

static void
TestHazardDisjointAndRawWawWar() {
  struct metal4_hazard_tracker t = {};
  const void *bufA = Ptr(1);
  const void *bufB = Ptr(2);

  // disjoint subranges on same buffer emit ZERO barrier (half-open boundary [0, 64) vs [64, 128))
  struct metal4_range_entry r1 = {bufA, 0, 64, false};
  struct metal4_range_entry w1 = {bufB, 0, 64, false};
  auto b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &r1, 1, &w1, 1, false, false);
  EXPECT(!b.emit);

  struct metal4_range_entry r2 = {bufA, 64, 128, false};
  struct metal4_range_entry w2 = {bufB, 64, 128, false};
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &r2, 1, &w2, 1, false, false);
  EXPECT(!b.emit);

  // RAR on overlapping range emits ZERO barrier
  struct metal4_range_entry r3 = {bufA, 32, 96, false};
  struct metal4_range_entry w3 = {bufB, 128, 192, false};
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &r3, 1, &w3, 1, false, false);
  EXPECT(!b.emit);

  // RAW: reading [32, 80) of bufB overlaps prior writes [0, 64) and [64, 128) -> MUST emit barrier
  struct metal4_range_entry raw_r = {bufB, 32, 80, false};
  struct metal4_range_entry raw_w = {Ptr(3), 0, 64, false};
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &raw_r, 1, &raw_w, 1, false, false);
  EXPECT(b.emit && b.after_stages == StageBlit && b.before_stages == StageBlit && !b.resource_alias);

  // WAW: writing [32, 96) of Ptr(3) overlaps prior write [0, 64) -> MUST emit barrier
  struct metal4_range_entry waw_w = {Ptr(3), 32, 96, false};
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, nullptr, 0, &waw_w, 1, false, false);
  EXPECT(b.emit && b.after_stages == StageBlit && b.before_stages == StageBlit && !b.resource_alias);

  // WAR: read [0, 64) of bufA, then write [63, 128) of bufA -> MUST emit barrier
  metal4_hazard_reset(&t);
  struct metal4_range_entry war_r = {bufA, 0, 64, false};
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &war_r, 1, nullptr, 0, false, false);
  EXPECT(!b.emit);
  struct metal4_range_entry war_w = {bufA, 63, 128, false};
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, nullptr, 0, &war_w, 1, false, false);
  EXPECT(b.emit && b.after_stages == StageBlit && b.before_stages == StageBlit && !b.resource_alias);
}

static void
TestHazard64SlotOverflowAndSubsumption() {
  struct metal4_hazard_tracker t = {};

  // 64 disjoint writes fill the tracker with zero barriers
  for (uint32_t i = 0; i < METAL4_HAZARD_SLOTS; i++) {
    struct metal4_range_entry w = {Ptr(i + 1), 0, 64, false};
    auto b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, nullptr, 0, &w, 1, false, false);
    EXPECT(!b.emit);
  }
  EXPECT(t.write_count == METAL4_HAZARD_SLOTS);

  // 65th disjoint write overflows the 64-slot tracker -> MUST emit barrier and reset to count 1
  struct metal4_range_entry w65 = {Ptr(100), 0, 64, false};
  auto b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, nullptr, 0, &w65, 1, false, false);
  EXPECT(b.emit && b.after_stages == StageBlit && b.before_stages == StageBlit);
  EXPECT(t.write_count == 1);

  // 65 disjoint reads set reads_overflowed without a barrier; next disjoint write MUST emit barrier
  metal4_hazard_reset(&t);
  for (uint32_t i = 0; i < METAL4_HAZARD_SLOTS + 1; i++) {
    struct metal4_range_entry r = {Ptr(i + 1), 0, 64, false};
    b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &r, 1, nullptr, 0, false, false);
    EXPECT(!b.emit);
  }
  EXPECT(t.reads_overflowed);
  struct metal4_range_entry disjoint_w = {Ptr(999), 0, 64, false};
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, nullptr, 0, &disjoint_w, 1, false, false);
  EXPECT(b.emit);
  EXPECT(!t.reads_overflowed && t.write_count == 1);

  // subsumption merges narrower/wider ranges on the same key without consuming extra slots
  metal4_hazard_reset(&t);
  struct metal4_range_entry narrow = {Ptr(1), 16, 32, false};
  struct metal4_range_entry wide = {Ptr(1), 0, 64, true};
  EXPECT(metal4_range_list_add(t.reads, &t.read_count, &narrow));
  EXPECT(metal4_range_list_add(t.reads, &t.read_count, &wide));
  EXPECT(t.read_count == 1 && t.reads[0].start == 0 && t.reads[0].end == 64 && t.reads[0].is_heap);
  struct metal4_range_entry sub = {Ptr(1), 8, 24, false};
  EXPECT(metal4_range_list_add(t.reads, &t.read_count, &sub));
  EXPECT(t.read_count == 1 && t.reads[0].start == 0 && t.reads[0].end == 64 && t.reads[0].is_heap);
}

static void
TestHazardStageSwitchForceAndHeaps() {
  struct metal4_hazard_tracker t = {};
  const void *heap = Ptr(50);

  // force_barrier with no prior work emits ZERO barrier
  struct metal4_range_entry r0 = {Ptr(1), 0, 64, false};
  auto b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &r0, 1, nullptr, 0, true, false);
  EXPECT(!b.emit);

  // force_barrier with prior work emits barrier even on disjoint resources
  struct metal4_range_entry r1 = {Ptr(2), 0, 64, false};
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &r1, 1, nullptr, 0, true, false);
  EXPECT(b.emit && b.after_stages == StageBlit && b.before_stages == StageBlit);

  // stage switch Blit -> AccelerationStructure emits barrier even on disjoint resources
  struct metal4_range_entry as_w = {Ptr(3), 0, UINT64_MAX, false};
  b = metal4_hazard_plan_sync(&t, StageAccel, StageDispatch, nullptr, 0, &as_w, 1, false, true);
  EXPECT(b.emit && b.after_stages == StageBlit && b.before_stages == StageAccel);
  EXPECT(t.has_accel_writes);

  // flush to compute dispatch emits Accel -> Dispatch barrier, then becomes a no-op
  b = metal4_hazard_plan_flush(&t, StageDispatch, StageBlit | StageAccel);
  EXPECT(b.emit && b.after_stages == StageAccel && b.before_stages == StageDispatch && !b.resource_alias);
  b = metal4_hazard_plan_flush(&t, StageDispatch, StageBlit | StageAccel);
  EXPECT(!b.emit);

  // compute work followed by blit emits Dispatch -> Blit barrier
  t.has_compute_work = true;
  struct metal4_range_entry blit_w = {Ptr(4), 0, 64, false};
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, nullptr, 0, &blit_w, 1, false, false);
  EXPECT(b.emit && b.after_stages == StageDispatch && b.before_stages == StageBlit);
  EXPECT(!t.has_compute_work);

  // placement non-aliasable heap: disjoint placements on same heap emit ZERO barrier
  metal4_hazard_reset(&t);
  auto p1 = metal4_buffer_range_calc(Ptr(10), heap, true, 0, 4096, 4096, 0, 256);
  auto p2 = metal4_buffer_range_calc(Ptr(11), heap, true, 4096, 4096, 4096, 0, 256);
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, nullptr, 0, &p1, 1, false, false);
  EXPECT(!b.emit);
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, nullptr, 0, &p2, 1, false, false);
  EXPECT(!b.emit);

  // overlapping subrange on same placement heap emits barrier WITH resource_alias
  auto p1_overlap = metal4_buffer_range_calc(Ptr(10), heap, true, 0, 4096, 4096, 128, 256);
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &p1_overlap, 1, nullptr, 0, false, false);
  EXPECT(b.emit && b.resource_alias);

  // aliasable or non-placement heap: separate resources map to full heap [0, UINT64_MAX) and serialize WITH resource_alias
  metal4_hazard_reset(&t);
  auto a1 = metal4_buffer_range_calc(Ptr(20), heap, false, 0, 4096, 4096, 0, 64);
  auto a2 = metal4_buffer_range_calc(Ptr(21), heap, false, 8192, 4096, 4096, 0, 64);
  EXPECT(a1.key == heap && a1.start == 0 && a1.end == UINT64_MAX && a1.is_heap);
  EXPECT(a2.key == heap && a2.start == 0 && a2.end == UINT64_MAX && a2.is_heap);
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, nullptr, 0, &a1, 1, false, false);
  EXPECT(!b.emit);
  b = metal4_hazard_plan_sync(&t, StageBlit, StageDispatch, &a2, 1, nullptr, 0, false, false);
  EXPECT(b.emit && b.resource_alias);

  // placement resource with zero allocated_size falls back conservatively to full heap
  auto zero_alloc = metal4_resource_range_calc(Ptr(22), heap, true, 512, 0);
  EXPECT(zero_alloc.key == heap && zero_alloc.start == 0 && zero_alloc.end == UINT64_MAX && zero_alloc.is_heap);

  // memory barrier widens stages and visibility when heap/blit hazards are pending, narrows when clean
  b = metal4_hazard_plan_memory_barrier(&t, StageDispatch, StageAllCompute, false);
  EXPECT(b.emit && b.after_stages == (StageDispatch | StageBlit) && b.before_stages == StageAllCompute &&
         b.resource_alias);
  b = metal4_hazard_plan_memory_barrier(&t, StageDispatch, StageAllCompute, false);
  EXPECT(b.emit && b.after_stages == StageDispatch && b.before_stages == StageDispatch && !b.resource_alias);
  b = metal4_hazard_plan_memory_barrier(&t, StageDispatch, StageAllCompute, true);
  EXPECT(b.emit && b.after_stages == StageDispatch && b.before_stages == StageDispatch && b.resource_alias);

  // TLAS read serializes subsequent AS write or heap-backed write
  metal4_hazard_reset(&t);
  struct metal4_range_entry tlas_dst = {Ptr(30), 0, UINT64_MAX, false};
  b = metal4_hazard_plan_sync(&t, StageAccel, StageDispatch, nullptr, 0, &tlas_dst, 1, false, true);
  EXPECT(!b.emit);
  t.has_tlas_reads = true;
  struct metal4_range_entry other_as = {Ptr(31), 0, UINT64_MAX, false};
  b = metal4_hazard_plan_sync(&t, StageAccel, StageDispatch, nullptr, 0, &other_as, 1, false, true);
  EXPECT(b.emit && b.after_stages == StageAccel && b.before_stages == StageAccel);

  metal4_hazard_reset(&t);
  b = metal4_hazard_plan_sync(&t, StageAccel, StageDispatch, nullptr, 0, &tlas_dst, 1, false, true);
  EXPECT(!b.emit);
  t.has_tlas_reads = true;
  auto heap_w = metal4_buffer_range_calc(Ptr(32), heap, true, 0, 1024, 1024, 0, 64);
  b = metal4_hazard_plan_sync(&t, StageAccel, StageDispatch, nullptr, 0, &heap_w, 1, false, false);
  EXPECT(b.emit && b.resource_alias);
}

static void
TestConcurrentIndependentInstances() {
  struct metal4_ptr_set shared_set = {};
  for (uintptr_t i = 1; i <= 64; i++)
    EXPECT(metal4_ptr_set_insert(&shared_set, Ptr(i)));
  struct metal4_range_entry shared_ranges[4] = {
      {Ptr(1), 0, 64, false},
      {Ptr(2), 128, 256, false},
      {Ptr(3), 0, 4096, true},
      {Ptr(4), 64, 128, false},
  };

  std::vector<std::thread> threads;
  for (int tid = 0; tid < 4; tid++) {
    threads.emplace_back([tid, &shared_set, &shared_ranges]() {
      for (uintptr_t i = 1; i <= 64; i++)
        EXPECT(metal4_ptr_set_contains(&shared_set, Ptr(i)));
      EXPECT(!metal4_ptr_set_contains(&shared_set, Ptr(65)));
      struct metal4_range_entry probe = {Ptr(2), 200, 300, false};
      EXPECT(metal4_range_list_overlaps(shared_ranges, 4, &probe));
      struct metal4_range_entry miss = {Ptr(2), 0, 128, false};
      EXPECT(!metal4_range_list_overlaps(shared_ranges, 4, &miss));

      struct metal4_ptr_set set = {};
      struct metal4_hazard_tracker tracker = {};
      uintptr_t base = static_cast<uintptr_t>(tid + 1) * 1000u;
      for (uintptr_t i = 1; i <= 128; i++) {
        EXPECT(metal4_ptr_set_insert(&set, Ptr(base + i)));
        struct metal4_range_entry w = {Ptr(base + i), 0, 64, false};
        auto b = metal4_hazard_plan_sync(&tracker, StageBlit, StageDispatch, nullptr, 0, &w, 1, false, false);
        EXPECT(b.emit == (i == METAL4_HAZARD_SLOTS + 1));
      }
      for (uintptr_t i = 1; i <= 128; i += 2)
        EXPECT(metal4_ptr_set_remove(&set, Ptr(base + i)));
      EXPECT(set.count == 64);
      metal4_ptr_set_destroy(&set);
    });
  }
  for (auto &th : threads)
    th.join();
  metal4_ptr_set_destroy(&shared_set);
}

int
main() {
  TestPtrSetEmptyAndNull();
  TestPtrSetDuplicatesGrowAndRehash();
  TestPtrSetTransfer();
  TestRangeEndOverflowClamping();
  TestHazardDisjointAndRawWawWar();
  TestHazard64SlotOverflowAndSubsumption();
  TestHazardStageSwitchForceAndHeaps();
  TestConcurrentIndependentInstances();
  std::puts("passed");
  return 0;
}
