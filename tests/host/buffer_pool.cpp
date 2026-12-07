// contract: committed buffer pooling (d3d12_buffer_pool.hpp) buckets sizes monotonically with at most 25% overhead
// above 4 KiB and 256-byte alignment, reuses entries LIFO within matching (size, options) keys without cross-option
// aliasing, enforces byte and entry limits by FIFO eviction, rejects zero/oversized entries, and ages out stale
// entries without timestamp underflow.
#include "../../src/d3d12/d3d12_buffer_pool.hpp"
#include <cstdio>
#include <memory>
#include <vector>

namespace {

struct FakeAllocation {
  uint64_t id = 0;
  uint64_t size = 0;
  uint64_t options = 0;
};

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
test_bucketing() {
  const uint64_t widths[] = {
      0,      1,      16,     255,    256,    257,    511,    512,    1024,   2049,   4096,
      4097,   5120,   5121,   8192,   8193,   12288,  16384,  65535,  65536,  65537,  262144,
      1048576, 1048577, 4194304, 16777216,
  };
  uint64_t prev = 0;
  for (uint64_t w : widths) {
    const uint64_t b = mullion::PooledBufferBucketSize(w);
    EXPECT(b >= w);
    EXPECT(b >= 256);
    EXPECT(b >= prev);
    EXPECT((b % 256) == 0);
    if (w > 4096) {
      EXPECT((b % 1024) == 0);
      EXPECT(b * 4 <= w * 5);
    }
    prev = b;
  }
  EXPECT(mullion::PooledBufferBucketSize(1) == 256);
  EXPECT(mullion::PooledBufferBucketSize(256) == 256);
  EXPECT(mullion::PooledBufferBucketSize(257) == 512);
  EXPECT(mullion::PooledBufferBucketSize(4096) == 4096);
  EXPECT(mullion::PooledBufferBucketSize(4097) == 5120);
  EXPECT(mullion::PooledBufferBucketSize(8192) == 8192);
  EXPECT(mullion::PooledBufferBucketSize(8193) == 10240);
  return 0;
}

int
test_lifo_and_options_isolation() {
  using Pool = mullion::CommittedBufferPool<std::shared_ptr<FakeAllocation>>;
  Pool pool;
  std::vector<std::shared_ptr<FakeAllocation>> evicted;
  int64_t delta = 0;

  const mullion::PooledBufferKey key_a{4096, 0};
  const mullion::PooledBufferKey key_b{4096, 16};

  auto a1 = std::make_shared<FakeAllocation>(FakeAllocation{1, 4096, 0});
  auto a2 = std::make_shared<FakeAllocation>(FakeAllocation{2, 4096, 0});
  auto b1 = std::make_shared<FakeAllocation>(FakeAllocation{3, 4096, 16});

  EXPECT(pool.Insert(key_a, std::move(a1), 100, Pool::kMaxTotalBytes, evicted, delta));
  EXPECT(delta == 4096 && evicted.empty());
  EXPECT(pool.Insert(key_a, std::move(a2), 110, Pool::kMaxTotalBytes, evicted, delta));
  EXPECT(delta == 4096 && evicted.empty());
  EXPECT(pool.Insert(key_b, std::move(b1), 120, Pool::kMaxTotalBytes, evicted, delta));
  EXPECT(delta == 4096 && evicted.empty());
  EXPECT(pool.Count() == 3 && pool.Bytes() == 12288 && pool.Oldest() == 100);

  // LIFO within key_a: a2 comes out before a1, and key_b is isolated
  std::shared_ptr<FakeAllocation> out;
  uint64_t freed = 0;
  EXPECT(pool.Take(key_a, out, freed));
  EXPECT(freed == 4096 && out->id == 2);

  EXPECT(pool.Take(key_b, out, freed));
  EXPECT(freed == 4096 && out->id == 3 && out->options == 16);
  EXPECT(!pool.Take(key_b, out, freed));

  EXPECT(pool.Take(key_a, out, freed));
  EXPECT(freed == 4096 && out->id == 1);
  EXPECT(pool.Count() == 0 && pool.Bytes() == 0 && pool.Oldest() == 0);
  return 0;
}

int
test_caps_and_aging() {
  using Pool = mullion::CommittedBufferPool<std::shared_ptr<FakeAllocation>>;
  Pool pool;
  std::vector<std::shared_ptr<FakeAllocation>> evicted;
  int64_t delta = 0;

  // reject zero or oversized buffers
  auto zero = std::make_shared<FakeAllocation>(FakeAllocation{98, 0, 0});
  EXPECT(!pool.Insert({0, 0}, std::move(zero), 10, Pool::kMaxTotalBytes, evicted, delta));
  auto huge = std::make_shared<FakeAllocation>(FakeAllocation{99, Pool::kMaxBufferSize + 4096, 0});
  EXPECT(!pool.Insert({Pool::kMaxBufferSize + 4096, 0}, std::move(huge), 10, Pool::kMaxTotalBytes, evicted, delta));
  EXPECT(pool.Count() == 0 && pool.Bytes() == 0);

  // byte-cap FIFO eviction across distinct buckets
  const uint64_t cap = 16384;
  int64_t tracked_bytes = 0;
  for (uint64_t i = 1; i <= 5; i++) {
    const uint64_t sz = (i % 2) ? 4096 : 8192;
    auto a = std::make_shared<FakeAllocation>(FakeAllocation{i, sz, 0});
    evicted.clear();
    EXPECT(pool.Insert({sz, 0}, std::move(a), i * 100, cap, evicted, delta));
    tracked_bytes += delta;
    EXPECT(tracked_bytes == int64_t(pool.Bytes()));
    EXPECT(pool.Bytes() <= cap);
  }
  // inserted sizes: 4k(#1), 8k(#2), 4k(#3) -> 16k; then 8k(#4) evicts #1(4k) and #2(8k) -> 12k; then 4k(#5) -> 16k
  EXPECT(pool.Count() == 3 && pool.Bytes() == 16384 && pool.Oldest() == 300);

  // timestamp smaller than oldest must not underflow and evict
  evicted.clear();
  uint64_t evicted_bytes = 0;
  pool.EvictAged(250, Pool::kMaxAgeMs, evicted, evicted_bytes);
  EXPECT(evicted.empty() && evicted_bytes == 0 && pool.Count() == 3);

  // age sweep evicts only entries older than max_age (strictly >)
  pool.EvictAged(2350, Pool::kMaxAgeMs, evicted, evicted_bytes);
  // #3 at 300 (age 2050 > 2000) evicted; #4 at 400 (age 1950 <= 2000) and #5 at 500 kept
  EXPECT(evicted.size() == 1 && evicted[0]->id == 3 && evicted_bytes == 4096);
  EXPECT(pool.Count() == 2 && pool.Bytes() == 12288 && pool.Oldest() == 400);

  // age == 0 drains everything
  evicted.clear();
  pool.EvictAged(2350, 0, evicted, evicted_bytes);
  EXPECT(evicted.size() == 2 && evicted[0]->id == 4 && evicted[1]->id == 5 && evicted_bytes == 12288);
  EXPECT(pool.Count() == 0 && pool.Bytes() == 0 && pool.Oldest() == 0);

  // entry-count cap eviction
  const size_t total = Pool::kMaxEntries + 64;
  size_t total_evicted = 0;
  for (size_t i = 0; i < total; i++) {
    evicted.clear();
    auto a = std::make_shared<FakeAllocation>(FakeAllocation{i + 1, 256, 0});
    EXPECT(pool.Insert({256, 0}, std::move(a), i + 1, Pool::kMaxTotalBytes, evicted, delta));
    total_evicted += evicted.size();
  }
  EXPECT(pool.Count() == Pool::kMaxEntries);
  EXPECT(total_evicted == 64);
  EXPECT(pool.Bytes() == Pool::kMaxEntries * 256);
  return 0;
}

} // namespace

int
main() {
  if (test_bucketing() || test_lifo_and_options_isolation() || test_caps_and_aging())
    return 1;
  printf("passed: committed buffer pool host checks\n");
  return 0;
}
