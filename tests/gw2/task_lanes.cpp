// the lanes D3D11's compiles run in with MULLION_COMPILE_DEMAND or MULLION_WARM (mullion_tasks.hpp), without a GPU or
// Wine: that what a thread is blocked on goes first with what it waits for, that a compile made ahead is run once and
// moves up when it is asked for, that few of them run at once, and that a scheduler ends whatever is queued, running
// or waited for. builds for the host:
//   g++ -std=c++20 -Isrc/mullion -Isrc/util -Isrc/winemetal -Iinclude/native/windows -Iinclude/native/directx
//     tests/gw2/task_lanes.cpp -o task_lanes && ./task_lanes
#ifndef __cdecl
#define __cdecl // log.hpp's, which a host's compiler does not know
#endif
#include "log/log.hpp"
#include "util_win32_compat.h"
#include "mullion_tasks.hpp"
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <random>
#include <string>

namespace mullion {
Logger Logger::s_instance("");
Logger::Logger(const std::string &) : m_minLevel(LogLevel::None) {}
Logger::~Logger() {}
void
Logger::warn(const std::string &) {}
void
Logger::info(const std::string &) {}
void
Logger::err(const std::string &) {}
void
Logger::debug(const std::string &) {}
void
Logger::trace(const std::string &) {}

namespace env {
std::string
getEnvVar(const char *) {
  return "";
}
} // namespace env
} // namespace mullion

extern "C" bool
WMTSetThreadQoS(uint32_t) {
  return true;
}

using namespace mullion;
using namespace std::chrono_literals;

static std::atomic<unsigned> failures{0}, checks{0};

static void
expect(bool ok, const std::string &what) {
  checks++;
  if (!ok && failures++ < 32)
    printf("wrong: %s\n", what.c_str());
}

// as D3D11's compiles: a run returns the first task it needs that is not done, or itself
struct Job {
  std::string name;
  std::vector<Job *> needs;
  std::function<void()> body;
  std::atomic<unsigned> built{0};
  std::atomic<bool> done{false};

  void
  wait() {
    done.wait(false);
  }
};

template <> struct mullion::task_trait<Job *> {
  Job *
  run_task(Job *job) {
    for (auto need : job->needs)
      if (!need->done)
        return need;
    if (job->body)
      job->body();
    job->built++;
    return job;
  }
  bool
  get_done(Job *job) {
    return job->done;
  }
  void
  set_done(Job *job) {
    job->done = true;
    job->done.notify_all();
  }
};

using Scheduler = task_scheduler<Job *>;

struct Gate {
  std::atomic<bool> open{false};

  void
  pass() {
    open.wait(false);
  }
  void
  release() {
    open = true;
    open.notify_all();
  }
};

// the names of jobs in the order they ran
struct Order {
  std::mutex mutex;
  std::string names;

  std::function<void()>
  note(const std::string &name) {
    return [this, name] {
      std::lock_guard lock(mutex);
      names += name;
    };
  }
  std::string
  text() {
    std::lock_guard lock(mutex);
    return names;
  }
};

template <typename Done>
static bool
eventually(Done &&done) {
  for (int i = 0; i < 5000; i++) {
    if (done())
      return true;
    std::this_thread::sleep_for(1ms);
  }
  return false;
}

// jobs that hold every worker the scheduler may have, so that what is queued behind them stays there
struct Blockers {
  Gate gate;
  std::atomic<unsigned> running{0};
  std::vector<std::unique_ptr<Job>> jobs;

  void
  hold(Scheduler &scheduler, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
      auto &job = jobs.emplace_back(std::make_unique<Job>());
      job->body = [this] {
        running++;
        gate.pass();
      };
      scheduler.submit(job.get(), task_lane::normal, {});
    }
    expect(eventually([&] { return running == count; }), "every worker is held");
  }
};

static const unsigned kMostWorkers = 2 * std::thread::hardware_concurrency();

