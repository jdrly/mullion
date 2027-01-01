#ifndef MULLION_METAL4_STATE_H
#define MULLION_METAL4_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define METAL4_PTR_TOMBSTONE ((void *)(uintptr_t)1)

struct metal4_ptr_set {
  void **entries;
  size_t capacity;
  size_t count;
  size_t used;
};

static inline bool
metal4_ptr_valid(const void *ptr) {
  return ptr != NULL && ptr != METAL4_PTR_TOMBSTONE;
}

static inline size_t
metal4_ptr_hash(const void *ptr) {
  uint64_t h = (uint64_t)(uintptr_t)ptr;
  h = (h >> 4) * 11400714819323198485ull;
  return (size_t)(h ^ (h >> 32));
}

static inline bool
metal4_ptr_set_grow(struct metal4_ptr_set *set, size_t min_capacity) {
  size_t capacity = set->capacity ? set->capacity : 16;
  while (capacity < min_capacity) {
    if (capacity > SIZE_MAX / 2)
      return false;
    capacity <<= 1;
  }
  void **entries = (void **)calloc(capacity, sizeof(*entries));
  if (!entries)
    return false;
  size_t mask = capacity - 1;
  for (size_t i = 0; i < set->capacity; i++) {
    void *ptr = set->entries[i];
    if (!metal4_ptr_valid(ptr))
      continue;
    size_t slot = metal4_ptr_hash(ptr) & mask;
    while (entries[slot])
      slot = (slot + 1) & mask;
    entries[slot] = ptr;
  }
  free(set->entries);
  set->entries = entries;
  set->capacity = capacity;
  set->used = set->count;
  return true;
}

static inline bool
metal4_ptr_set_contains(const struct metal4_ptr_set *set, const void *ptr) {
  if (!set->count || !metal4_ptr_valid(ptr))
    return false;
  size_t mask = set->capacity - 1;
  size_t slot = metal4_ptr_hash(ptr) & mask;
  for (;;) {
    void *entry = set->entries[slot];
    if (entry == ptr)
      return true;
    if (!entry)
      return false;
    slot = (slot + 1) & mask;
  }
}

static inline bool
metal4_ptr_set_insert(struct metal4_ptr_set *set, void *ptr) {
  if (!ptr)
    return true;
  if (ptr == METAL4_PTR_TOMBSTONE)
    return false;
  if (set->used >= set->capacity / 2) {
    size_t target;
    if (set->count * 2 >= set->capacity) {
      if (set->capacity > SIZE_MAX / 2)
        return false;
      target = set->capacity ? set->capacity * 2 : 16;
    } else {
      target = set->capacity;
    }
    if (!metal4_ptr_set_grow(set, target))
      return false;
  }
  size_t mask = set->capacity - 1;
  size_t slot = metal4_ptr_hash(ptr) & mask;
  size_t first_tombstone = SIZE_MAX;
  for (;;) {
    void *entry = set->entries[slot];
    if (entry == ptr)
      return true;
    if (!entry) {
      size_t dst = first_tombstone != SIZE_MAX ? first_tombstone : slot;
      set->entries[dst] = ptr;
      set->count++;
      if (first_tombstone == SIZE_MAX)
        set->used++;
      return true;
    }
    if (entry == METAL4_PTR_TOMBSTONE && first_tombstone == SIZE_MAX)
      first_tombstone = slot;
    slot = (slot + 1) & mask;
  }
}

static inline bool
metal4_ptr_set_remove(struct metal4_ptr_set *set, const void *ptr) {
  if (!set->count || !metal4_ptr_valid(ptr))
    return false;
  size_t mask = set->capacity - 1;
  size_t slot = metal4_ptr_hash(ptr) & mask;
  for (;;) {
    void *entry = set->entries[slot];
    if (entry == ptr) {
      set->entries[slot] = METAL4_PTR_TOMBSTONE;
      set->count--;
      return true;
    }
    if (!entry)
      return false;
    slot = (slot + 1) & mask;
  }
}

static inline void
metal4_ptr_set_clear(struct metal4_ptr_set *set) {
  if (set->used && set->entries)
    memset(set->entries, 0, set->capacity * sizeof(*set->entries));
  set->count = 0;
  set->used = 0;
}

static inline void
metal4_ptr_set_destroy(struct metal4_ptr_set *set) {
  free(set->entries);
  memset(set, 0, sizeof(*set));
}

static inline void
metal4_ptr_set_transfer(struct metal4_ptr_set *dst, struct metal4_ptr_set *src) {
  if (dst == src)
    return;
  free(dst->entries);
  *dst = *src;
  memset(src, 0, sizeof(*src));
}

