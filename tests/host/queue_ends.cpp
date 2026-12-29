// contract: work a queue never runs leaves nothing behind. each list counts as pending on its allocator until its last
// command buffer is done or dropped, however it goes: a queue released behind its Wait, a removed device, a command
// buffer Metal did not give (ID3D12CommandAllocator::Reset). an error Metal gives after the work's fence removes the
// device also where the queue is released first (GetDeviceRemovedReason). and a device without ray tracing builds no
// structure for it. the functions are d3d12_command_queue.cpp's and d3d12_device.cpp's (d3d12_parts.py), and the GPU is
// a fake
#include <windows.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <tuple>
#include <vector>
#include "com/com_pointer.hpp"
#include "thread.hpp"
#include "util_cpu_fence.hpp"
#include "util_string.hpp"

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)

using namespace std::chrono_literals;

// what the functions name of Windows, the log and the diagnostics
constexpr HRESULT kRemoved = HRESULT(0x887a0005);
#define ERR(...) (void)0
#define WARN(...) (void)0
#define TRACE_IN(...) (void)0
#define FLIGHT(...) (void)0
#define FLIGHT_HEAVY(...) (void)0
enum { THREAD_PRIORITY_TIME_CRITICAL };
static int GetCurrentThread() { return 0; }
static void SetThreadPriority(int, int) {}
static DWORD GetCurrentThreadId() { return 1; }
static void ReleaseSemaphore(void *, int, void *) {}
struct ID3D12Resource : IUnknown {};
struct ID3D12CommandList {};

enum { WMTCommandBufferStatusNotEnqueued, WMTCommandBufferStatusEnqueued, WMTCommandBufferStatusCommitted,
       WMTCommandBufferStatusScheduled, WMTCommandBufferStatusCompleted, WMTCommandBufferStatusError,
       WMTMetal4AccelerationStructure = 3 };

namespace WMT {
template <typename T> using Reference = T;
struct Buffer {};
struct SharedEvent {
  explicit operator bool() const { return false; }
};
struct CounterSampleBuffer {
  explicit operator bool() const { return false; }
  void resolveCounterRange(size_t, size_t, void *, size_t) {}
};
struct Text {
  Text description() { return {}; }
  std::string getUTF8String() { return "an error"; }
};
// what the test decides of a command buffer: when the GPU is done, and what Metal says of it, and when
struct Work {
  std::atomic<int> status = WMTCommandBufferStatusNotEnqueued;
  std::atomic<bool> done = false, told = false;
  bool fails = false;
};
struct CommandBuffer {
  std::shared_ptr<Work> work;
  uintptr_t handle = 0;
  explicit operator bool() const { return bool(work); }
  int status() { return work ? work->status.load() : 0; }
  void commit() { work->status = WMTCommandBufferStatusCommitted; }
  void waitForGPU() { work->done.wait(false); }
  void
  waitUntilCompleted() {
    work->told.wait(false);
    work->status = work->fails ? WMTCommandBufferStatusError : WMTCommandBufferStatusCompleted;
  }
  void waitUntilSignaled(SharedEvent, uint64_t) { waitForGPU(); }
  Text error() { return {}; }
};
} // namespace WMT

static void
Set(std::atomic<bool> &flag) {
  flag = true;
  flag.notify_all();
}

