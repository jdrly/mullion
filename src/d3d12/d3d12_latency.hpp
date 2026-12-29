#pragma once

#include <memory>
#include <windows.h>

namespace mullion {

// a swap chain's count of the frames it may still queue. each frame on its way gives a count back when it is done,
// which may be after the swap chain is gone: whoever holds the semaphore keeps its handle open, so that a count never
// goes to another object the system gave the same handle
using LatencySemaphore = std::shared_ptr<void>;

inline LatencySemaphore
MakeLatencySemaphore(LONG count, LONG most) {
  return {CreateSemaphore(nullptr, count, most, nullptr), CloseHandle};
}

} // namespace mullion
