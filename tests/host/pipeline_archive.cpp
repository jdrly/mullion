// contract: the program's pipeline archive says of a pipeline that it is kept
// only when Metal took it (addRenderPipelineFunctionsWithDescriptor:error: gave
// YES) and wrote the file that holds it (serializeToURL:error: gave YES). a
// file that could not be written is gone, and the next one takes its number, as
// a launch reads the numbered files up to the first that is missing or damaged.
// a thread that asks what the next launch will find is answered from the files
// earlier launches wrote alone. the device's functions are d3d12_device.cpp's
// and d3d12_device.hpp's (d3d12_parts.py), and Metal and its files are fakes
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>
#include "Metal.hpp"
#include "sha1/sha1_util.hpp"
#include "thread.hpp"
#include "util_string.hpp"

#define EXPECT(what)                                                           \
  if (!(what))                                                                 \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)
static std::mutex logging;
static std::string logged;
#define ERR(...)                                                               \
  do {                                                                         \
    std::lock_guard lock(logging);                                             \
    logged += mullion::str::format(__VA_ARGS__) + "\n";                        \
  } while (0)

using mullion::Sha1Digest;

// SHA-1, for keys of the test's own
namespace mullion {
struct Hashed {
  std::string bytes;
  Hashed &update(const Sha1Digest &key) {
    return bytes.append((const char *)key.data, sizeof(key.data)), *this;
  }
  Hashed &update(uint32_t value) { return bytes += char(value), *this; }
  Hashed &update(bool value) { return bytes += char(value), *this; }
  Sha1Digest final() {
    Sha1Digest digest{};
    for (size_t i = 0; i < bytes.size(); i++)
      digest.data[i % 20] =
          uint8_t(digest.data[i % 20] * 31 + uint8_t(bytes[i]));
    return digest;
  }
};
} // namespace mullion
#define Sha1HashState Hashed

// Metal: the files, what each archive holds, and what goes wrong. a pipeline's
// handle names it, kRefused's Metal does not take, and kFaulting's it faults on
using Pipelines = std::set<obj_handle_t>;
static std::mutex fake;
static std::map<std::string, std::optional<Pipelines>> files; // none: damaged
static std::map<obj_handle_t, Pipelines> archives;
static std::map<obj_handle_t, int> references;
static std::set<obj_handle_t> written_once, held;
static obj_handle_t next_archive = 1000;
static enum { Writes, Fails, Faults } writing = Writes;
static bool makes_archives = true, apple10 = false;
static constexpr obj_handle_t kDevice = 1, kError = 2, kText = 3,
                              kRefused = 500, kFaulting = 900;

void NSObject_retain(obj_handle_t object) {
  std::lock_guard lock(fake);
  if (object)
    references[object]++;
}
void NSObject_release(obj_handle_t object) {
  std::lock_guard lock(fake);
  if (object)
    EXPECT(references[object]-- > 0);
}
obj_handle_t NSObject_description(obj_handle_t) { return kText; }
static constexpr char kDescription[] = "no space at /Users/alice/A B/c";
uint64_t NSString_lengthOfBytesUsingEncoding(obj_handle_t, WMTStringEncoding) {
  return sizeof(kDescription) - 1;
}
uint32_t NSString_getCString(obj_handle_t, char *buffer, uint64_t size,
                             WMTStringEncoding) {
  mullion::str::strlcpy(buffer, kDescription, size);
  return 1;
}
bool MTLDevice_supportsFamily(obj_handle_t, WMTGPUFamily family) {
  return family == WMTGPUFamilyApple10 && apple10;
}

