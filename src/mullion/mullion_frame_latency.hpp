#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace mullion {

class FrameLatency {
  std::mutex mutex_;
  std::function<void()> release_;
  unsigned pending_ = 0;
  bool stopped_ = false;

public:
  explicit FrameLatency(std::function<void()> release) : release_(std::move(release)) {}

  class Credit {
    std::shared_ptr<FrameLatency> latency_;
    bool accepted_ = false;

  public:
    explicit Credit(const std::shared_ptr<FrameLatency> &latency) : latency_(latency) {}
    Credit(const Credit &) = delete;
    Credit &operator=(const Credit &) = delete;

    void
    Accept() {
      std::lock_guard lock(latency_->mutex_);
      if (std::exchange(accepted_, true))
        return;
      if (latency_->stopped_)
        return latency_->release_();
      latency_->pending_++;
    }

    ~Credit() {
      if (!accepted_)
        return;
      std::lock_guard lock(latency_->mutex_);
      if (!latency_->stopped_) {
        latency_->pending_--;
        latency_->release_();
      }
    }
  };

  static std::shared_ptr<Credit>
  Begin(const std::shared_ptr<FrameLatency> &latency, bool test) {
    return latency && !test ? std::make_shared<Credit>(latency) : nullptr;
  }

  void
  Stop() {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    while (pending_) {
      pending_--;
      release_();
    }
  }
};

}