struct metal4_range_entry {
  const void *key;
  uint64_t start;
  uint64_t end;
  bool is_heap;
};

#define METAL4_HAZARD_SLOTS 64

struct metal4_hazard_tracker {
  struct metal4_range_entry reads[METAL4_HAZARD_SLOTS];
  struct metal4_range_entry writes[METAL4_HAZARD_SLOTS];
  uint32_t read_count;
  uint32_t write_count;
  uint64_t active_stage;
  bool reads_overflowed;
  bool has_accel_writes;
  bool has_tlas_reads;
  bool has_heap_access;
  bool has_compute_work;
};

struct metal4_hazard_barrier {
  bool emit;
  uint64_t after_stages;
  uint64_t before_stages;
  bool resource_alias;
};

static inline void
metal4_hazard_reset(struct metal4_hazard_tracker *tracker) {
  tracker->read_count = 0;
  tracker->write_count = 0;
  tracker->active_stage = 0;
  tracker->reads_overflowed = false;
  tracker->has_accel_writes = false;
  tracker->has_tlas_reads = false;
  tracker->has_heap_access = false;
  tracker->has_compute_work = false;
}

static inline uint64_t
metal4_range_end(uint64_t start, uint64_t length) {
  return length > UINT64_MAX - start ? UINT64_MAX : start + length;
}

static inline bool
metal4_ranges_overlap(const struct metal4_range_entry *a, const struct metal4_range_entry *b) {
  return a->key == b->key && a->start < b->end && b->start < a->end;
}

static inline bool
metal4_range_list_overlaps(
    const struct metal4_range_entry *list, uint32_t count, const struct metal4_range_entry *entry
) {
  if (!entry->key || entry->start >= entry->end)
    return false;
  for (uint32_t i = 0; i < count; i++)
    if (metal4_ranges_overlap(&list[i], entry))
      return true;
  return false;
}

static inline bool
metal4_range_list_add(struct metal4_range_entry *list, uint32_t *count, const struct metal4_range_entry *entry) {
  if (!entry->key || entry->start >= entry->end)
    return true;
  for (uint32_t i = 0; i < *count; i++) {
    if (list[i].key != entry->key)
      continue;
    if (list[i].start <= entry->start && list[i].end >= entry->end) {
      list[i].is_heap |= entry->is_heap;
      return true;
    }
    if (entry->start <= list[i].start && entry->end >= list[i].end) {
      bool was_heap = list[i].is_heap;
      list[i] = *entry;
      list[i].is_heap |= was_heap;
      return true;
    }
  }
  if (*count >= METAL4_HAZARD_SLOTS)
    return false;
  list[(*count)++] = *entry;
  return true;
}

static inline struct metal4_range_entry
metal4_resource_range_calc(
    const void *resource_key, const void *heap_key, bool placement_non_aliasable,
    uint64_t heap_offset, uint64_t allocated_size
) {
  struct metal4_range_entry empty = {NULL, 0, 0, false};
  if (!resource_key)
    return empty;
  if (heap_key) {
    if (placement_non_aliasable && allocated_size) {
      struct metal4_range_entry r = {heap_key, heap_offset, metal4_range_end(heap_offset, allocated_size), true};
      return r;
    }
    struct metal4_range_entry r = {heap_key, 0, UINT64_MAX, true};
    return r;
  }
  struct metal4_range_entry r = {resource_key, 0, UINT64_MAX, false};
  return r;
}

static inline struct metal4_range_entry
metal4_buffer_range_calc(
    const void *buffer_key, const void *heap_key, bool placement_non_aliasable,
    uint64_t heap_offset, uint64_t allocated_size, uint64_t buffer_length,
    uint64_t offset, uint64_t length
) {
  struct metal4_range_entry empty = {NULL, 0, 0, false};
  if (!buffer_key || !length)
    return empty;
  if (heap_key) {
    if (placement_non_aliasable && allocated_size) {
      uint64_t span = buffer_length > allocated_size ? buffer_length : allocated_size;
      uint64_t clamped_off = offset < span ? offset : span;
      uint64_t avail = span - clamped_off;
      uint64_t clamped_len = length < avail ? length : avail;
      if (!clamped_len) {
        struct metal4_range_entry r = {heap_key, heap_offset, metal4_range_end(heap_offset, span), true};
        return r;
      }
      uint64_t start = metal4_range_end(heap_offset, clamped_off);
      struct metal4_range_entry r = {heap_key, start, metal4_range_end(start, clamped_len), true};
      return r;
    }
    struct metal4_range_entry r = {heap_key, 0, UINT64_MAX, true};
    return r;
  }
  struct metal4_range_entry r = {buffer_key, offset, metal4_range_end(offset, length), false};
  return r;
}