static void Refuse(obj_handle_t *error) {
  references[kError]++;
  *error = kError;
}
obj_handle_t MTLDevice_newBinaryArchive(obj_handle_t, const char *url,
                                        obj_handle_t *error) {
  std::lock_guard lock(fake);
  auto file = url ? files.find(url) : files.end();
  if (url ? file == files.end() || !file->second : !makes_archives)
    return Refuse(error), 0;
  archives[++next_archive] = url ? *file->second : Pipelines();
  references[next_archive]++;
  return next_archive;
}
bool MTLBinaryArchive_addPipeline(obj_handle_t archive, obj_handle_t pipeline,
                                  obj_handle_t *error) {
  std::lock_guard lock(fake);
  EXPECT(archives.contains(archive) && references[archive] > 0 &&
         references[pipeline] > 0);
  // Metal can't write an archive again that was added to since
  EXPECT(!written_once.contains(archive) && !held.contains(archive));
  if (pipeline == kFaulting)
    return held.insert(archive), false;
  if (pipeline >= kRefused)
    return Refuse(error), false;
  archives[archive].insert(pipeline);
  return true;
}
bool MTLBinaryArchive_serialize(obj_handle_t archive, const char *url,
                                obj_handle_t *error) {
  std::lock_guard lock(fake);
  if (!archive)
    return files.erase(url), Refuse(error), true;
  EXPECT(references[archive] > 0 && !held.contains(archive) &&
         !archives[archive].empty() && written_once.insert(archive).second);
  switch (writing) {
  case Writes:
    files[url] = archives[archive];
    return true;
  case Fails:
    files.erase(url);
    return Refuse(error), true;
  case Faults:
    files[url] = std::nullopt;
    break;
  }
  return false;
}
void WMTRemoveOtherVersions(const char *, const char *) {}

namespace mullion {
namespace env {
static std::string getEnvVar(const char *) { return {}; }
static void setThreadName(const std::string &) {}
} // namespace env
static std::string ShaderCacheDirectory() { return "cache/"; }
static uint64_t ShaderCacheVersion() { return 7; }
struct ShaderCache {
  std::mutex mutex;
  std::unordered_set<Sha1Digest> kept;
  static ShaderCache &getInstance(WMTMetalVersion) {
    static ShaderCache cache;
    return cache;
  }
  bool isArchived(const Sha1Digest &key) {
    std::lock_guard lock(mutex);
    return kept.contains(key);
  }
  void setArchived(const Sha1Digest &key) {
    std::lock_guard lock(mutex);
    kept.insert(key);
  }
};
struct DeferredPipeline {
  void Cancel() {}
};

struct Device {
  mullion::shared_mutex archive_lock;
#define PART_ARCHIVE_MEMBERS
#include "d3d12_parts.hpp"
#define PART_ARCHIVE_LOOKUP
#include "d3d12_parts.hpp"
#define PART_ARCHIVE
#include "d3d12_parts.hpp"
  uint32_t metal_version_ = 310, shader_flags_ = 0;
  bool emulate_depth_bounds = true, metal4 = false;
  bool UsesMetal4() { return metal4; }
  WMT::Device GetMTLDevice() { return {kDevice}; }
  ~Device() {
#define PART_ARCHIVE_END
#include "d3d12_parts.hpp"
  }

  // a pipeline as a D3D12 pipeline of the key `key` makes it: whether Metal had
  // to compile it
  bool Make(obj_handle_t pipeline, uint8_t key) {
    bool compiled = false;
    WMT::Reference<WMT::Error> error;
    auto make =
        [&](WMTRenderPipelineInfo &info,
            WMT::Reference<WMT::Error> &) -> WMT::Reference<WMT::Object> {
      auto lookup = (const obj_handle_t *)info.binary_archives_for_lookup.get();
      std::lock_guard lock(fake);
      bool found = false;
      for (uint32_t i = 0; i < info.num_binary_archives_for_lookup; i++)
        found |= archives.at(lookup[i]).contains(pipeline);
      if (!found && info.fail_on_binary_archive_miss)
        return {};
      compiled = !found;
      references[pipeline]++;
      return pipeline;
    };
    EXPECT(Archived(WMTRenderPipelineInfo{}, error, make, Sha1Digest{{key}}));
    return compiled;
  }
  bool Kept(uint8_t key) { return InArchive(Sha1Digest{{key}}); }
};
} // namespace mullion
using mullion::Device;

static std::string Path(int number) {
  return "cache/pipelines_310_v7_" + std::to_string(number) + ".metallib";
}

// a new process, with the files as they are or with none
static void Launch(bool empty = true) {
  mullion::ShaderCache::getInstance({}).kept.clear();
  if (empty)
    files.clear();
  writing = Writes;
  makes_archives = true;
  logged.clear();
}

static void Balanced() {
  for (auto &[object, count] : references)
    if (count)
      std::fprintf(stderr, "failed: %llu has %d references left\n",
                   (unsigned long long)object, count),
          std::_Exit(1);
}

