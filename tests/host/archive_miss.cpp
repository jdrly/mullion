#include <atomic>
#include <cstdint>
#include <cstdio>
#include <future>
#include <shared_mutex>
#include <span>
#include <vector>

using obj_handle_t = uint64_t;
using Sha1Digest = int;

namespace WMT {
template <class T> using Reference = T;
using Error = bool;
}
namespace archive_draw {
static int missed;
static void Missed() { missed++; }
}
namespace stats {
static bool on = true;
static struct { std::atomic<int> pipelines; } counters;
}
namespace hitch {
static struct { int pipelines, pipeline_ns; } counters;
struct Timed { Timed(int &, int &) {} };
}
namespace late_fence { struct CompilingScope { ~CompilingScope() {} }; }

struct Info {
  struct {
    const void *ptr = nullptr;
    void set(const void *p) { ptr = p; }
  } binary_archives_for_lookup;
  uint16_t num_binary_archives_for_lookup = 0;
  bool fail_on_binary_archive_miss = false, keep_for_binary_archive = false;
};

struct Device {
  std::shared_mutex archive_lock;
  std::vector<obj_handle_t> handles;
  std::vector<int> archived;

  std::span<const obj_handle_t> PipelineArchives() { return handles; }
  void ArchivePipeline(int pipeline, Sha1Digest) { archived.push_back(pipeline); }

  template <typename Info, typename Make>
  auto
#include "archived.inc"

  bool
  WriterCanLock() {
    return std::async(std::launch::async, [&] {
      std::unique_lock lock(archive_lock, std::try_to_lock);
      return lock.owns_lock();
    }).get();
  }
};

static int failures = 0;

static void
check(bool ok, const char *what) {
  if (!ok)
    failures++, std::printf("failed: %s\n", what);
}

struct Made {
  Info info;
  bool writer_can_lock;
};

static std::vector<Made>
run(Device &device, bool found) {
  std::vector<Made> made;
  bool error = false;
  int pipeline = device.Archived(Info{}, error, [&](Info &info, bool &error) {
    made.push_back({info, device.WriterCanLock()});
    if (info.fail_on_binary_archive_miss && !found) {
      error = true;
      return 0;
    }
    return 7;
  }, 42);
  check(pipeline == 7 && !error, "a pipeline is made, with no error left of the lookup");
  check(device.WriterCanLock(), "the lock is free afterwards");
  return made;
}

int
main() {
  Device device;
  auto made = run(device, false);
  check(made.size() == 1 && made[0].writer_can_lock, "with no archive the writer isn't held up by a compile");
  check(device.archived.empty(), "with no archive nothing is archived");

  device.handles = {1, 2};
  made = run(device, true);
  check(made.size() == 1 && !made[0].writer_can_lock, "a lookup holds the lock");
  check(made[0].info.binary_archives_for_lookup.ptr == device.handles.data() &&
            made[0].info.num_binary_archives_for_lookup == 2,
        "a lookup has the archives");
  check(device.archived.empty() && archive_draw::missed == 1, "a pipeline found isn't archived again");

  made = run(device, false);
  check(made.size() == 2 && !made[0].writer_can_lock, "the lookup that misses holds the lock");
  check(made[1].writer_can_lock, "the writer isn't held up by a miss's compile");
  check(!made[1].info.binary_archives_for_lookup.ptr && !made[1].info.num_binary_archives_for_lookup &&
            !made[1].info.fail_on_binary_archive_miss,
        "a miss compiles without the archives");
  check(made[1].info.keep_for_binary_archive && device.archived == std::vector{7} && archive_draw::missed == 2,
        "a miss is archived");
  std::printf("archive miss %s\n", failures ? "failed" : "passed");
  return failures != 0;
}