namespace mullion {
namespace env {
static void setThreadName(const std::string &) {}
} // namespace env
namespace qos {
static void Render() {}
} // namespace qos
namespace trace {
enum Category { Gpu };
static bool On(Category) { return false; }
} // namespace trace
namespace diag {
constexpr bool profile = false;
struct DebugGroups {};
static uint64_t Now() { return 0; }
static void LatencyReleased(void *) {}
template <typename... Args> static int Line(Args &&...) { return 0; }
static void Write(int) {}
} // namespace diag

struct EncoderData {};
struct RenderEncoderData : EncoderData {
  struct Call {
    uint32_t max_count, max_count_buffer;
    uint64_t argument_buffer;
  };
  struct Most {
    uint32_t words[6];
    Call *call;
  };
};
constexpr size_t kEncoderTypes = 12;
struct GPURecordChecks {};
struct GPURecordTotals {};
static void CompareGPURecords(const std::shared_ptr<GPURecordChecks> &, const std::shared_ptr<GPURecordTotals> &) {}
static void ReportGPURecords(const std::shared_ptr<GPURecordTotals> &) {}
using LatencySemaphore = std::shared_ptr<void>;
struct MTLD3D12QueryHeap : IUnknown {
  uint64_t *timestamps;
};

struct MTLD3D12CommandAllocator {
  std::atomic<uint32_t> pending{0}, references{1};
  void AddRef() { references++; }
  void Release() { references--; }
};
#define PART_PENDING
#include "d3d12_parts.hpp"

struct MTLD3D12GraphicsCommandList : ID3D12CommandList {
  EncoderData *entry = nullptr;
  size_t encoder_count = 0;
  MTLD3D12CommandAllocator *recorded_on = nullptr;
};

struct MTLD3D12Device {
  std::atomic<HRESULT> removed = S_OK;
  std::atomic<uint32_t> so_scratch_budget = 0;
  struct {
    size_t limit = 0;
    void Return(WMT::CounterSampleBuffer &&) {}
  } timestamp_samples;
  HRESULT RemovedReason() { return removed; }
  void LoseDevice(HRESULT reason = kRemoved) { removed = reason; }
  void CommitResidency() {}
  void CheckAtomicLocks() {}
  void AgeTexturePool() {}
  void ReportPipelineTotals() {}
};

constexpr auto kCommandQueueSize = 32u;

// the queue, with its members as d3d12_command_queue.cpp has them, and a Commit that encodes nothing
template <bool Metal4> class MTLD3D12CommandQueueImpl {
public:
  using MetalCommandBuffer = WMT::CommandBuffer;
#define PART_QUEUE
#include "d3d12_parts.hpp"

  explicit MTLD3D12CommandQueueImpl(MTLD3D12Device *device) : device_(device) {
    gate_->device = device;
    inflight_cmdbuf_wait_thread_ = mullion::thread([this] { CommandBufferWaitingThread(); });
    watch_thread_ = mullion::thread([] {});
    queues_.push_back(this);
  }

  struct CommittingScope {
    MTLD3D12CommandQueueImpl *queue;
    std::lock_guard<mullion::mutex> lock;
    InflightCommandBuffer *inflight;
    explicit CommittingScope(MTLD3D12CommandQueueImpl *queue) : queue(queue), lock(queue->mutex_commit_) {
      wait_while(queue->inflight_cmdbuf_count_, kCommandQueueSize);
      queue->inflight_cmdbuf_count_++;
      inflight = &queue->inflight_cmdbuf_pool_[queue->inflight_cmdbuf_seq_ % kCommandQueueSize];
      inflight->cmdbuf = {queue->next};
      if (!queue->next)
        queue->device_->LoseDevice();
    }
    ~CommittingScope() {
      (inflight->gate = queue->gate_)->Commit(inflight->cmdbuf, nullptr);
      queue->inflight_cmdbuf_seq_++;
      queue->inflight_cmdbuf_seq_.notify_one();
    }
  };
  void
  Commit(const std::vector<EncoderData *> &, std::vector<PendingAllocator> &&allocators) {
    CommittingScope scope(this);
#define PART_KEEPS
#include "d3d12_parts.hpp"
    commits++;
    commits.notify_all();
  }

  template <typename... Args> void Trace(const Args &...) {}
  void Watched(uint64_t) {}
  static bool EventWait() { return true; }

  // the next command buffer, none where Metal gives none
  std::shared_ptr<WMT::Work> next = std::make_shared<WMT::Work>();
  std::atomic<int> commits = 0;

  MTLD3D12Device *device_;
  std::shared_ptr<Gate> gate_ = std::make_shared<Gate>();
  struct {
    void Reach(uint64_t) {}
  } retired_;
  std::array<WMT::SharedEvent, kCommandQueueSize> slot_events_;
  struct Profile {
    struct {
      uint32_t samples;
    } buffers[kCommandQueueSize];
  };
  std::unique_ptr<Profile> profile_;
  std::shared_ptr<GPURecordTotals> record_totals_;
  std::atomic_uint64_t inflight_cmdbuf_seq_ = 1, inflight_cmdbuf_count_ = 0, inflight_cmdbuf_stop_ = 0;
  std::array<InflightCommandBuffer, kCommandQueueSize> inflight_cmdbuf_pool_;
  mullion::mutex mutex_commit_, held_mutex_, feedback_mutex_, watch_mutex_, encode_mutex_;
  mullion::condition_variable held_changed_, watch_changed_, encode_changed_;
  std::deque<std::function<void()>> held_;
  bool holding_ = false, held_stop_ = false, watch_stop_ = false, encode_stop_ = false;
  std::atomic<DWORD> held_thread_id_{0};
  std::vector<std::pair<WMT::CommandBuffer, uint64_t>> unsettled_;
  std::vector<mullion::thread> encode_threads_;
  mullion::thread held_thread_, inflight_cmdbuf_wait_thread_, watch_thread_;
  static inline mullion::mutex queues_mutex_;
  static inline std::vector<MTLD3D12CommandQueueImpl *> queues_;
};
} // namespace mullion

