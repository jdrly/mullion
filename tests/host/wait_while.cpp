#include "util_cpu_fence.hpp"
#include <barrier>
#include <cassert>
#include <chrono>
#include <thread>
#include <vector>

using mullion::wait_while;

static void
alreadyOpen() {
  std::atomic<bool> closed = true;
  uint64_t payload = 0;
  std::jthread producer([&] {
    payload = 42;
    closed.store(false, std::memory_order_release);
  });
  while (closed.load(std::memory_order_relaxed))
    std::this_thread::yield();
  wait_while(closed, true, std::memory_order_acquire);
  assert(payload == 42);
}

static void
contended(int readers) {
  constexpr unsigned rounds = 1000;
  std::atomic<uint64_t> sequence = 0;
  std::barrier start(readers + 1);
  unsigned payload = 0;
  std::vector<std::jthread> threads;
  for (int i = 0; i < readers; ++i)
    threads.emplace_back([&] {
      for (unsigned old = 0; old < rounds; ++old) {
        start.arrive_and_wait();
        wait_while(sequence, old, std::memory_order_acquire);
        assert(payload == old + 1);
      }
    });
  for (unsigned next = 1; next <= rounds; ++next) {
    start.arrive_and_wait();
    if (next % 64 == 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    payload = next;
    sequence.store(next, std::memory_order_release);
    if (readers == 1)
      sequence.notify_one();
    else
      sequence.notify_all();
  }
}

int main() {
  alreadyOpen();
  contended(1);
  contended(3);
}