static inline struct metal4_hazard_barrier
metal4_hazard_plan_flush(
    struct metal4_hazard_tracker *tracker, uint64_t before_stage, uint64_t default_after_stages
) {
  struct metal4_hazard_barrier out = {false, 0, 0, false};
  if (!tracker->read_count && !tracker->write_count && !tracker->reads_overflowed)
    return out;
  out.emit = true;
  out.after_stages = tracker->active_stage ? tracker->active_stage : default_after_stages;
  out.before_stages = before_stage;
  out.resource_alias = tracker->has_heap_access;
  metal4_hazard_reset(tracker);
  return out;
}

static inline struct metal4_hazard_barrier
metal4_hazard_plan_sync(
    struct metal4_hazard_tracker *tracker, uint64_t stage, uint64_t dispatch_stage,
    const struct metal4_range_entry *reads, uint32_t read_count,
    const struct metal4_range_entry *writes, uint32_t write_count,
    bool force_barrier, bool sets_accel_write
) {
  struct metal4_hazard_barrier out = {false, 0, 0, false};
  bool has_prior = tracker->read_count || tracker->write_count || tracker->reads_overflowed ||
                   tracker->has_tlas_reads || tracker->has_compute_work;
  bool stage_switch =
      has_prior && ((tracker->active_stage && tracker->active_stage != stage) || tracker->has_compute_work);
  bool need_barrier = force_barrier || stage_switch;
  if (!need_barrier && tracker->reads_overflowed && write_count)
    need_barrier = true;
  if (!need_barrier && tracker->has_tlas_reads && sets_accel_write)
    need_barrier = true;
  for (uint32_t i = 0; !need_barrier && i < read_count; i++)
    if (metal4_range_list_overlaps(tracker->writes, tracker->write_count, &reads[i]))
      need_barrier = true;
  for (uint32_t i = 0; !need_barrier && i < write_count; i++) {
    if (metal4_range_list_overlaps(tracker->writes, tracker->write_count, &writes[i]) ||
        metal4_range_list_overlaps(tracker->reads, tracker->read_count, &writes[i]))
      need_barrier = true;
  }
  if (!need_barrier && write_count > METAL4_HAZARD_SLOTS - tracker->write_count)
    need_barrier = true;
  bool current_has_heap = false;
  for (uint32_t i = 0; i < read_count; i++)
    current_has_heap |= reads[i].is_heap;
  for (uint32_t i = 0; i < write_count; i++)
    current_has_heap |= writes[i].is_heap;
  if (!need_barrier && tracker->has_tlas_reads && current_has_heap && write_count)
    need_barrier = true;
  if (need_barrier && has_prior) {
    uint64_t after = tracker->active_stage ? tracker->active_stage : 0;
    if (tracker->has_compute_work)
      after |= dispatch_stage;
    if (!after)
      after = stage;
    out.emit = true;
    out.after_stages = after;
    out.before_stages = stage;
    out.resource_alias = tracker->has_heap_access || current_has_heap;
    metal4_hazard_reset(tracker);
  }
  tracker->active_stage = stage;
  tracker->has_heap_access |= current_has_heap;
  for (uint32_t i = 0; i < read_count; i++) {
    if (!metal4_range_list_add(tracker->reads, &tracker->read_count, &reads[i]))
      tracker->reads_overflowed = true;
  }
  for (uint32_t i = 0; i < write_count; i++)
    metal4_range_list_add(tracker->writes, &tracker->write_count, &writes[i]);
  if (sets_accel_write)
    tracker->has_accel_writes = true;
  return out;
}

static inline struct metal4_hazard_barrier
metal4_hazard_plan_memory_barrier(
    struct metal4_hazard_tracker *tracker, uint64_t dispatch_stage, uint64_t all_compute_stages, bool scope_aliases
) {
  bool has_pending = tracker->read_count || tracker->write_count || tracker->reads_overflowed ||
                     tracker->active_stage || tracker->has_compute_work;
  struct metal4_hazard_barrier out;
  out.emit = true;
  out.after_stages = dispatch_stage | tracker->active_stage;
  out.before_stages = has_pending ? all_compute_stages : dispatch_stage;
  out.resource_alias = scope_aliases || tracker->has_heap_access;
  metal4_hazard_reset(tracker);
  return out;
}

#endif
