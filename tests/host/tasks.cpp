// contract: the scheduler D3D11 compiles pipelines on has one worker per core but one from the start and never more,
// each below normal priority and in the compile QoS class; a task that waits for another runs again once that one is
// done; and destroying the scheduler finishes the tasks under way, which may still submit, and drops the queued ones
// (mullion_tasks.hpp)
#include "util_win32_compat.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

static std::atomic<unsigned> below_normal, other_priority, compile_class, other_class;

static void
SetPriority(int priority) {
  (priority == -1 ? below_normal : other_priority)++;
}

// the Windows calls of a worker, which have no host version
#define THREAD_PRIORITY_BELOW_NORMAL -1
#define GetCurrentThread() nullptr
#define SetThreadPriority(thread, priority) SetPriority(priority)
#include "../../src/mullion/mullion_tasks.hpp"

bool
WMTSetThreadQoS(uint32_t level) {
  (level == 1 ? compile_class : other_class)++;
  return true;
}

void
mullion::Logger::debug(const std::string &) {}

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

struct Work {
  std::function<Work *(Work *)> run;
  std::atomic<unsigned> runs{0};
  std::atomic_bool done{false};
};
using Scheduler = mullion::task_scheduler<Work *>;

template <> struct mullion::task_trait<Work *> {
  Work *
  run_task(Work *work) {
    work->runs++;
    return work->run(work);
  }
  bool
  get_done(Work *work) {
    return work->done;
  }
  void
  set_done(Work *work) {
    work->done = true;
  }
};

template <typename Condition>
static bool
Soon(Condition condition) {
  for (int i = 0; i < 20000; i++) {
    if (condition())
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

static const unsigned kWorkers = std::max(2u, std::thread::hardware_concurrency()) - 1;

static void
LeavesOneCore() {
  std::atomic<unsigned> running{0}, most{0};
  std::atomic_bool open{false};
  std::vector<Work> works(kWorkers * 4);
  Scheduler scheduler;
  // before anything is submitted
  EXPECT(Soon([] { return compile_class == kWorkers; }));
  for (auto &work : works) {
    work.run = [&](Work *self) {
      unsigned now = ++running;
      for (unsigned seen = most; now > seen && !most.compare_exchange_weak(seen, now);)
        ;
      open.wait(false);
      running--;
      return self;
    };
    scheduler.submit(&work);
  }
  EXPECT(Soon([&] { return running == kWorkers; }));
  open = true;
  open.notify_all();
  for (auto &work : works)
    EXPECT(Soon([&] { return work.done.load(); }));
  EXPECT(most == kWorkers);
  EXPECT(below_normal == kWorkers && !other_priority);
  EXPECT(compile_class == kWorkers && !other_class);
}

static void
Dependencies() {
  constexpr unsigned kPairs = 2000;
  std::vector<Work> shaders(kPairs), pipelines(kPairs * 2);
  Scheduler scheduler;
  for (unsigned i = 0; i < pipelines.size(); i++) {
    Work *shader = &shaders[i / 2];
    pipelines[i].run = [shader](Work *self) { return shader->done ? self : shader; };
  }
  // as a pipeline's shaders and it are submitted: beside each other, one pipeline before the shader and one after
  for (unsigned i = 0; i < kPairs; i++) {
    shaders[i].run = [](Work *self) { return self; };
    scheduler.submit(&pipelines[i * 2]);
    scheduler.submit(&shaders[i]);
    scheduler.submit(&pipelines[i * 2 + 1]);
  }
  for (auto &pipeline : pipelines)
    EXPECT(Soon([&] { return pipeline.done.load(); }));
  for (auto &shader : shaders)
    EXPECT(shader.done && shader.runs == 1);
}

static void
Shutdown() {
  std::atomic<unsigned> started{0}, finished{0};
  std::atomic_bool open{false};
  std::vector<Work> under_way(kWorkers), queued(kWorkers * 4), late(kWorkers);
  for (auto &work : queued)
    work.run = [](Work *self) { return self; };
  for (auto &work : late)
    work.run = [](Work *self) { return self; };
  auto scheduler = std::make_unique<Scheduler>();
  for (unsigned i = 0; i < kWorkers; i++) {
    under_way[i].run = [&, i, to = scheduler.get()](Work *self) {
      started++;
      open.wait(false);
      // long enough for the destructor to be waiting for this worker
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      to->submit(&late[i]);
      finished++;
      return self;
    };
    scheduler->submit(&under_way[i]);
  }
  EXPECT(Soon([&] { return started == kWorkers; }));
  for (auto &work : queued)
    scheduler->submit(&work);
  open = true;
  open.notify_all();
  scheduler.reset();
  EXPECT(finished == kWorkers);
  for (auto &work : under_way)
    EXPECT(work.done && work.runs == 1);
  for (auto &work : queued)
    EXPECT(!work.runs);
  for (auto &work : late)
    EXPECT(!work.runs);
}

int
main() {
  LeavesOneCore();
  Dependencies();
  Shutdown();
  // one that never had a task
  for (int i = 0; i < 20; i++)
    Scheduler();
  std::printf("passed\n");
}