// queues behind `held` workers, one of which is given back at a time, so that the queue runs in its order
static void
Lanes() {
  Order order;
  Job a{"a", {}, order.note("a")}, b{"b", {}, order.note("b")}, vertex{"v", {}, order.note("v")},
      pixel{"p", {}, order.note("p")}, pipeline{"P", {&vertex, &pixel}, order.note("P")},
      warm{"w", {}, order.note("w")};
  Gate last;
  Job one{"", {}, [&] { last.pass(); }};
  Blockers held;
  Scheduler scheduler({.lanes = true, .warm_workers = 2});
  held.hold(scheduler, kMostWorkers - 1);
  scheduler.submit(&one, task_lane::normal, {});
  expect(eventually([&] { return scheduler.get_running_threads() == kMostWorkers; }), "the last worker is held");
  scheduler.submit(&warm, task_lane::warm, {});
  scheduler.submit(&a, task_lane::normal, {});
  scheduler.submit(&b, task_lane::normal, {});
  scheduler.submit(&vertex, task_lane::normal, {});
  scheduler.submit(&pixel, task_lane::normal, {});
  scheduler.submit(&pipeline, task_lane::normal, {&vertex, &pixel});
  Gate waits;
  std::thread blocked([&] {
    scheduler.wait_for(&pipeline, [&] {
      waits.release();
      pipeline.wait();
    });
  });
  waits.pass();
  last.release();
  blocked.join();
  warm.wait();
  expect(order.text() == "vpPabw", "blocked on, asked for, made ahead: " + order.text());
  held.gate.release();
}

// a pipeline made ahead is asked for while it is queued: it goes before the others made ahead, and is built once
static void
Promotion() {
  Order order;
  std::vector<std::unique_ptr<Job>> ahead;
  Job shader{"s", {}, order.note("s")}, pipeline{"P", {&shader}, order.note("P")}, queued{"q", {}, order.note("q")},
      live{"l", {&queued}, order.note("l")};
  Gate gate;
  std::atomic<unsigned> begun{0};
  Job first{"", {}, [&] {
              begun++;
              gate.pass();
            }};
  Scheduler scheduler({.lanes = true, .warm_workers = 1});
  scheduler.submit(&first, task_lane::warm, {});
  expect(eventually([&] { return begun == 1; }), "one is made ahead");
  for (int i = 0; i < 8; i++) {
    ahead.push_back(std::make_unique<Job>("w", std::vector<Job *>{}, order.note("w")));
    scheduler.submit(ahead.back().get(), task_lane::warm, {});
  }
  scheduler.submit(&shader, task_lane::warm, {});
  scheduler.submit(&pipeline, task_lane::warm, {&shader});
  std::this_thread::sleep_for(20ms);
  expect(order.text().empty(), "no more are made at once than may be");
  // the warm lane is held, so only what leaves it runs
  scheduler.raise(&pipeline, task_lane::normal);
  pipeline.wait();
  expect(order.text() == "sP", "it moves up with its shader: " + order.text());
  // a new pipeline of a shader still in the warm lane takes it along
  scheduler.submit(&queued, task_lane::warm, {});
  scheduler.submit(&live, task_lane::normal, {&queued});
  live.wait();
  expect(order.text() == "sPql", "one shared with a new pipeline moves up: " + order.text());
  scheduler.raise(&pipeline, task_lane::demand);
  scheduler.raise(&live, task_lane::warm);
  gate.release();
  for (auto &job : ahead)
    job->wait();
  expect(order.text() == "sPqlwwwwwwww", "the others follow, each once: " + order.text());
  for (auto job : {&shader, &pipeline, &queued, &live})
    expect(job->built == 1, job->name + " is built once");
}

// a new pipeline that takes its shaders out of the warm lane has them converted at once, by workers that were idle
static void
Wakeups() {
  if (kMostWorkers < 4)
    return;
  const unsigned count = kMostWorkers - 1;
  Gate ahead, together;
  std::atomic<unsigned> running{0};
  Job first{"", {}, [&] { ahead.pass(); }}, pipeline;
  std::vector<std::unique_ptr<Job>> shaders;
  for (unsigned i = 0; i < count; i++) {
    pipeline.needs.push_back(shaders.emplace_back(std::make_unique<Job>()).get());
    shaders.back()->body = [&] {
      running++;
      together.pass();
    };
  }
  Blockers held;
  Scheduler scheduler({.lanes = true, .warm_workers = 1});
  // it has all its workers from here on, so none is started for the shaders
  held.hold(scheduler, kMostWorkers);
  held.gate.release();
  expect(eventually([&] { return scheduler.get_running_threads() == 0; }), "every worker is idle");
  scheduler.submit(&first, task_lane::warm, {});
  expect(eventually([&] { return scheduler.get_running_threads() == 1; }), "the warm lane is held");
  for (auto &shader : shaders)
    scheduler.submit(shader.get(), task_lane::warm, {});
  // the workers those woke found nothing they may run, and wait again
  std::this_thread::sleep_for(20ms);
  expect(running == 0, "no shader is converted yet");
  scheduler.submit(&pipeline, task_lane::normal, pipeline.needs);
  bool all = eventually([&] { return running == count; });
  expect(all, "all shaders at once, not " + std::to_string(running));
  together.release();
  pipeline.wait();
  ahead.release();
}

