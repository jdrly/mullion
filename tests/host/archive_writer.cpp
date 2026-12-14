#include <atomic>
#include <cassert>
#include <cstdio>
#include <functional>
#include <condition_variable>
#include <deque>
#include <future>
#include <shared_mutex>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace mullion = std;
using obj_handle_t = int;
using Sha1Digest = int;
using WMTMetalVersion = int;
constexpr int NULL_OBJECT_HANDLE = 0;
#define ERR(...) ((void)0)

namespace stats { constexpr bool on = false; }
namespace hitch { struct { std::atomic<int> compiling; } counters; }
namespace late_fence { struct CompilingScope {}; }
namespace env { void setThreadName(const char *) {} }

struct DeferredPipeline {
  explicit DeferredPipeline(std::function<void()> make) : make_(std::move(make)) {}
  static inline std::shared_ptr<DeferredPipeline> queued;
  static void Queue(std::shared_ptr<DeferredPipeline> task) { queued = task; }
#include "deferred.inc"
};

struct ShaderCache {
  std::vector<int> keys;
  static ShaderCache &getInstance(int) {
    static ShaderCache cache;
    return cache;
  }
  void setArchived(int key) { keys.push_back(key); }
};

enum class Result { Success, Fault, Error };
struct Write {
  Result result;
  std::promise<void> entered, resume;
  std::vector<int> writes;
};

namespace WMT {
template <class T> using Reference = T;
using Object = void *;
using Error = bool;
struct BinaryArchive {
  Write *write = nullptr;
  int handle = 0;
  explicit operator bool() const { return handle != 0; }
  void add(Object) { assert(handle >= 2); }
  bool serialize(const char *, Error &error) {
    write->writes.push_back(handle);
    if (handle == 2) {
      write->entered.set_value();
      write->resume.get_future().wait();
      error = write->result == Result::Error;
      return write->result != Result::Fault;
    }
    error = false;
    return true;
  }
};
}

struct Device {
  static constexpr int metal_version_ = 0, kPipelinesPerArchive = 1;
  static constexpr bool async_archive_ = true;
  size_t kMaxArchives = 3;
  std::shared_mutex archive_lock;
  std::promise<void> opening, resume_open;
  Write write{};
  Device &GetMTLDevice() { return *this; }
  WMT::BinaryArchive newBinaryArchive(std::nullptr_t, bool &) { return {&write, 3}; }
  int ArchiveKey(int key) { return key; }
  std::string ShardPath(size_t slot) { return std::to_string(slot); }
  void PipelineArchives() {
    opening.set_value();
    resume_open.get_future().wait();
    archive_writer_ = std::thread([this] { WriteArchive(); });
  }
#include "writer.inc"
  void stop() {
#include "stop.inc"
  }
};

static void
run(Result result, bool full) {
  Device device;
  auto &cache = ShaderCache::getInstance(0);
  cache.keys.clear();
  device.write.result = result;
  device.kMaxArchives = full ? 2 : 3;
  device.archives_ = {{&device.write, 1}, {&device.write, 2}};
  device.archive_handles_ = {1, 2};
  device.archive_writer_ = std::thread([&] { device.WriteArchive(); });
  device.ArchivePipeline(nullptr, 42);
  device.write.entered.get_future().wait();
  auto lookup = std::async(std::launch::async, [&] {
    std::shared_lock lock(device.archive_lock);
    return device.archive_handles_;
  });
  assert(lookup.wait_for(2s) == std::future_status::ready);
  assert(lookup.get() == (full ? std::vector{1} : std::vector{1, 3}));
  device.ArchivePipeline(nullptr, 43);
  auto close = std::async(std::launch::async, [&] { device.stop(); });
  while (![&] {
    std::lock_guard lock(device.archive_mutex_);
    return device.archive_closing_;
  }())
    std::this_thread::yield();
  device.write.resume.set_value();
  close.get();
  assert(device.write.writes == (full ? std::vector{2} : std::vector{2, 3}));
  auto expected = result == Result::Success ? std::vector{1, 2} : std::vector{1};
  if (!full)
    expected.push_back(3);
  assert(device.archive_handles_ == expected);
  assert(device.archives_.size() == expected.size());
  for (size_t i = 0; i < expected.size(); ++i)
    assert(device.archives_[i].handle == expected[i]);
  assert(cache.keys == (full ? std::vector{42} : result == Result::Success ? std::vector{42, 43} : std::vector{43}));
}

int
main() {
  run(Result::Success, false);
  run(Result::Fault, false);
  run(Result::Error, false);
  run(Result::Success, true);
  Device cold;
  cold.OpenArchiveAhead();
  cold.stop();
  DeferredPipeline::queued->Run();
  assert(!cold.archive_writer_.joinable());
  Device opening;
  opening.OpenArchiveAhead();
  std::thread opener([] { DeferredPipeline::queued->Run(); });
  opening.opening.get_future().wait();
  auto close = std::async(std::launch::async, [&] { opening.stop(); });
  assert(close.wait_for(50ms) == std::future_status::timeout);
  opening.resume_open.set_value();
  opener.join();
  close.get();
  assert(!opening.archive_writer_.joinable());
  std::puts("archive writer passed");
}
