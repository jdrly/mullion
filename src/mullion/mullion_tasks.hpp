#pragma once

#include "thread.hpp"
#include "util_win32_compat.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <queue>
#include <unordered_map>
#include <utility>
#include <vector>
#include "mullion_d3d11_stats.hpp"
#include "mullion_qos.hpp"

namespace mullion {

// MULLION_PIN_MODULE=1 keeps the DLL this is in, and those it imports, loaded until the process ends, from before its
// first thread: a program may unload it once its devices are gone (FreeLibrary), while a thread still runs its code
inline void
PinModule() {
  static std::once_flag once;
  std::call_once(once, [] {
    if (!d3d11_stats::EnvSwitch("MULLION_PIN_MODULE"))
      return;
#ifdef _WIN32
    static char here;
    HMODULE module;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&here),
            &module
        ))
      Logger::info("MULLION_PIN_MODULE: the module stays loaded until the process ends");
    else
      WARN("MULLION_PIN_MODULE: the module cannot be kept loaded: ", GetLastError());
#endif
  });
}

template <typename Task> struct task_trait {
  Task run_task(Task task);
  bool get_done(Task task);
  void set_done(Task task);
};

// what a scheduler with lanes runs first: what a thread is blocked on, then what is asked for, then what may be
enum class task_lane : uint8_t { demand, normal, warm };

struct task_scheduler_options {
  // tasks have lanes. without them they run in the order they are submitted, those that waited for another first
  bool lanes = false;
  // how many tasks of the warm lane run at once
  uint64_t warm_workers = 0;
};

// with lanes, a task lives at least as long as its scheduler
template <typename Task> class task_scheduler {
public:
  void submit(Task task);

  // with lanes: `needs` are the tasks `task` may wait for, submitted before it. they go as early as it does
  void submit(Task task, task_lane lane, std::vector<Task> needs);

  // with lanes: `task`, and what it waits for, runs with `lane`'s tasks if it is in a later one and has not begun
  void raise(Task task, task_lane lane);

  // with lanes: calls `wait`, which blocks until `task` is done. meanwhile the task and what it waits for go before
  // all others, and no task of the warm lane begins
  template <typename Wait> void wait_for(Task task, Wait &&wait);

  // ends the workers once their tasks return. with lanes, tasks that never ran are then set done, so that nothing
  // waits for them forever. the destructor does it too
  void stop();

  bool
  lanes() const {
    return lanes_;
  }

  task_scheduler(task_scheduler_options options = {});
  ~task_scheduler();

  uint64_t
  get_running_threads() {
    return running.load(std::memory_order_relaxed);
  }

private:
  void worker_func();
  Task run_counted(Task task);

  // the rest is of a scheduler with lanes, under worker_mutex_
  struct lane_task {
    task_lane lane;
    bool queued = true;
    std::vector<Task> needs;
  };
  void lane_worker_func();
  void queue_released(Task done);
  bool raise_locked(Task task, task_lane lane);
  void grow();
  std::deque<Task> *next_queue();

  const bool lanes_;
  uint64_t warm_workers_ = 0;
  uint64_t warm_running_ = 0;
  uint64_t blocked_ = 0; // threads in wait_for
  // those submitted and not done
  std::unordered_map<Task, lane_task> lane_tasks_;
  // a raised task leaves its entry in the lane it was in, which next_queue drops
  std::array<std::deque<Task>, 3> lane_queues_;

  mullion::mutex worker_mutex_;
  mullion::condition_variable worker_cond_;
  std::queue<Task> task_queue_;
  std::queue<Task> task_continuation_queue_;

  mullion::mutex deps_mutex_;
  std::unordered_multimap<Task, Task> task_continuation_;

  std::vector<mullion::thread> workers_;

  std::atomic_bool destroyed = false;
  std::atomic_uint64_t running = 0;
  uint64_t threads;
  uint64_t max_threads;
};

template <typename Task> task_scheduler<Task>::task_scheduler(task_scheduler_options options) : lanes_(options.lanes) {
  PinModule();
  max_threads = mullion::thread::hardware_concurrency() * 2;
  // a worker is always left for what is asked for
  warm_workers_ = std::min(options.warm_workers, max_threads - 1);
  workers_.reserve(max_threads);
  threads = 2;

  for (unsigned i = 0; i < threads; i++) {
    workers_.emplace_back([this]() { lanes_ ? lane_worker_func() : worker_func(); });
  }
}