static void
WarmLimits() {
  std::atomic<unsigned> running{0}, most{0}, begun{0};
  std::vector<std::unique_ptr<Job>> ahead;
  Gate gate;
  Job slow{"", {}, [&] { gate.pass(); }};
  Scheduler scheduler({.lanes = true, .warm_workers = 2});
  scheduler.submit(&slow, task_lane::normal, {});
  Gate waits;
  std::thread waiting([&] {
    scheduler.wait_for(&slow, [&] {
      waits.release();
      slow.wait();
    });
  });
  waits.pass();
  for (int i = 0; i < 200; i++) {
    ahead.push_back(std::make_unique<Job>());
    ahead.back()->body = [&] {
      begun++;
      auto now = ++running;
      for (auto seen = most.load(); now > seen && !most.compare_exchange_weak(seen, now);)
        ;
      std::this_thread::sleep_for(100us);
      running--;
    };
    scheduler.submit(ahead.back().get(), task_lane::warm, {});
  }
  std::this_thread::sleep_for(20ms);
  expect(begun == 0, "none begins while a thread is blocked");
  gate.release();
  waiting.join();
  for (auto &job : ahead)
    job->wait();
  expect(most >= 1 && most <= 2, "at most two at once, not " + std::to_string(most));
}

// compiles made ahead that take all the workers there are leave one for what is asked for
static void
Growth() {
  Gate gate;
  std::atomic<unsigned> begun{0};
  Job warm[2], live;
  for (auto &job : warm)
    job.body = [&] {
      begun++;
      gate.pass();
    };
  Job queued;
  Scheduler scheduler({.lanes = true, .warm_workers = 2});
  for (auto &job : warm)
    scheduler.submit(&job, task_lane::warm, {});
  expect(eventually([&] { return begun == 2; }), "both are made ahead");
  scheduler.submit(&queued, task_lane::warm, {});
  scheduler.wait_for(&queued, [&] { queued.wait(); });
  scheduler.submit(&live, task_lane::normal, {});
  live.wait();
  expect(queued.built == 1 && live.built == 1, "both run while the warm ones are held");
  gate.release();
}

// a task may wait for one it did not name, which moves up with it all the same
static void
Undeclared() {
  Gate hold;
  Job first{"", {}, [&] { hold.pass(); }}, shader, pipeline{"P", {&shader}, {}};
  Scheduler scheduler({.lanes = true, .warm_workers = 1});
  scheduler.submit(&pipeline, task_lane::warm, {});
  // it has run and waits for a shader that is not even queued
  std::this_thread::sleep_for(20ms);
  scheduler.submit(&first, task_lane::warm, {});
  expect(eventually([&] { return scheduler.get_running_threads() == 1; }), "the warm lane is held");
  scheduler.submit(&shader, task_lane::warm, {});
  scheduler.wait_for(&pipeline, [&] { pipeline.wait(); });
  expect(shader.built == 1 && pipeline.built == 1, "both are built");
  hold.release();
}

