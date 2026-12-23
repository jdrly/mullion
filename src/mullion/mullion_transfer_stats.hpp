#pragma once

#include "mullion_stats.hpp"
#include <array>

namespace mullion::transfer {

enum Event {
  Copies, Buffer, Native, Texels, Bytes, BackExact, BackOther, Predicated, Skipped, Hoisted, Region,
  Discards, Full, Partial, RT, DS, Other,
  Barrier, Rebind, Clear, CopyPass, Marker, Resolve, Compute, Query, CloseList, Misc,
  PresentCopy, Draw, Shown, Dropped, Count
};

using Recording = std::array<uint64_t, PresentCopy>;
inline std::atomic<uint64_t> totals[Count]{};

inline void
Add(Event event, uint64_t count = 1) {
  totals[event].fetch_add(count, std::memory_order_relaxed);
}

inline void
Submit(const Recording &recording, bool enabled = stats::on) {
  if (enabled)
    for (unsigned i = 0; i < recording.size(); ++i)
      if (recording[i])
        Add(Event(i), recording[i]);
}

struct Copy {
  Event path = Copies;
  uint64_t bytes = 0;
  bool back = false, exact = false;

  void
  record(Recording &counts) const {
    ++counts[Copies];
    ++counts[path];
    counts[Bytes] += bytes;
    if (back)
      ++counts[exact ? BackExact : BackOther];
  }

  void
  decide(bool skip) const {
    if (path == Copies)
      return;
    Recording counts{};
    counts[Predicated] = 1;
    counts[Skipped] = skip;
    if (!skip)
      record(counts);
    Submit(counts, true);
  }
};

template <typename Region>
bool
Whole(const Region *region, uint64_t width, uint32_t height, uint32_t subresources) {
  if (!region)
    return true;
  if (region->FirstSubresource || region->NumSubresources != subresources)
    return false;
  if (!region->NumRects)
    return true;
  for (uint32_t i = 0; region->pRects && i < region->NumRects; ++i) {
    auto &rect = region->pRects[i];
    if (!rect.left && !rect.top && rect.right == int64_t(width) && rect.bottom == int64_t(height))
      return true;
  }
  return false;
}

inline std::string
Section(double, uint64_t presents) {
  static constexpr const char *names[] = {
      "copies", "buf", "native", "texels", "bytes", "backExact", "backOther", "pred", "skip", "hoist", "region",
      "discard", "full", "partial", "rt", "ds", "other",
      "barrier", "rebind", "clear", "copy", "marker", "resolve", "compute", "query", "close", "misc",
      "presentCopy", "draw", "shown", "drop"
  };
  static_assert(std::size(names) == Count);
  std::string text;
  for (unsigned i = 0; i < Count; ++i)
    if (auto delta = totals[i].exchange(0, std::memory_order_relaxed)) {
      if (text.empty())
        text = "presents=" + std::to_string(presents);
      text.append(" ").append(names[i]).append("=").append(std::to_string(delta));
    }
  return text;
}

}