using namespace mullion;

template <bool Metal4> struct Rig {
  using Queue = MTLD3D12CommandQueueImpl<Metal4>;
  MTLD3D12Device device;
  MTLD3D12CommandAllocator allocators[2];
  std::unique_ptr<Queue> queue = std::make_unique<Queue>(&device);
  std::shared_ptr<WMT::Work> work = queue->next;

  // three lists, two of them recorded on one allocator
  void
  Execute() {
    MTLD3D12GraphicsCommandList lists[3];
    lists[0].recorded_on = lists[1].recorded_on = &allocators[0];
    lists[2].recorded_on = &allocators[1];
    ID3D12CommandList *given[] = {&lists[0], &lists[1], &lists[2]};
    queue->ExecuteCommandLists(3, given);
  }
  void
  Committed(int count = 1) {
    wait_while(queue->commits, count - 1);
  }
  void
  Idle() {
    for (uint64_t count; (count = queue->inflight_cmdbuf_count_);)
      queue->inflight_cmdbuf_count_.wait(count);
  }
  bool
  Pending(uint32_t first, uint32_t second) {
    return allocators[0].pending == first && allocators[1].pending == second;
  }
  // nothing counts the lists, and nothing keeps the allocators
  void
  Release() {
    queue = nullptr;
    EXPECT(Pending(0, 0));
    for (auto &allocator : allocators)
      EXPECT(allocator.references == 1);
  }
};

template <bool Metal4>
static void
Cancelled() {
  // run: they are pending until the GPU is done, and no longer
  {
    Rig<Metal4> rig;
    rig.Execute();
    rig.Committed();
    EXPECT(rig.Pending(2, 1));
    Set(rig.work->told), Set(rig.work->done);
    rig.Idle();
    EXPECT(rig.Pending(0, 0));
    rig.Release();
    EXPECT(rig.device.removed == S_OK);
  }
  // released behind a Wait, with the lists encoded: their command buffer is never committed
  {
    Rig<Metal4> rig;
    rig.queue->gate_->closed = true;
    rig.Execute();
    rig.Committed();
    EXPECT(rig.Pending(2, 1));
    rig.Release();
    EXPECT(rig.work->status < WMTCommandBufferStatusCommitted);
  }
  // released behind two Waits, the second of which holds the queue's thread: the lists are never encoded
  {
    Rig<Metal4> rig;
    auto &gate = rig.queue->gate_->closed;
    gate = true;
    rig.queue->Hold([&gate] { gate.wait(true); }, true);
    rig.Execute();
    EXPECT(rig.Pending(2, 1));
    rig.Release();
  }
  // a removed device drops the command buffer
  {
    Rig<Metal4> rig;
    rig.device.LoseDevice();
    rig.Execute();
    rig.Committed();
    rig.Idle();
    EXPECT(rig.Pending(0, 0));
    rig.Release();
  }
  // Metal gives no command buffer
  if constexpr (Metal4) {
    Rig<Metal4> rig;
    rig.queue->next = nullptr;
    rig.Execute();
    rig.Committed();
    rig.Idle();
    EXPECT(rig.Pending(0, 0) && FAILED(rig.device.RemovedReason()));
    rig.Release();
  }
}