// threads that ask for, block on and raise the same pipelines as one makes them ahead
static void
Together() {
  constexpr unsigned kPipelines = 400;
  struct Pipeline {
    std::mutex mutex;
    bool submitted = false;
    Job job;
  };
  std::vector<std::unique_ptr<Job>> shaders;
  std::vector<std::unique_ptr<Pipeline>> pipelines;
  std::vector<std::once_flag> shader_submitted(kPipelines / 4);
  for (unsigned i = 0; i < kPipelines / 4; i++)
    shaders.push_back(std::make_unique<Job>());
  for (unsigned i = 0; i < kPipelines; i++) {
    pipelines.push_back(std::make_unique<Pipeline>());
    pipelines.back()->job.needs = {shaders[i / 4].get(), shaders[(i * 7) % shaders.size()].get()};
  }
  Scheduler scheduler({.lanes = true, .warm_workers = 2});
  auto request = [&](unsigned i, task_lane lane) {
    auto &pipeline = *pipelines[i];
    std::lock_guard lock(pipeline.mutex);
    if (std::exchange(pipeline.submitted, true))
      return;
    for (unsigned shader : {i / 4, unsigned((i * 7) % shaders.size())})
      std::call_once(shader_submitted[shader], [&] { scheduler.submit(shaders[shader].get(), lane, {}); });
    scheduler.submit(&pipeline.job, lane, pipeline.job.needs);
  };
  std::vector<std::thread> threads;
  threads.emplace_back([&] {
    for (unsigned i = 0; i < kPipelines; i++)
      request(i, task_lane::warm);
  });
  for (unsigned seed = 0; seed < 3; seed++)
    threads.emplace_back([&, seed] {
      std::mt19937 random(seed);
      for (unsigned n = 0; n < kPipelines; n++) {
        unsigned i = random() % kPipelines;
        request(i, task_lane::normal);
        auto &job = pipelines[i]->job;
        scheduler.raise(&job, task_lane::normal);
        if (n % 3 == 0)
          scheduler.wait_for(&job, [&] { job.wait(); });
      }
    });
  for (auto &thread : threads)
    thread.join();
  bool once = true;
  for (auto &pipeline : pipelines) {
    pipeline->job.wait();
    once = once && pipeline->job.built == 1;
  }
  for (auto &shader : shaders)
    once = once && shader->built <= 1;
  expect(once, "each is built once");
}

// a scheduler that ends with tasks queued, parked, running and blocked on
static void
Teardown() {
  for (unsigned round = 0; round < 60; round++) {
    std::vector<std::unique_ptr<Job>> jobs;
    Scheduler scheduler({.lanes = true, .warm_workers = 2});
    for (unsigned i = 0; i < 60; i++) {
      jobs.push_back(std::make_unique<Job>());
      if (i % 3 == 2)
        jobs[i]->needs = {jobs[i - 1].get(), jobs[i - 2].get()};
      else
        jobs[i]->body = [] { std::this_thread::sleep_for(20us); };
    }
    std::atomic<unsigned> submitted{0};
    std::thread submitting([&] {
      for (auto &job : jobs) {
        scheduler.submit(job.get(), submitted % 2 ? task_lane::warm : task_lane::normal, job->needs);
        submitted++;
      }
    });
    std::vector<std::thread> blocked;
    for (unsigned i : {5u, 59u})
      blocked.emplace_back([&, i] {
        scheduler.raise(jobs[i].get(), task_lane::normal);
        scheduler.wait_for(jobs[i].get(), [&] { jobs[i]->wait(); });
      });
    std::this_thread::sleep_for(std::chrono::microseconds(round * 20));
    scheduler.stop();
    submitting.join();
    for (auto &thread : blocked)
      thread.join();
    bool settled = true, once = true;
    for (auto &job : jobs) {
      settled = settled && job->done;
      once = once && job->built <= 1;
    }
    expect(settled && once, "nothing waits for a scheduler that ended");
  }
  // one that is only made and ended
  for (unsigned round = 0; round < 200; round++)
    Scheduler({.lanes = true, .warm_workers = 2});
}

// without lanes nothing changed: tasks run in the order they are submitted, and those that waited before them
static void
WithoutLanes() {
  Order order;
  Job shader, pipeline{"P", {&shader}, order.note("P")};
  std::vector<std::unique_ptr<Job>> jobs;
  Scheduler scheduler;
  expect(!scheduler.lanes(), "a scheduler has no lanes unless asked for");
  for (int i = 0; i < 300; i++) {
    jobs.push_back(std::make_unique<Job>());
    if (i % 3 == 2)
      jobs[i]->needs = {jobs[i - 1].get()};
    scheduler.submit(jobs[i].get());
  }
  scheduler.submit(&shader);
  scheduler.submit(&pipeline);
  pipeline.wait();
  bool once = true;
  for (auto &job : jobs) {
    job->wait();
    once = once && job->built == 1;
  }
  expect(once, "each runs once");
}

int
main() {
  Lanes();
  Promotion();
  Wakeups();
  WarmLimits();
  Growth();
  Undeclared();
  Together();
  Teardown();
  WithoutLanes();
  printf("%s: %u of %u checks wrong\n", failures ? "failed" : "passed", failures.load(), checks.load());
  return failures != 0;
}
