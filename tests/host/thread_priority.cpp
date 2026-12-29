// contract: mullion::thread's priorities on macOS are both of the time-sharing policy, Lowest below Normal: SCHED_FIFO
// is a real-time policy. the class is thread.hpp's other branch, as Apple's compiler takes it, over a fake scheduler
// with the range of Apple's libpthread (sched_get_priority_min and _max: the default, 31, less and plus 16)
#include <windows.h>
#include <unknwn.h>
#include <pthread.h>
#include <sched.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>

static int set_policy, set_priority;
static int
FakeSetSchedParam(pthread_t, int policy, const sched_param *param) {
  set_policy = policy;
  set_priority = param->sched_priority;
  return 0;
}
[[maybe_unused]] static int FakePriorityMin(int) { return 15; }
[[maybe_unused]] static int FakePriorityMax(int) { return 47; }

// the system's headers, included above, must not see these
#define pthread_setschedparam FakeSetSchedParam
#define sched_get_priority_min FakePriorityMin
#define sched_get_priority_max FakePriorityMax
#ifndef __APPLE__
#define __APPLE__ 1
#endif
#include "../../src/util/thread.hpp"

int
main() {
  mullion::thread thread([] {});
  thread.set_priority(mullion::ThreadPriority::Normal);
  int normal_policy = set_policy, normal = set_priority;
  thread.set_priority(mullion::ThreadPriority::Lowest);
  int lowest_policy = set_policy, lowest = set_priority;
  thread.join();

  if (lowest_policy != SCHED_OTHER || normal_policy != SCHED_OTHER)
    return std::printf("failed: policies %d and %d, not SCHED_OTHER (%d); SCHED_FIFO is %d\n", normal_policy,
                       lowest_policy, SCHED_OTHER, SCHED_FIFO), 1;
  if (normal != 31 || lowest != 15)
    return std::printf("failed: priorities %d and %d\n", normal, lowest), 1;
  std::puts("passed");
}
