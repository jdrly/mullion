#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace mullion {

// the waits for a fence's value that have yet to end, and which of them to warn of: one that is kOverdue old, unless
// a wait warned of still goes on for the same fence at its value or a lower one, which is the same stall. a timer of
// the caller's looks at them (d3d12_fence.cpp), so a wait costs the thread that begins it no wakeup
template <typename Fence, typename Mutex = std::mutex> class OutstandingWaits {
public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::milliseconds kOverdue{150};

  struct Overdue {
    std::shared_ptr<Fence> fence;
    uint64_t target;
    std::chrono::milliseconds waited;
    // the fence's waits that go on, this one among them
    size_t waiters;
  };

  // `pending` expires when the wait ends. true when the caller has to set the timer, to kOverdue from now
  bool
  Add(const std::shared_ptr<Fence> &fence, uint64_t target, std::weak_ptr<void> pending, Clock::time_point now) {
    std::lock_guard<Mutex> lock(mutex_);
    waits_.push_back({fence, fence.get(), target, std::move(pending), now});
    return !std::exchange(timed_, true);
  }

  // when the timer comes: `next` is what to set it to, nothing while no wait needs it
  std::vector<Overdue>
  Look(Clock::time_point now, std::optional<Clock::duration> &next) {
    std::vector<Overdue> overdue;
    next.reset();
    std::lock_guard<Mutex> lock(mutex_);
    std::erase_if(waits_, [](auto &wait) { return wait.pending.expired(); });
    for (auto &wait : waits_) {
      if (wait.warned)
        continue;
      auto left = wait.began + kOverdue - now;
      if (left <= Clock::duration::zero()) {
        if (std::none_of(waits_.begin(), waits_.end(), [&](auto &other) {
              return other.warned && other.name == wait.name && other.target <= wait.target;
            })) {
          wait.warned = true;
          if (auto fence = wait.fence.lock())
            overdue.push_back(
                {std::move(fence), wait.target, std::chrono::duration_cast<std::chrono::milliseconds>(now - wait.began),
                 size_t(std::count_if(waits_.begin(), waits_.end(), [&](auto &other) { return other.name == wait.name; }))}
            );
          continue;
        }
        left = kOverdue;
      }
      next = next ? std::min(*next, left) : left;
    }
    timed_ = next.has_value();
    return overdue;
  }

private:
  struct Wait {
    std::weak_ptr<Fence> fence;
    const Fence *name;
    uint64_t target;
    std::weak_ptr<void> pending;
    Clock::time_point began;
    bool warned = false;
  };

  Mutex mutex_;
  std::vector<Wait> waits_;
  bool timed_ = false;
};

} // namespace mullion
