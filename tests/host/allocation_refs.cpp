// contract: what a thread wrote to an allocation before it dropped its reference is there for the one that frees it
// (Allocation::decRef). TSan reports a race where the last decRef does not acquire what the others released
#include "../../src/mullion/mullion_allocation.hpp"
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

static constexpr int kThreads = 3;
static int freed = 0;

struct Written final : mullion::Allocation {
  int values[kThreads] = {};

  void
  free() override {
    for (int i = 0; i < kThreads; i++)
      if (values[i] != i + 1)
        std::printf("failed: %d of thread %d\n", values[i], i), std::exit(1);
    freed++;
    delete this;
  }
};

int
main() {
  constexpr int kTurns = 500;
  for (int turn = 0; turn < kTurns; turn++) {
    auto allocation = new Written;
    for (int i = 0; i < kThreads; i++)
      allocation->incRef();
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; i++)
      threads.emplace_back([=] {
        allocation->values[i] = i + 1;
        allocation->decRef();
      });
    for (auto &thread : threads)
      thread.join();
  }
  if (freed != kTurns)
    std::printf("failed: %d freed\n", freed), std::exit(1);
  std::puts("passed");
}