template <typename Task> task_scheduler<Task>::~task_scheduler() {
  // the workers have ended with the process (CommandQueue::Shutdown), one perhaps with a lock held
  if (this_thread::isInModuleDetachment()) {
    for (auto &worker : workers_) {
      if (worker.joinable())
        worker.detach();
    }
    return;
  }
  stop();
}

template <typename Task>
void
task_scheduler<Task>::stop() {
  {
    std::lock_guard<mullion::mutex> lock(worker_mutex_);
    destroyed.store(true);
    // a running task can submit a dependency while the workers are being joined
    max_threads = threads;
  }
  worker_cond_.notify_all();

  for (auto &worker : workers_) {
    if (worker.joinable())
      worker.join();
  }

  workers_.clear();

  std::lock_guard<mullion::mutex> lock(worker_mutex_);
  struct task_trait<Task> task_trait;
  for (auto &[task, state] : lane_tasks_)
    task_trait.set_done(task);
  lane_tasks_.clear();
}

template <typename Task>
Task
task_scheduler<Task>::run_counted(Task task) {
  struct task_trait<Task> task_trait;
  const bool counted = d3d11_stats::Enabled();
  d3d11_stats::steady::time_point began;
  if (counted) {
    d3d11_stats::ThisTask() = {};
    began = d3d11_stats::steady::now();
  }
  Task continuation = task_trait.run_task(task);
  if (counted)
    d3d11_stats::compile.Ran(d3d11_stats::ThisTask(), continuation == task, d3d11_stats::steady::now() - began);
  return continuation;
}

template <typename Task>
void
task_scheduler<Task>::worker_func() {
  struct task_trait<Task> task_trait;
  std::vector<Task> continuation_buffer;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  // its one use compiles D3D11 pipelines (d3d11_pipeline_cache.cpp)
  qos::Compile();
  while (!destroyed.load()) {
    Task task;
    {
      std::unique_lock<mullion::mutex> lock(worker_mutex_);

      if (task_queue_.empty() && task_continuation_queue_.empty()) {
        worker_cond_.wait(lock, [this]() {
          return task_queue_.size() || task_continuation_queue_.size() || destroyed.load();
        });
      }
      // nothing waits for the tasks still queued when the scheduler goes
      if (destroyed.load())
        break;

      if (!task_continuation_queue_.empty()) {
        task = task_continuation_queue_.front();
        task_continuation_queue_.pop();
      } else if (!task_queue_.empty()) {
        task = task_queue_.front();
        task_queue_.pop();
      } else {
        break;
      }
    }
    running.fetch_add(1, std::memory_order_relaxed);
    while (true) {
      Task continuation = run_counted(task);
      if (continuation == task) {
        {
          std::unique_lock<mullion::mutex> lock(deps_mutex_);
          auto range = task_continuation_.equal_range(continuation);
          for (auto itr = range.first; itr != range.second; ++itr) {
            continuation_buffer.push_back(itr->second);
          }
          task_continuation_.erase(range.first, range.second);
          task_trait.set_done(continuation);
        }
        {
          std::unique_lock<mullion::mutex> lock(worker_mutex_);
          for (auto &task : continuation_buffer) {
            task_continuation_queue_.push(task);
          }
        }
        worker_cond_.notify_all();
        continuation_buffer.clear();
      } else {
        std::unique_lock<mullion::mutex> lock(deps_mutex_);
        // spurious dependency
        if (task_trait.get_done(continuation)) {
          continue;
        }
        task_continuation_.insert({continuation, task});
      }
      break;
    }
    running.fetch_sub(1, std::memory_order_relaxed);
  }
};

template <typename Task>
void
task_scheduler<Task>::submit(Task task) {
  std::unique_lock<mullion::mutex> lock(worker_mutex_);
  task_queue_.push(task);

  if (running.load(std::memory_order_relaxed) == threads && threads < max_threads) {
    workers_.emplace_back([this]() { worker_func(); });
    threads++;
  }

  worker_cond_.notify_one();
}

template <typename Task>
void
task_scheduler<Task>::submit(Task task, task_lane lane, std::vector<Task> needs) {
  bool raised = false;
  {
    std::lock_guard<mullion::mutex> lock(worker_mutex_);
    if (destroyed.load()) {
      struct task_trait<Task> task_trait;
      task_trait.set_done(task);
      return;
    }
    for (auto need : needs)
      raised |= raise_locked(need, lane);
    lane_tasks_.insert({task, {lane, true, std::move(needs)}});
    lane_queues_[size_t(lane)].push_back(task);
    grow();
  }
  // each of `needs` that moved up can run now too: whom its own submit woke found the warm lane full, and waits again
  if (raised)
    worker_cond_.notify_all();
  else
    worker_cond_.notify_one();
}

