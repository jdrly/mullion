#pragma once

#include <cstdint>

// how UpdateSubresource writes a buffer. nothing here knows Windows or Metal, so tests/gw2 builds it alone
namespace mullion::update {

// D3D11_COPY_FLAGS
constexpr uint32_t kNoOverwrite = 1, kDiscard = 2;

enum class Path {
  // the update has no effect
  Drop,
  // the buffer is renamed, or written as it is, by the CPU
  Discard,
  NoOverwrite,
  // a copy on the GPU, in order with the commands
  Copy,
};

struct Buffer {
  Path path;
  uint32_t offset, length;
};

// `left` and `right` are a D3D11_BOX's, or 0 and the buffer's size without one
constexpr Buffer
PlanBuffer(uint32_t size, uint32_t left, uint32_t right, bool constant_buffer, uint32_t flags) {
  if (right <= left)
    return {Path::Drop, 0, 0};
  const uint32_t length = right - left;
  const bool whole = !left && length == size;
  // D3D11.3 5.3.4.3.1 drops partial constant updates without flags or full-constant alignment.
  constexpr uint32_t constant_bytes = 16;
  if (constant_buffer && (left % constant_bytes || length % constant_bytes ||
                          (!whole && !(flags & (kDiscard | kNoOverwrite)))))
    return {Path::Drop, 0, 0};
  if (whole || (flags & kDiscard))
    return {Path::Discard, left, length};
  return {flags & kNoOverwrite ? Path::NoOverwrite : Path::Copy, left, length};
}

// writes a buffer the CPU renames (DynamicBuffer) as a map of it would. a discard takes the next suballocation of the
// buffer's allocation, which `advance` puts in order with the commands, or after the last a new allocation (`rename`)
template <typename Dynamic, typename Advance, typename Rename>
bool
WriteDynamic(Dynamic &dynamic, const Buffer &update, const void *data, Advance &&advance, Rename &&rename) {
  if (update.path == Path::Discard) {
    if (uint32_t next = dynamic.nextSuballocation())
      advance(next);
    else if (!rename())
      return false;
  }
  dynamic.immediateName()->updateContents(update.offset, data, update.length, dynamic.immediateSuballocation());
  return true;
}

} // namespace mullion::update
