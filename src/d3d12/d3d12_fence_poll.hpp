#pragma once

#include <atomic>
#include <cstdint>

namespace mullion {

// decides when ID3D12Fence::GetCompletedValue() should flush batched command queues: non-blocking one-shot polls
// (such as allocator reclamation checks between 1-list submissions) leave an active batch intact, while repeated
// stagnant polls or a poll past kFlushThresholdUs flush promptly so spin-wait loops always make forward progress
class FencePollPolicy {
public:
  static constexpr uint8_t kFlushThresholdPolls = 4;
  static constexpr uint64_t kFlushThresholdUs = 1000;

  void
  ResetIfActive() {
    if ((state_.load(std::memory_order_relaxed) & 0xFFu) != 0)
      state_.store(0, std::memory_order_relaxed);
  }

  // observes a GetCompletedValue() poll while pending_signals > 0; returns true when batched queues should flush
  bool
  Observe(uint64_t completed, uint32_t signal_epoch, uint64_t now_ns) {
    const uint64_t cur_us = (now_ns / 1000u) & kTimeMask;
    const uint8_t cur_epoch = static_cast<uint8_t>(signal_epoch & 0xFFu);
    uint64_t prev = state_.load(std::memory_order_acquire);
    for (;;) {
      const uint8_t prev_streak = static_cast<uint8_t>(prev & 0xFFu);
      const uint8_t prev_epoch = static_cast<uint8_t>((prev >> 8) & 0xFFu);
      const uint64_t first_us = prev >> 16;
      const uint64_t prev_completed = last_completed_.load(std::memory_order_relaxed);
      if (prev_streak == 0 || prev_epoch != cur_epoch || prev_completed != completed) {
        last_completed_.store(completed, std::memory_order_relaxed);
        const uint64_t next = (cur_us << 16) | (uint64_t(cur_epoch) << 8) | 1u;
        if (state_.compare_exchange_weak(prev, next, std::memory_order_acq_rel, std::memory_order_acquire))
          return false;
        continue;
      }
      const uint8_t next_streak = prev_streak < 255 ? uint8_t(prev_streak + 1) : 255;
      const uint64_t delta_us = (cur_us - first_us) & kTimeMask;
      const uint64_t elapsed_us = delta_us < (uint64_t(1) << 47) ? delta_us : 0;
      if (next_streak >= kFlushThresholdPolls || elapsed_us >= kFlushThresholdUs) {
        if (state_.compare_exchange_weak(prev, 0, std::memory_order_acq_rel, std::memory_order_acquire))
          return true;
        continue;
      }
      const uint64_t next = (first_us << 16) | (uint64_t(cur_epoch) << 8) | uint64_t(next_streak);
      if (state_.compare_exchange_weak(prev, next, std::memory_order_acq_rel, std::memory_order_acquire))
        return false;
    }
  }

private:
  static constexpr uint64_t kTimeMask = (uint64_t(1) << 48) - 1;
  // packed [63:16] = first_poll_us (48 bits), [15:8] = signal_epoch low byte, [7:0] = consecutive stagnant poll streak
  std::atomic<uint64_t> state_{0};
  std::atomic<uint64_t> last_completed_{0};
};

} // namespace mullion
