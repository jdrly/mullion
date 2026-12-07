#ifndef MULLION_RESIDENCY_TRACKER_H
#define MULLION_RESIDENCY_TRACKER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// tracks allocations known to be committed in a global MTLResidencySet so Metal 4 command buffers only add genuinely
// non-global allocations to their per-command-buffer residency sets. staged additions become visible only after
// commit() returns, while removals take effect immediately so concurrent command-buffer commits always fail safe
// (falling back to the per-command-buffer residency set rather than omitting residency).

#define MULLION_PTR_SET_TOMBSTONE ((uintptr_t)1)

struct mullion_ptr_set {
  uintptr_t *slots;
  size_t capacity;
  size_t count;
  size_t used;
};

struct mullion_residency_tracker {
  struct mullion_ptr_set committed;
  struct mullion_ptr_set staged_adds;
};

static inline size_t
mullion_ptr_hash(uintptr_t key) {
  uint64_t x = (uint64_t)key;
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebull;
  x ^= x >> 31;
  return (size_t)x;
}

static inline void
mullion_ptr_set_init(struct mullion_ptr_set *set) {
  set->slots = NULL;
  set->capacity = 0;
  set->count = 0;
  set->used = 0;
}

static inline void
mullion_ptr_set_destroy(struct mullion_ptr_set *set) {
  free(set->slots);
  set->slots = NULL;
  set->capacity = 0;
  set->count = 0;
  set->used = 0;
}

static inline void
mullion_ptr_set_clear(struct mullion_ptr_set *set) {
  if (set->slots && set->used)
    memset(set->slots, 0, set->capacity * sizeof(uintptr_t));
  set->count = 0;
  set->used = 0;
}

static inline bool
mullion_ptr_set_rehash(struct mullion_ptr_set *set, size_t new_cap) {
  uintptr_t *next = (uintptr_t *)calloc(new_cap, sizeof(uintptr_t));
  if (!next)
    return false;
  size_t mask = new_cap - 1;
  for (size_t i = 0; i < set->capacity; i++) {
    uintptr_t k = set->slots[i];
    if (k == 0 || k == MULLION_PTR_SET_TOMBSTONE)
      continue;
    size_t idx = mullion_ptr_hash(k) & mask;
    while (next[idx] != 0)
      idx = (idx + 1) & mask;
    next[idx] = k;
  }
  free(set->slots);
  set->slots = next;
  set->capacity = new_cap;
  set->used = set->count;
  return true;
}

static inline bool
mullion_ptr_set_add(struct mullion_ptr_set *set, uintptr_t key) {
  if (key == 0 || key == MULLION_PTR_SET_TOMBSTONE)
    return false;
  if (set->capacity == 0) {
    if (!mullion_ptr_set_rehash(set, 64))
      return false;
  } else if ((set->used + 1) * 10 >= set->capacity * 7) {
    size_t next_cap = set->count * 2 >= set->capacity ? set->capacity * 2 : set->capacity;
    if (!mullion_ptr_set_rehash(set, next_cap))
      return false;
  }
  size_t mask = set->capacity - 1;
  size_t idx = mullion_ptr_hash(key) & mask;
  size_t first_tomb = set->capacity;
  for (;;) {
    uintptr_t cur = set->slots[idx];
    if (cur == key)
      return true;
    if (cur == 0) {
      if (first_tomb != set->capacity) {
        set->slots[first_tomb] = key;
      } else {
        set->slots[idx] = key;
        set->used++;
      }
      set->count++;
      return true;
    }
    if (cur == MULLION_PTR_SET_TOMBSTONE && first_tomb == set->capacity)
      first_tomb = idx;
    idx = (idx + 1) & mask;
  }
}

static inline bool
mullion_ptr_set_remove(struct mullion_ptr_set *set, uintptr_t key) {
  if (key == 0 || key == MULLION_PTR_SET_TOMBSTONE || set->count == 0)
    return false;
  size_t mask = set->capacity - 1;
  size_t idx = mullion_ptr_hash(key) & mask;
  for (;;) {
    uintptr_t cur = set->slots[idx];
    if (cur == 0)
      return false;
    if (cur == key) {
      set->slots[idx] = MULLION_PTR_SET_TOMBSTONE;
      set->count--;
      return true;
    }
    idx = (idx + 1) & mask;
  }
}

static inline bool
mullion_ptr_set_contains(const struct mullion_ptr_set *set, uintptr_t key) {
  if (key == 0 || key == MULLION_PTR_SET_TOMBSTONE || set->count == 0)
    return false;
  size_t mask = set->capacity - 1;
  size_t idx = mullion_ptr_hash(key) & mask;
  for (;;) {
    uintptr_t cur = set->slots[idx];
    if (cur == 0)
      return false;
    if (cur == key)
      return true;
    idx = (idx + 1) & mask;
  }
}

static inline void
mullion_residency_tracker_init(struct mullion_residency_tracker *tracker) {
  mullion_ptr_set_init(&tracker->committed);
  mullion_ptr_set_init(&tracker->staged_adds);
}

static inline void
mullion_residency_tracker_destroy(struct mullion_residency_tracker *tracker) {
  mullion_ptr_set_destroy(&tracker->committed);
  mullion_ptr_set_destroy(&tracker->staged_adds);
}

static inline void
mullion_residency_tracker_stage_add(struct mullion_residency_tracker *tracker, uintptr_t key) {
  // an allocation already committed stays committed; only newly added ones wait for commit()
  if (!mullion_ptr_set_contains(&tracker->committed, key))
    mullion_ptr_set_add(&tracker->staged_adds, key);
}

static inline void
mullion_residency_tracker_remove(struct mullion_residency_tracker *tracker, uintptr_t key) {
  mullion_ptr_set_remove(&tracker->staged_adds, key);
  mullion_ptr_set_remove(&tracker->committed, key);
}

static inline void
mullion_residency_tracker_remove_all(struct mullion_residency_tracker *tracker) {
  mullion_ptr_set_clear(&tracker->staged_adds);
  mullion_ptr_set_clear(&tracker->committed);
}

static inline void
mullion_residency_tracker_commit(struct mullion_residency_tracker *tracker) {
  if (tracker->staged_adds.count == 0)
    return;
  for (size_t i = 0; i < tracker->staged_adds.capacity; i++) {
    uintptr_t key = tracker->staged_adds.slots[i];
    if (key != 0 && key != MULLION_PTR_SET_TOMBSTONE)
      mullion_ptr_set_add(&tracker->committed, key);
  }
  mullion_ptr_set_clear(&tracker->staged_adds);
}

static inline bool
mullion_residency_tracker_contains_committed(const struct mullion_residency_tracker *tracker, uintptr_t key) {
  return mullion_ptr_set_contains(&tracker->committed, key);
}

#endif