// a pipeline is kept once its file is there, and the next launch finds it
static void Keeps() {
  Launch();
  {
    Device device;
    EXPECT(device.ArchiveFiles() == 0u && device.FlushArchive());
    EXPECT(device.Make(1, 1) && !device.Kept(1));
    EXPECT(device.FlushArchive() && device.Kept(1) &&
           files.at(Path(0)) == Pipelines{1} && device.ArchiveFiles() == 1u);
    EXPECT(!device.Make(1, 1));
    // in the next file, which the device's end writes
    EXPECT(device.Make(2, 2));
  }
  EXPECT(files.size() == 2 && files.at(Path(1)) == Pipelines{2} &&
         mullion::ShaderCache::getInstance({}).kept.size() == 2);
  Launch(false);
  Device device;
  EXPECT(!device.Make(1, 1) && !device.Make(2, 2) &&
         device.ArchiveFiles() == 2u);
}

// a pipeline Metal does not take is not kept, and those beside it are
static void Refused() {
  Launch();
  Device device;
  device.Make(1, 1), device.Make(kRefused, 2), device.Make(3, 3);
  // one D3D12 pipeline's two Metal pipelines, one of them refused
  device.Make(4, 4), device.Make(kRefused + 1, 4);
  EXPECT(!device.FlushArchive());
  EXPECT(device.Kept(1) && !device.Kept(2) && device.Kept(3) &&
         !device.Kept(4));
  EXPECT((files.at(Path(0)) == Pipelines{1, 3, 4}));
  // nothing but refused ones: no file, and the number is the next one's
  device.Make(kRefused + 2, 5);
  EXPECT(!device.FlushArchive() && files.size() == 1 &&
         device.ArchiveFiles() == 1u);
  device.Make(6, 6);
  device.FlushArchive();
  EXPECT(device.Kept(6) && !device.Kept(5) &&
         files.at(Path(1)) == Pipelines{6});
}

// a fault in an add takes the archive it was made to, and what that held: the
// next pipelines go in another
static void FaultedAdd() {
  Launch();
  {
    Device device;
    device.Make(1, 1);
    EXPECT(device.FlushArchive());
    device.Make(2, 2), device.Make(kFaulting, 3), device.Make(4, 4);
    // one D3D12 pipeline's other Metal pipeline, after the fault
    device.Make(5, 2);
    EXPECT(!device.FlushArchive() && device.Kept(1) && !device.Kept(2) &&
           !device.Kept(3) && device.Kept(4));
    EXPECT(files.size() == 2 && (files.at(Path(1)) == Pipelines{4, 5}));
    EXPECT(device.Make(2, 2) && !device.Make(4, 4));
    // only a refused one after it: there is nothing to write
    device.Make(kFaulting, 3), device.Make(kRefused, 6);
    EXPECT(!device.FlushArchive() && !device.Kept(2) && files.size() == 2);
    // and with nothing after it
    device.Make(kFaulting, 3);
  }
  EXPECT(files.size() == 2);
  references.clear();
}

// a file that can't be written is not left behind, whether Metal says so or
// faults, and leaves no gap
static void Unwritten(decltype(writing) how) {
  Launch();
  {
    Device device;
    device.Make(1, 1);
    EXPECT(device.FlushArchive());
    writing = how;
    device.Make(2, 2);
    EXPECT(!device.FlushArchive() && !device.Kept(2) && files.size() == 1 &&
           device.ArchiveFiles() == 1u);
    writing = Writes;
    // made again, it is compiled again: nothing looks in the lost archive
    EXPECT(device.Make(2, 2) && !device.Make(1, 1));
    device.Make(3, 3);
    // what was lost stays lost to this process's answer
    EXPECT(!device.FlushArchive() && device.Kept(2) && device.Kept(3) &&
           device.ArchiveFiles() == 2u);
    EXPECT((files.size() == 2 && files.at(Path(1)) == Pipelines{2, 3}));
    // the last file too
    writing = how;
    device.Make(4, 4);
  }
  EXPECT(files.size() == 2 &&
         mullion::ShaderCache::getInstance({}).kept.size() == 3);
  // players share their logs: the archive's file, and Metal's words up to the
  // path in them
  EXPECT(logged.find(how == Fails
                         ? "Failed to write the pipeline archive <redacted>/"
                           "pipelines_310_v7_1.metallib: no space at "
                           "<redacted>\n"
                         : "Metal faulted writing the pipeline archive "
                           "<redacted>/pipelines_310_v7_1.metallib\n") !=
             logged.npos &&
         logged.find("alice") == logged.npos &&
         logged.find("cache/") == logged.npos);
  if (how == Faults) // which holds its archives for good
    references.clear();
}