template <typename Task>
void
task_scheduler<Task>::raise(Task task, task_lane lane) {
  {
    std::lock_guard<mullion::mutex> lock(worker_mutex_);
    raise_locked(task, lane);
    grow();
  }
  worker_cond_.notify_all();
}

template <typename Task>
template <typename Wait>
void
task_scheduler<Task>::wait_for(Task task, Wait &&wait) {
  {
    std::lock_guard<mullion::mutex> lock(worker_mutex_);
    blocked_++;
    raise_locked(task, task_lane::demand);
    grow();
  }
  worker_cond_.notify_all();
  wait();
  {
    std::lock_guard<mullion::mutex> lock(worker_mutex_);
    blocked_--;
  }
  worker_cond_.notify_all();
}

// whether a queued task moved
template <typename Task>
bool
task_scheduler<Task>::raise_locked(Task task, task_lane lane) {
  auto found = lane_tasks_.find(task);
  if (found == lane_tasks_.end() || found->second.lane <= lane)
    return false;
  found->second.lane = lane;
  bool raised = found->second.queued;
  for (auto need : found->second.needs)
    raised |= raise_locked(need, lane);
  if (found->second.queued)
    lane_queues_[size_t(lane)].push_back(task);
  return raised;
}

// more workers where those idle are fewer than the tasks that are asked for: warm ones may have all there are
template <typename Task>
void
task_scheduler<Task>::grow() {
  auto asked = lane_queues_[size_t(task_lane::demand)].size() + lane_queues_[size_t(task_lane::normal)].size();
  while (threads - running.load(std::memory_order_relaxed) < asked && threads < max_threads) {
    workers_.emplace_back([this]() { lane_worker_func(); });
    threads++;
  }
}

// the queue whose first task is to run now, null for none
template <typename Task>
std::deque<Task> *
task_scheduler<Task>::next_queue() {
  for (auto lane : {task_lane::demand, task_lane::normal, task_lane::warm}) {
    auto &queue = lane_queues_[size_t(lane)];
    while (!queue.empty()) {
      auto found = lane_tasks_.find(queue.front());
      // one that waits in an earlier lane was found there
      if (found != lane_tasks_.end() && found->second.queued)
        break;
      queue.pop_front();
    }
    if (!queue.empty() && (lane != task_lane::warm || (!blocked_ && warm_running_ < warm_workers_)))
      return &queue;
  }
  return nullptr;
}

// the tasks that waited for `done` go before the others of their lanes
template <typename Task>
void
task_scheduler<Task>::queue_released(Task done) {
  auto range = task_continuation_.equal_range(done);
  std::vector<Task> released;
  for (auto itr = range.first; itr != range.second; ++itr)
    released.push_back(itr->second);
  task_continuation_.erase(range.first, range.second);
  for (auto itr = released.rbegin(); itr != released.rend(); ++itr) {
    auto &state = lane_tasks_.at(*itr);
    state.queued = true;
    lane_queues_[size_t(state.lane)].push_front(*itr);
  }
}

template <typename Task>
void
task_scheduler<Task>::lane_worker_func() {
  struct task_trait<Task> task_trait;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  qos::Compile();
  std::unique_lock<mullion::mutex> lock(worker_mutex_);
  while (true) {
    std::deque<Task> *queue = nullptr;
    worker_cond_.wait(lock, [&]() { return destroyed.load() || (queue = next_queue()); });
    if (destroyed.load())
      return;
    Task task = queue->front();
    queue->pop_front();
    const bool warm = queue == &lane_queues_[size_t(task_lane::warm)];
    lane_tasks_.at(task).queued = false;
    warm_running_ += warm;
    // counted before the lock is given up, so that grow sees which workers are idle
    running.fetch_add(1, std::memory_order_relaxed);
    lock.unlock();
    Task continuation = run_counted(task);
    lock.lock();
    running.fetch_sub(1, std::memory_order_relaxed);
    warm_running_ -= warm;
    auto &state = lane_tasks_.at(task);
    if (continuation == task) {
      task_trait.set_done(task);
      lane_tasks_.erase(task);
      queue_released(task);
    } else if (task_trait.get_done(continuation)) {
      state.queued = true;
      lane_queues_[size_t(state.lane)].push_front(task);
    } else {
      task_continuation_.insert({continuation, task});
      raise_locked(continuation, state.lane);
      // it may not have been among them
      state.needs.push_back(continuation);
    }
    worker_cond_.notify_all();
  }
}

}; // namespace mullion