// the GPU is done, and Metal says how it went only once the queue is being released
template <bool Metal4>
static void
LateError() {
  for (bool fails : {false, true}) {
    Rig<Metal4> rig;
    rig.work->fails = fails;
    // Metal 3's slot event, which InflightCommandBuffer has a command buffer signal
    rig.queue->inflight_cmdbuf_pool_[1].signals = true;
    rig.Execute();
    rig.Committed();
    Set(rig.work->done);
    rig.Idle();
    EXPECT(rig.Pending(0, 0) && rig.device.removed == S_OK);
    mullion::thread metal([work = rig.work] {
      std::this_thread::sleep_for(20ms);
      Set(work->told);
    });
    rig.Release();
    EXPECT(FAILED(rig.device.RemovedReason()) == fails);
    metal.join();
  }
}

// the device's Initialize from where it has its null buffer
static bool reported;
static int queues, waits;
static bool RaytracingReported() { return reported; }
namespace scene {
enum { D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL, WMTResourceStorageModePrivate,
       WMTAccelerationStructureCommandBuild };
struct D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS {
  int type;
};
struct AccelerationStructureHeader {
  uint64_t structure, instances;
};
struct Info {
  uint64_t size = 16, build_scratch_size = 16;
};
struct WMTBufferInfo {
  uint64_t length;
  int options;
};
struct wmtcmd_accelerationstructure_nop {};
struct wmtcmd_accelerationstructure_build {
  int type, dst, scratch;
  Info info;
};
struct Metal {
  Metal newCommandQueue(int) { return queues++, *this; }
  Metal commandBuffer() { return *this; }
  Metal accelerationStructureCommandEncoder() { return *this; }
  int newBuffer(WMTBufferInfo) { return 1; }
  void accelerationStructureSizes(Info &) {}
  void encodeCommands(const wmtcmd_accelerationstructure_nop *) {}
  void endEncoding() {}
  void commit() {}
  void waitUntilCompleted() { waits++; }
};
struct Device {
  struct AccelerationStructure {
    int structure = 1;
    AccelerationStructureHeader header{7, 0};
    AccelerationStructure(Device *, uint64_t, int) {}
  };
  std::unique_ptr<AccelerationStructure> null_scene_;
  int atomic_locks_ = 0;
  AccelerationStructureHeader header{};
  Metal GetMTLDevice() { return {}; }
  static Info
  AccelerationStructureInfo(
      Device *, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &, void *, bool, int, int, size_t
  ) {
    return {};
  }
  HRESULT
  Initialize() {
    auto nothing = &header;
#define PART_NULL_SCENE
#include "d3d12_parts.hpp"
  }
};
} // namespace scene

int
main() {
  for (int i = 0; i < 20; i++) {
    Cancelled<true>();
    Cancelled<false>();
  }
  LateError<true>();
  LateError<false>();

  for (bool offered : {true, false}) {
    reported = offered, queues = waits = 0;
    scene::Device device;
    EXPECT(device.Initialize() == S_OK);
    EXPECT(queues == offered && waits == offered && device.header.structure == (offered ? 7 : 0));
  }
  std::puts("passed");
}