// without another archive to add to, a written one takes nothing more, and its
// pipelines stay
static void NoArchive() {
  Launch();
  Device device;
  device.Make(1, 1);
  EXPECT(device.ArchiveFiles() == 0u);
  makes_archives = false;
  EXPECT(device.FlushArchive());
  device.Make(2, 2);
  EXPECT(!device.FlushArchive() && !device.Kept(2) && device.Kept(1) &&
         files.size() == 1);
  makes_archives = true;
  device.Make(3, 3);
  device.FlushArchive();
  EXPECT(device.Kept(3) && files.at(Path(1)) == Pipelines{3});
}

// with no archive left to look in, what is compiled is still given to the next
static void NoneLeft() {
  Launch();
  Device device;
  device.Make(1, 1);
  makes_archives = false, writing = Fails;
  EXPECT(!device.FlushArchive() && files.empty());
  makes_archives = true, writing = Writes;
  auto &disk = Device::DiskLookup::OfThread();
  disk = {};
  EXPECT(device.Make(2, 2) && disk.missed == 1);
  disk = {};
  device.FlushArchive();
  EXPECT(device.Kept(2) && files.at(Path(0)) == Pipelines{2});
}

// a thread that asks for the files' alone finds what earlier launches wrote and
// nothing of this one's, a pipeline that misses is made and written, and the
// launch after that finds it
static void Verifies() {
  Launch();
  {
    Device device;
    device.Make(1, 1);
  }
  Launch(false);
  auto &disk = Device::DiskLookup::OfThread();
  {
    Device device;
    device.Make(2, 2);
    EXPECT(device.FlushArchive());
    disk = {.only = true};
    EXPECT(!device.Make(1, 1) && !disk.missed);
    EXPECT(device.Make(2, 2) && disk.missed == 1);
    disk = {};
    EXPECT(!device.Make(2, 2));
  }
  Launch(false);
  {
    Device device;
    disk = {.only = true};
    EXPECT(!device.Make(1, 1) && !device.Make(2, 2) && !disk.missed);
    disk = {};
  }
  // a damaged file ends what is read, and its number is written anew
  files.at(Path(1)) = std::nullopt;
  Launch(false);
  Device device;
  EXPECT(device.ArchiveFiles() == 1u);
  disk = {.only = true};
  EXPECT(device.Make(2, 2) && disk.missed == 1);
  disk = {};
  EXPECT(device.FlushArchive() && files.at(Path(1)) == Pipelines{2});
}

// what a D3D12 pipeline's Metal pipelines are made by beside its description is
// in its key
static void Keys() {
  Launch();
  Device device;
  const Sha1Digest key{{1}};
  auto emulated = device.ArchiveKey(key);
  EXPECT(device.ArchiveKey(key) == emulated &&
         device.ArchiveKey({{2}}) != emulated);
  device.emulate_depth_bounds = false;
  auto off = device.ArchiveKey(key);
  EXPECT(off != emulated);
  // Metal's own test, whatever the option says
  apple10 = true;
  EXPECT(device.ArchiveKey(key) == off);
  device.emulate_depth_bounds = true;
  EXPECT(device.ArchiveKey(key) == off);
  apple10 = false;
  device.metal4 = true;
  EXPECT(device.ArchiveKey(key) != emulated);
}

// many threads give pipelines while others flush: a flush that says all is
// written is right for the thread's own
static void Together() {
  Launch();
  {
    Device device;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++)
      threads.emplace_back([&, t] {
        for (int i = 0; i < 40; i++) {
          uint8_t key = uint8_t(1 + t * 40 + i);
          device.Make(key, key);
          if (i % 10 == 9)
            EXPECT(device.FlushArchive() && device.Kept(key));
        }
      });
    for (auto &thread : threads)
      thread.join();
  }
  Pipelines all;
  for (size_t i = 0; i < files.size(); i++)
    all.merge(Pipelines(*files.at(Path(int(i)))));
  EXPECT(all.size() == 160 &&
         mullion::ShaderCache::getInstance({}).kept.size() == 160);
}

int main() {
  for (auto test :
       {Keeps, Refused, NoArchive, NoneLeft, Verifies, Keys, Together})
    test(), Balanced();
  Unwritten(Fails), Balanced();
  Unwritten(Faults);
  FaultedAdd();
}
