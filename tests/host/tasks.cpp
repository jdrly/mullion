// contract: the scheduler D3D11 compiles pipelines on has one worker per core but one from the start and never more,
// each below normal priority and in the compile QoS class; a task that waits for another runs again once that one is
// done; and destroying the scheduler finishes the tasks under way, which may still submit, and drops the queued ones.
// bulk tasks run only when nothing else is queued, those begun before the others, and one that something waits for,
// and what it waits for in turn, runs as if it had never been a bulk task (mullion_tasks.hpp)
#include "util_win32_compat.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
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

// one worker runs what `submit` queues, one after another, and the names of what ran come out in that order
template <typename Submit>
static std::string
Order(std::vector<std::pair<char, Work *>> works, Submit submit) {
  std::string order;
  std::vector<std::atomic_bool> open(kWorkers);
  std::vector<Work> held(kWorkers);
  std::atomic<unsigned> holding{0};
  Scheduler scheduler;
  for (unsigned i = 0; i < kWorkers; i++) {
    held[i].run = [&, i](Work *self) {
      holding++;
      open[i].wait(false);
      return self;
    };
    scheduler.submit(&held[i]);
  }
  EXPECT(Soon([&] { return holding == kWorkers; }));
  for (auto &[name, work] : works)
    work->run = [&order, name = name, inner = work->run](Work *self) {
      Work *next = inner ? inner(self) : self;
      if (next == self)
        order += name;
      return next;
    };
  submit(scheduler);
  open[0] = true;
  open[0].notify_all();
  for (auto &[name, work] : works)
    EXPECT(Soon([&, work = work] { return work->done.load(); }));
  for (auto &gate : open) {
    gate = true;
    gate.notify_all();
  }
  return order;
}

static void
Bulk() {
  auto waits_for = [](Work &work) { return [&work](Work *self) { return work.done ? self : &work; }; };
  {
    Work a, b, begun, c, d;
    EXPECT(Order({{'a', &a}, {'b', &b}, {'x', &begun}, {'c', &c}, {'d', &d}}, [&](Scheduler &scheduler) {
             scheduler.submit_bulk(&a);
             scheduler.submit_bulk(&b);
             scheduler.submit_bulk(&begun, true);
             scheduler.submit(&c);
             scheduler.submit(&d);
           }) == "cdxab");
  }
  {
    // a queued one is asked for
    Work a, b, c;
    EXPECT(Order({{'a', &a}, {'b', &b}, {'c', &c}}, [&](Scheduler &scheduler) {
             scheduler.submit_bulk(&a);
             scheduler.submit_bulk(&b);
             scheduler.promote(&b);
             scheduler.promote(&b);
             scheduler.submit(&c);
           }) == "bca");
    EXPECT(b.runs == 1);
  }
  {
    // a task that something waits for waits for a bulk task
    Work a, shader, pipeline;
    pipeline.run = waits_for(shader);
    EXPECT(Order({{'a', &a}, {'s', &shader}, {'p', &pipeline}}, [&](Scheduler &scheduler) {
             scheduler.submit_bulk(&a);
             scheduler.submit_bulk(&shader);
             scheduler.submit(&pipeline);
           }) == "spa");
  }
  {
    // a bulk pipeline waits for its shader when it is asked for: both leave the lane, the replay's task doesn't
    Work a, shader, pipeline, replay, asks;
    pipeline.run = waits_for(shader);
    replay.run = waits_for(pipeline);
    EXPECT(Order({{'a', &a}, {'s', &shader}, {'p', &pipeline}, {'r', &replay}, {'q', &asks}}, [&](Scheduler &scheduler) {
             scheduler.submit_bulk(&replay);
             scheduler.submit_bulk(&pipeline, true);
             scheduler.submit_bulk(&asks);
             asks.run = [&, inner = asks.run](Work *self) {
               scheduler.promote(&pipeline);
               return inner(self);
             };
             scheduler.submit_bulk(&a);
             scheduler.submit_bulk(&shader);
           }) == "qspra");
  }
}

// a task that is done is its owner's again
static void
BulkAgain() {
  Work work;
  work.run = [](Work *self) { return self; };
  Scheduler scheduler;
  for (unsigned i = 0; i < 20000; i++) {
    work.done = false;
    scheduler.submit_bulk(&work);
    for (unsigned spins = 0; !work.done && spins < 100000; spins++)
      std::this_thread::yield();
    EXPECT(Soon([&] { return work.done.load(); }));
  }
  EXPECT(work.runs == 20000);
}

// replayed pipelines share shaders with the drawn ones, and draws ask for the replayed: everything ends, once
static void
BulkBesideDraws() {
  constexpr unsigned kPipelines = 2000;
  std::vector<Work> shaders(kPipelines / 2), pipelines(kPipelines), replays(kPipelines);
  Scheduler scheduler;
  for (auto &shader : shaders)
    shader.run = [](Work *self) { return self; };
  for (unsigned i = 0; i < kPipelines; i++) {
    pipelines[i].run = [shader = &shaders[i / 2]](Work *self) { return shader->done ? self : shader; };
    replays[i].run = [&, i, made = false](Work *self) mutable {
      if (std::exchange(made, true))
        return self;
      if (i % 2)
        scheduler.submit_bulk(&shaders[i / 2], true);
      scheduler.submit_bulk(&pipelines[i], true);
      return &pipelines[i];
    };
    scheduler.submit_bulk(&replays[i]);
  }
  std::thread draws([&] {
    for (unsigned i = 0; i < kPipelines * 4; i++)
      scheduler.promote(&pipelines[i * 7 % kPipelines]);
  });
  for (auto &replay : replays)
    EXPECT(Soon([&] { return replay.done.load(); }));
  draws.join();
  for (auto &shader : shaders)
    EXPECT(shader.done && shader.runs == 1);
}

int
main() {
  LeavesOneCore();
  Dependencies();
  Bulk();
  BulkAgain();
  BulkBesideDraws();
  Shutdown();
  // one that never had a task
  for (int i = 0; i < 20; i++)
    Scheduler();
  std::printf("passed\n");
}
