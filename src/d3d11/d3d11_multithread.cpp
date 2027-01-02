#include "d3d11_multithread.hpp"
#include "thread.hpp"
#include "util_bit.hpp"
#include "util_likely.hpp"
#include <atomic>

namespace mullion {

void d3d11_device_mutex::lock_slow() {
  const uint32_t tid = mullion::this_thread::get_id();
  // what the last owner did is there for this thread however it gets in, also when that turned the protection off
  uint64_t state = state_.load(std::memory_order_acquire);
  while (state & kProtected) {
    const uint32_t owner = uint32_t(state);
    if (!owner || owner == tid) {
      if (state_.compare_exchange_weak(state, (state + kOnce) | tid, std::memory_order_acquire))
        return;
      continue;
    }
    // better to spin here
#if defined(MULLION_ARCH_X86)
    _mm_pause();
#elif defined(MULLION_ARCH_ARM64)
    __asm__ __volatile__("yield");
#else
// do nothing
#endif
    state = state_.load(std::memory_order_acquire);
  }
}
void d3d11_device_mutex::unlock_slow() noexcept {
  const uint32_t tid = mullion::this_thread::get_id();
  uint64_t state = state_.load(std::memory_order_relaxed);
  // a thread that locked without protection, or before it was last turned off, holds nothing: the lock may be another's
  while (uint32_t(state) == tid) {
    const uint64_t left = state - kOnce;
    if (state_.compare_exchange_weak(state, left == (kProtected | tid) ? kProtected : left, std::memory_order_release,
                                     std::memory_order_relaxed))
      return;
  }
}

bool d3d11_device_mutex::set_protected(bool Protected) {
  const uint64_t before = Protected ? state_.fetch_or(kProtected) : state_.exchange(0);
  return before & kProtected;
}

}; // namespace mullion
