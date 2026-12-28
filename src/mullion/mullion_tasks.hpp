#pragma once

#include "thread.hpp"
#include "util_win32_compat.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <queue>
#include <unordered_map>
#include <vector>
#include "mullion_qos.hpp"

namespace mullion {

template <typename Task> struct task_trait {
  Task run_task(Task task);
  bool get_done(Task task);
  void set_done(Task task);
};

template <typename Task> class task_scheduler {
public:
  void submit(Task task);

  // for work nothing waits for: a worker takes it when it finds no other. `begun` is for what a bulk task submits for
  // itself, which goes before the bulk tasks not started yet, so that few are under way at once
  void submit_bulk(Task task, bool begun = false);

  // something waits for the task now: it, or the task it waits for, leaves the bulk lane if it is there
  void promote(Task task);

  task_scheduler();
  ~task_scheduler();

private:
  void worker_func();
  bool take_bulk(Task &task);
  void promote_locked(Task task);

  mullion::mutex worker_mutex_;
  mullion::condition_variable worker_cond_;
  std::queue<Task> task_queue_;
  std::queue<Task> task_continuation_queue_;

  // the bulk lane's tasks until they are done or promoted, under worker_mutex_. a queue entry counts only while its
  // task is `queued` here: a promoted one stays behind in the queue
  struct bulk_state {
    bool queued = true;
    bool waits = false;
    Task waits_for{};
  };
  std::unordered_map<Task, bulk_state> bulk_;
  std::deque<Task> bulk_queue_;
  std::atomic<size_t> bulk_count_ = 0; // bulk_'s size, for promote to read without the lock

  // taken before worker_mutex_ where both are held
  mullion::mutex deps_mutex_;
  std::unordered_multimap<Task, Task> task_continuation_;

  std::vector<mullion::thread> workers_;

  std::atomic_bool destroyed = false;
};

// one worker per core but one, made with the scheduler: the D3D12 compile pool's shape (d3d12_deferred_pipeline.hpp).
// the core left over goes to the threads that create and draw
template <typename Task> task_scheduler<Task>::task_scheduler() {
  auto count = std::max<uint32_t>(2, mullion::thread::hardware_concurrency()) - 1;
  workers_.reserve(count);
  for (uint32_t i = 0; i < count; i++) {
    workers_.emplace_back([this]() { worker_func(); });
  }
}

template <typename Task> task_scheduler<Task>::~task_scheduler() {
  {
    std::lock_guard<mullion::mutex> lock(worker_mutex_);
    destroyed.store(true);
  }
  worker_cond_.notify_all();

  for (auto &worker : workers_) {
    if (worker.joinable())
      worker.join();
  }

  workers_.clear();
}

template <typename Task>
void
task_scheduler<Task>::worker_func() {
  struct task_trait<Task> task_trait;
  std::vector<Task> continuation_buffer;
  // below normal, so the threads that create and draw keep theirs (d3d12_deferred_pipeline.hpp)
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  // its one use compiles D3D11 pipelines (d3d11_pipeline_cache.cpp)
  qos::Compile();
  while (!destroyed.load()) {
    Task task;
    {
      std::unique_lock<mullion::mutex> lock(worker_mutex_);

      if (task_queue_.empty() && task_continuation_queue_.empty() && bulk_queue_.empty()) {
        worker_cond_.wait(lock, [this]() {
          return task_queue_.size() || task_continuation_queue_.size() || bulk_queue_.size() || destroyed.load();
        });
      }

      if (!task_continuation_queue_.empty()) {
        task = task_continuation_queue_.front();
        task_continuation_queue_.pop();
      } else if (!task_queue_.empty()) {
        task = task_queue_.front();
        task_queue_.pop();
      } else if (!take_bulk(task)) {
        continue;
      }
    }
    while (true) {
      Task continuation = task_trait.run_task(task);
      if (continuation == task) {
        {
          std::unique_lock<mullion::mutex> lock(deps_mutex_);
          auto range = task_continuation_.equal_range(continuation);
          for (auto itr = range.first; itr != range.second; ++itr) {
            continuation_buffer.push_back(itr->second);
          }
          task_continuation_.erase(range.first, range.second);
          // before it is done: its owner can submit it again from then on
          if (bulk_count_.load()) {
            std::lock_guard<mullion::mutex> worker_lock(worker_mutex_);
            bulk_.erase(task);
            bulk_count_.store(bulk_.size());
          }
          task_trait.set_done(continuation);
        }
        {
          std::unique_lock<mullion::mutex> lock(worker_mutex_);
          for (auto &task : continuation_buffer) {
            if (auto bulk = bulk_.find(task); bulk != bulk_.end()) {
              bulk->second = {};
              bulk_queue_.push_front(task);
            } else {
              task_continuation_queue_.push(task);
            }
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
        std::lock_guard<mullion::mutex> worker_lock(worker_mutex_);
        if (auto bulk = bulk_.find(task); bulk != bulk_.end())
          bulk->second = {.queued = false, .waits = true, .waits_for = continuation};
        else
          promote_locked(continuation);
      }
      break;
    }
  }
};

template <typename Task>
void
task_scheduler<Task>::submit(Task task) {
  std::unique_lock<mullion::mutex> lock(worker_mutex_);
  task_queue_.push(task);
  worker_cond_.notify_one();
}

template <typename Task>
void
task_scheduler<Task>::submit_bulk(Task task, bool begun) {
  std::unique_lock<mullion::mutex> lock(worker_mutex_);
  bulk_[task] = {};
  bulk_count_.store(bulk_.size());
  if (begun)
    bulk_queue_.push_front(task);
  else
    bulk_queue_.push_back(task);
  worker_cond_.notify_one();
}

template <typename Task>
bool
task_scheduler<Task>::take_bulk(Task &task) {
  while (!bulk_queue_.empty()) {
    task = bulk_queue_.front();
    bulk_queue_.pop_front();
    if (auto bulk = bulk_.find(task); bulk != bulk_.end() && bulk->second.queued) {
      bulk->second.queued = false;
      return true;
    }
  }
  return false;
}

template <typename Task>
void
task_scheduler<Task>::promote(Task task) {
  if (!bulk_count_.load())
    return;
  std::unique_lock<mullion::mutex> lock(worker_mutex_);
  promote_locked(task);
}

template <typename Task>
void
task_scheduler<Task>::promote_locked(Task task) {
  for (auto bulk = bulk_.find(task); bulk != bulk_.end(); bulk = bulk_.find(task)) {
    auto state = bulk->second;
    bulk_.erase(bulk);
    bulk_count_.store(bulk_.size());
    if (state.queued) {
      task_queue_.push(task);
      worker_cond_.notify_one();
    }
    // one that is running goes on, and what it then waits for is promoted by its worker
    if (!state.waits)
      return;
    task = state.waits_for;
  }
}

}; // namespace mullion
