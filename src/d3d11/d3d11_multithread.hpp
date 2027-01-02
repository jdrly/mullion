#pragma once
#include "d3d11_4.h"
#include "util_likely.hpp"
#include <atomic>
#include <cstdint>

namespace mullion {

class d3d11_device_mutex {
public:
  void lock() {
    if (unlikely(get_protected()))
      lock_slow();
  }
  void unlock() noexcept {
    if (unlikely(get_protected()))
      unlock_slow();
  }
  bool try_lock() { return true; }

  bool set_protected(bool Protected);
  bool get_protected() { return state_.load(std::memory_order_relaxed) & kProtected; }

private:
  void lock_slow();
  void unlock_slow() noexcept;

  // in one word, 0 without protection: whether it is on, how often the owner has locked, and the owner's thread id. so
  // protection never comes or goes between a thread's lock and its count, and takes whoever holds the lock with it
  static constexpr uint64_t kProtected = 1ull << 63;
  static constexpr uint64_t kOnce = 1ull << 32;
  std::atomic<uint64_t> state_ = 0;
};

class D3D11Multithread : public ID3D11Multithread {
public:
  D3D11Multithread(IUnknown *container, d3d11_device_mutex &mutex)
      : container_(container), mutex_(mutex) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    return container_->QueryInterface(riid, ppvObject);
  }

  ULONG STDMETHODCALLTYPE AddRef() final { return container_->AddRef(); }

  ULONG STDMETHODCALLTYPE Release() final { return container_->Release(); }

  void STDMETHODCALLTYPE Enter() final { mutex_.lock(); }

  void STDMETHODCALLTYPE Leave() final { mutex_.unlock(); }

  WINBOOL STDMETHODCALLTYPE SetMultithreadProtected(WINBOOL Enable) final {
    return mutex_.set_protected(Enable);
  }

  WINBOOL STDMETHODCALLTYPE GetMultithreadProtected() final {
    return mutex_.get_protected();
  }

private:
  IUnknown *container_;
  d3d11_device_mutex &mutex_;
};

} // namespace mullion
