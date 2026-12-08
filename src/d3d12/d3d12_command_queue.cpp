/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <deque>
#include "util_cpu_fence.hpp"
#include <functional>
#include <algorithm>
#include "com/com_guid.hpp"
#include "com/com_pointer.hpp"
#include "d3d12_acceleration_structure.hpp"
#include "d3d12_command_allocator.hpp"
#include "d3d12_device.hpp"
#include "mullion_scaler.hpp"
#include "d3d12_pageable.hpp"
#include "dxgi_interfaces.h"
#include "log/log.hpp"
#include "util_env.hpp"
#include "mullion_capture.hpp"
#include "mullion_diag.hpp"
#include "mullion_command_constants.hpp"
#include <atomic>
#include <charconv>
#include <fstream>
#include <iomanip>
#include <limits>
#include <shared_mutex>
#include <span>
#include <type_traits>
#include <sstream>
#include "d3d10_1.h"
#include "d3d11_4.h"
#include "mullion_qos.hpp"
#include <chrono>
#include <unordered_map>

namespace mullion {

// MULLION_MEMORYLESS=report: the render targets whose every pass in 10 s cleared or ignored what they held and kept
// nothing (their load Clear or DontCare, their store DontCare or a resolve), which Metal's memoryless storage could
// hold in tile memory alone. Such a target already costs no store; memoryless would save its memory, so the report
// gives their pixels (width x height) and count to the log, every 10 s, to show whether a game has any worth it
namespace memoryless_report {
inline bool
Enabled() {
  static const bool on = env::getEnvVar("MULLION_MEMORYLESS") == "report";
  return on;
}
struct Seen {
  uint64_t pixels = 0;
  uint32_t passes = 0;
  bool transient = true;
};
inline void
Observe(WMT::Texture texture, WMTLoadAction load, WMTStoreAction store) {
  static mullion::mutex mutex;
  static std::unordered_map<obj_handle_t, Seen> seen;
  static auto since = std::chrono::steady_clock::now();
  bool transient = (load == WMTLoadActionClear || load == WMTLoadActionDontCare) &&
                   (store == WMTStoreActionDontCare || store == WMTStoreActionMultisampleResolve);
  std::lock_guard lock(mutex);
  auto [entry, added] = seen.try_emplace(texture.handle);
  if (added)
    entry->second.pixels = texture.width() * texture.height();
  entry->second.passes++;
  entry->second.transient &= transient;
  auto now = std::chrono::steady_clock::now();
  if (now - since < std::chrono::seconds(10))
    return;
  since = now;
  uint64_t count = 0, pixels = 0, all = seen.size();
  for (auto &[handle, s] : seen)
    if (s.transient)
      count++, pixels += s.pixels;
  WARN("memoryless report: ", count, " of ", all, " render targets used in the last 10 s only cleared and discarded, ",
       pixels / 1000000, " Mpixels in all");
  seen.clear();
}
} // namespace memoryless_report

// MULLION_TILE_FUSION=report: every 10 s, how many render passes have the shape of a G-buffer pass and the lighting
// pass after it, which tile memory could run as one: a pass that stores three or more colour targets, followed at
// once by one of the same size that draws to none of them. Bindless descriptors hide whether the second reads the
// first's targets at its own pixel only, which fusing needs: this counts where it could pay, before it is built
namespace fusion_report {
inline bool
Enabled() {
  static const bool on = env::getEnvVar("MULLION_TILE_FUSION") == "report";
  return on;
}
inline void
Observe(const WMTRenderPassInfo &pass) {
  static mullion::mutex mutex;
  static obj_handle_t previous[8]{};
  static uint32_t previous_stored = 0, previous_width = 0, previous_height = 0;
  static uint64_t passes = 0, candidates = 0, pixels = 0;
  static auto since = std::chrono::steady_clock::now();
  std::lock_guard lock(mutex);
  passes++;
  uint32_t stored = 0, colors = 0;
  bool disjoint = true;
  for (unsigned i = 0; i < 8; i++) {
    auto texture = pass.colors[i].texture;
    if (!texture)
      continue;
    colors++;
    stored += pass.colors[i].store_action == WMTStoreActionStore;
    for (auto other : previous)
      disjoint &= other != texture;
  }
  if (previous_stored >= 3 && colors && disjoint && pass.render_target_width == previous_width &&
      pass.render_target_height == previous_height)
    candidates++, pixels += uint64_t(previous_width) * previous_height;
  for (unsigned i = 0; i < 8; i++)
    previous[i] = pass.colors[i].texture;
  previous_stored = stored, previous_width = pass.render_target_width, previous_height = pass.render_target_height;
  auto now = std::chrono::steady_clock::now();
  if (now - since < std::chrono::seconds(10))
    return;
  since = now;
  WARN("tile fusion report: ", candidates, " of ", passes, " render passes in the last 10 s follow a pass that stores ",
       "3 or more targets of their size, ", pixels / 1000000, " Mpixels in all");
  passes = candidates = pixels = 0;
}
} // namespace fusion_report

constexpr auto kCommandQueueSize = 32u;
const std::string dump_frames = env::getEnvVar("MULLION_D3D12_DUMP_FRAMES"); // as d3d12_device.hpp declares it

// a pass whose every dispatch waits for the one before (a UAV barrier between each two) runs serially, where Metal
// orders the dispatches itself and a barrier costs nothing: a concurrent encoder's barriers take longer than that.
// a pass with two dispatches that may overlap, or an indirect command buffer's, stays concurrent
static bool
DispatchesOverlap(const wmtcmd_base *cmd) {
  bool unordered = false; // a dispatch since the last barrier
  for (; cmd; cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr)) {
    switch (cmd->type) {
    case WMTComputeCommandDispatch:
    case WMTComputeCommandDispatchIndirect:
    case WMTComputeCommandDispatchThreads:
      if (unordered)
        return true;
      unordered = true;
      break;
    case WMTComputeCommandMemoryBarrier:
      unordered = false;
      break;
    case WMTComputeCommandExecuteCommandsInBuffer:
    case WMTComputeCommandExecuteCommandsInBufferIndirect:
    case WMTComputeCommandDispatchPart:
      return true;
    default:
      break;
    }
  }
  return false;
}

const GUID kD3D12CommandQueueDownlevelUUID = {
    0x38a8c5ef, 0x7ccb, 0x4e81, {0x91, 0x4f, 0xa6, 0xe9, 0xd0, 0x72, 0xc4, 0x94}
};

template <bool Metal4>
class MTLD3D12CommandQueueImpl : public MTLD3D12Pageable<MTLD3D12CommandQueue, IMTLSwapChainFactory> {

  D3D12_COMMAND_QUEUE_DESC desc_;

  using MetalCommandBuffer = std::conditional_t<Metal4, WMT::Metal4CommandBuffer, WMT::CommandBuffer>;
  using MetalCommandQueue = std::conditional_t<Metal4, WMT::MTL4CommandQueue, WMT::CommandQueue>;
  WMT::Reference<MetalCommandQueue> queue_;
  WMT::Reference<WMT::SharedEvent> completion_event_;
  // Metal 3: an aliasing barrier's command buffer signals it, and the next waits for it (CommittingScope::OrderAliases)
  WMT::Reference<WMT::SharedEvent> alias_event_;
  // Metal 3, MULLION_D3D12_METAL3_EVENT_WAIT (on unless 0): a command buffer the CPU is likely to wait for signals its
  // slot's event with its sequence number after its work, and the completion thread waits for that, not for Metal to
  // call the buffer completed, which comes later (CommandBufferWaitingThread). an event of each slot's own: a value of
  // the slot's is the one buffer's, whatever order the queue's buffers end in. a signal costs the GPU some 17 us
  // (tests/native/completion_signal), so not every buffer has one: one that presents, and the one a Signal is
  // predicted to follow, as many command buffers after the last Signal as there were between the two before it
  // (a frame's submissions repeat). any other is waited for as before, so a wrong guess costs time, not order
  std::array<WMT::Reference<WMT::SharedEvent>, kCommandQueueSize> slot_events_;
  // under mutex_commit_: command buffers ended since the last Signal, and how many there were before it
  uint64_t ends_since_signal_ = 0, ends_between_signals_ = 0;
  static bool
  EventWait() {
    static const bool event = env::getEnvVar("MULLION_D3D12_METAL3_EVENT_WAIT") != "0";
    return !Metal4 && event;
  }
  uint64_t alias_value_ = 0;
  // Metal 4: the next command buffer's first encoder orders aliased memory too, for a barrier its command buffer ended
  // before an encoder could
  bool order_aliases_ = false;
  // MULLION_D3D12_ALIASES_INSIDE (on unless 0), Metal 4: an aliasing barrier between work of the buffer's one compute
  // encoder, which began with the last, is a barrier inside it (MTL4CommandBuffer_orderAliases), and is encoded on any
  // thread (Parallel). otherwise the next encoder begins with a barrier against all the queue's work before it
  static bool
  AliasesInside() {
    static const bool inside = env::getEnvVar("MULLION_D3D12_ALIASES_INSIDE") != "0";
    return Metal4 && inside;
  }
  WMT::Reference<WMT::Fence> fence_;
  // the clock of the timestamps the queue's work writes: Metal 3 samples nanoseconds, a Metal 4 counter heap ticks
  // (MTLDevice.h queryTimestampFrequency: "the frequency of the GPU timestamp in ticks per second")
  uint64_t timestamp_frequency_ = kGPUTimestampFrequency;
  static uint64_t
  Rescale(uint64_t time, uint64_t to, uint64_t from) {
    return uint64_t((unsigned __int128)time * to / from);
  }

  // MULLION_D3D12_PASS_OVERLAP (on unless 0): a pass waits for the passes before the last ordering point before it,
  // not for those since (EncoderData::overlap). passes from one ordering point to the next are a group, each with a
  // fence of its own from one half of group_fences_, the next group's from the other: a group's passes wait for the
  // fences of the group before, and those waited for theirs. fence_ stands for all work before the last encoder that
  // updated it, which waited for every pass (WaitAll). a group has at most kGroupPasses passes
  static constexpr unsigned kGroupPasses = 8;
  std::array<WMT::Reference<WMT::Fence>, 2 * kGroupPasses> group_fences_;
  // the half of group_fences_ the current group's passes update, how many have, how many of the group before did, and
  // how many of the one before that, whose fences the current half holds until its passes update them
  unsigned group_half_ = 0, group_count_ = 0, previous_count_ = 0, older_count_ = 0;
  // a pass that orders itself after all before it encoded nothing (a list's first, which is no pass of Metal's): the
  // next that does is ordered in its place
  bool order_next_ = false;

  static bool
  PassesOverlap() {
    static const bool overlap = env::getEnvVar("MULLION_D3D12_PASS_OVERLAP") != "0";
    return overlap;
  }

  // what a pass waits for and updates: `waits` before it begins (a render pass's before its vertices), `pixels`
  // before its fragments
  struct PassSync {
    std::array<WMT::Fence, kGroupPasses + 1> waits;
    unsigned wait_count = 0;
    std::array<WMT::Fence, kGroupPasses> pixels;
    unsigned pixel_count = 0;
    WMT::Fence update;
  };

  // whether a pass's encoder surely does something: a fence update in one that Metal may leave out would leave the
  // fence's last update the older one, which a later pass would then wait for instead
  static bool
  Encodes(const EncoderData *pass) {
    switch (pass->type) {
    case EncoderType::Clear:
    case EncoderType::Render:
    case EncoderType::Resolve:
      return true;
    case EncoderType::Blit:
      return pass->stamps || static_cast<const BlitEncoderData *>(pass)->cmd_head.next.ptr;
    case EncoderType::Compute:
    case EncoderType::ComputeParts:
      return pass->stamps || static_cast<const ComputeEncoderData *>(pass)->cmd_head.next.ptr;
    default:
      return false;
    }
  }

  // the next pass's waits and update, in the order the passes are submitted. a pass that may do nothing (and a pass
  // of no encoder) neither waits nor updates: it has no work to order
  PassSync
  NextSync(const EncoderData *pass) {
    PassSync sync;
    // a Metal 4 pass of compute or blit work that waits for every pass before it, as WaitAll's encoders do, is a
    // segment of the buffer's one compute encoder, which barriers order and whose end updates fence_ (closeCompute).
    // one that joins a group is an encoder of its own, as on Metal 3
    bool segment = Metal4 && pass->type != EncoderType::Render && pass->type != EncoderType::Clear &&
                   pass->type != EncoderType::Resolve;
    if (!PassesOverlap()) {
      sync.waits[sync.wait_count++] = fence_;
      if (!segment)
        sync.update = fence_;
      return sync;
    }
    if (!Encodes(pass)) {
      order_next_ |= pass->overlap == PassOverlap::Ordered;
      return sync;
    }
    bool ordered_next = std::exchange(order_next_, false);
    auto overlap = ordered_next ? PassOverlap::Ordered : pass->overlap;
    if (segment && (overlap == PassOverlap::Ordered || !group_count_ || group_count_ == kGroupPasses)) {
      WaitAll([&](WMT::Fence fence) { sync.waits[sync.wait_count++] = fence; });
      return sync;
    }
    sync.waits[sync.wait_count++] = fence_;
    if (overlap == PassOverlap::Ordered || !group_count_ || group_count_ == kGroupPasses) {
      overlap = PassOverlap::Ordered;
      older_count_ = std::exchange(previous_count_, group_count_);
      group_half_ ^= 1;
      group_count_ = 0;
    }
    // a late pass's vertices and its work before it (before_head) wait for the group before the last, whose passes each
    // waited for all before them: what they read was written before a barrier that is not for pixel shading alone, so
    // before the last group
    bool late = pass->late && !ordered_next;
    for (unsigned i = 0; i < previous_count_; i++)
      (late ? sync.pixels[sync.pixel_count++] : sync.waits[sync.wait_count++]) =
          group_fences_[(group_half_ ^ 1) * kGroupPasses + i];
    for (unsigned i = 0; late && i < older_count_; i++)
      sync.waits[sync.wait_count++] = group_fences_[group_half_ * kGroupPasses + i];
    if (overlap == PassOverlap::Shared)
      for (unsigned i = 0; i < group_count_; i++)
        sync.pixels[sync.pixel_count++] = group_fences_[group_half_ * kGroupPasses + i];
    sync.update = group_fences_[group_half_ * kGroupPasses + group_count_++];
    return sync;
  }

  // an encoder that waits for all work before it: fence_ and the current group's passes, which waited for the group
  // before. it updates fence_, which then stands for them all
  template <typename Wait>
  void
  WaitAll(Wait &&wait) {
    wait(WMT::Fence(fence_));
    for (unsigned i = 0; i < group_count_; i++)
      wait(WMT::Fence(group_fences_[group_half_ * kGroupPasses + i]));
    group_count_ = previous_count_ = older_count_ = 0;
  }
  CaptureState capture_;
  // a Signal and a timestamp resolve wait here for a command buffer the completion thread is done with
  Reached retired_{};

  // MULLION_D3D12_BATCH_SUBMIT (on unless 0, always off under MULLION_D3D12_ISOLATE): merges consecutive
  // ExecuteCommandLists submissions on a direct queue into one open Metal command buffer until Present, Wait,
  // a waited/polled Signal, tile mappings, or a safety cap
  static bool
  BatchSubmitEnabled() {
    static const bool enabled =
        env::getEnvVar("MULLION_D3D12_BATCH_SUBMIT") != "0" && env::getEnvVar("MULLION_D3D12_ISOLATE").empty();
    return enabled;
  }
  bool
  BatchSubmit() const {
    return desc_.Type == D3D12_COMMAND_LIST_TYPE_DIRECT && BatchSubmitEnabled();
  }
  // MULLION_D3D12_BATCH_CONTINUE_PASS (on unless 0, off whenever batching or MULLION_D3D12_ISOLATE is off): keeps a
  // Metal render encoder open across consecutive batched ExecuteCommandLists submissions when attachments match
  static bool
  BatchContinuePassEnabled() {
    static const bool enabled =
        BatchSubmitEnabled() && env::getEnvVar("MULLION_D3D12_BATCH_CONTINUE_PASS") != "0";
    return enabled;
  }
  bool
  BatchContinuePass() const {
    return BatchSubmit() && BatchContinuePassEnabled();
  }
  static constexpr uint32_t kBatchMaxLists = 32;
  static constexpr uint64_t kBatchMaxCommands = 24576;
  static constexpr auto kBatchIdleTimeout = std::chrono::milliseconds(2);
  static std::chrono::milliseconds
  BatchMaxAge() {
    static const auto age = [] {
      auto set = env::getEnvVar("MULLION_D3D12_BATCH_MAX_MS");
      uint32_t ms = 8;
      if (std::from_chars(set.data(), set.data() + set.size(), ms).ec == std::errc{})
        ms = std::clamp(ms, 1u, 100u);
      return std::chrono::milliseconds(ms);
    }();
    return age;
  }

  // Metal fails a command buffer that waits for an event for more than a few seconds, and ignores the queue's
  // later ones, so no command buffer waits for a signal that is not committed: the CPU does. after Wait for a value
  // the fence has yet to reach, the work the application gives the queue is held, and a thread commits it in order
  // once the fence is there, or once a Signal to it is committed, behind a wait of the GPU's (MTLD3D12Fence::Opener)
  struct HeldWork {
    uint64_t seq = 0;
    std::function<void()> run;
    // held until `run` executes or the queue tears down behind a closed gate, so fence->pending_signals never leaks
    Com<MTLD3D12Fence, false> pending_fence;
  };
  mullion::mutex held_mutex_;
  mullion::condition_variable held_changed_;
  std::deque<HeldWork> held_;
  bool holding_ = false, held_stop_ = false;
  bool batch_open_ = false, flush_requested_ = false;
  uint64_t held_enqueued_ = 0, held_done_ = 0, flush_through_ = 0;
  std::chrono::steady_clock::time_point batch_deadline_{};
  // a Wait's fence has the queue's later command buffers until it is there: they are encoded ahead and committed
  // in order by the signal that brings it. one gate is closed at a time, and is open only once its buffers are
  // committed, so the order is the queue's. a queue that ends behind its Wait cancels: its buffers never run
  struct Gate {
    mullion::mutex mutex;
    std::atomic<bool> closed;
    bool cancelled = false;
    std::vector<std::pair<WMT::Reference<MetalCommandBuffer>, uint64_t *>> buffers;
    // the device, whose residency set changes are committed before each command buffer
    MTLD3D12Device *device = nullptr;

    void
    Commit(MetalCommandBuffer buffer, uint64_t *committed) {
      std::lock_guard<mullion::mutex> lock(mutex);
      closed ? (void)buffers.emplace_back(buffer, committed) : Run(buffer, committed);
    }

    void
    Open(bool cancel = false) {
      std::unique_lock<mullion::mutex> lock(mutex);
      cancelled |= cancel && closed;
      auto then = Release();
      lock.unlock();
      for (auto &follow : then)
        follow();
    }

    // opens the gate for the queue to wait on the GPU in the CPU's place, for a Signal's committed command buffer
    // (`wait` of its event and number): the wait goes before the buffers behind the gate, and after those before it,
    // which are committed once the gate is the queue's (Install)
    template <typename Wait>
    void
    OpenOnGPU(const WMT::Reference<WMT::SharedEvent> &signal, uint64_t number, Wait &&wait) {
      std::unique_lock<mullion::mutex> lock(mutex);
      if (!closed)
        return;
      event = signal;
      seq = number;
      if (installed)
        wait(event, seq);
      auto then = Release();
      lock.unlock();
      for (auto &follow : then)
        follow();
    }

    // runs `follow` once the buffers behind the gate are committed: at once when it is open, never when it is
    // cancelled. what it runs may open other gates, so it runs outside the gate's lock
    template <typename Follow>
    void
    After(Follow &&follow) {
      {
        std::lock_guard<mullion::mutex> lock(mutex);
        if (cancelled)
          return;
        if (closed) {
          after.emplace_back(std::forward<Follow>(follow));
          return;
        }
      }
      follow();
    }

    bool
    Waits() {
      std::lock_guard<mullion::mutex> lock(mutex);
      return closed || event;
    }

    template <typename Wait>
    void
    Install(Wait &&wait) {
      std::lock_guard<mullion::mutex> lock(mutex);
      installed = true;
      if (!closed && event)
        wait(event, seq);
    }

  private:
    WMT::Reference<WMT::SharedEvent> event;
    uint64_t seq = 0;
    bool installed = false;
    std::vector<std::function<void()>> after;

    std::vector<std::function<void()>>
    Release() {
      for (auto &[buffer, committed] : std::exchange(buffers, {}))
        Run(buffer, committed);
      closed = false;
      closed.notify_all();
      return cancelled ? std::vector<std::function<void()>>{} : std::exchange(after, {});
    }

    void
    Run(MetalCommandBuffer buffer, uint64_t *committed) {
      if (cancelled)
        return;
      // a removed device runs nothing more (D3D12: work submitted to one is dropped): after a GPU hang or fault the
      // application goes on submitting until it sees the removal, and each command buffer can hang the GPU again,
      // which stalls the whole system's graphics. one never committed is retired as a cancelled one is
      if (device && FAILED(device->RemovedReason())) {
        FLIGHT("command buffer %#llx is dropped: the device is removed", buffer.handle);
        return;
      }
      if constexpr (Metal4)
        if (!buffer)
          return;
      if (committed)
        *committed = diag::Now();
      if (device)
        device->CommitResidency();
      FLIGHT_HEAVY(Gpu, "command buffer %#llx commits", buffer.handle);
      buffer.commit();
    }
  };
  std::shared_ptr<Gate> gate_ = std::make_shared<Gate>();
  mullion::thread held_thread_;
  std::atomic<DWORD> held_thread_id_{0};

  // a submission's runs of passes that need nothing but a command buffer (EncodePass) are encoded by several threads
  // at once, the queue's own among them, each into a command buffer of its own, and committed in the queue's order:
  // Metal's encoding of draws is what a frame of many waits for. MULLION_D3D12_ENCODE_THREADS=1 encodes on one.
  static constexpr unsigned kMaxEncodeThreads = 8;
  // commands: a run of fewer is encoded on one thread, and a thread is given no fewer
  // (MULLION_D3D12_PARALLEL_COMMANDS, for tests: both are that number)
  static inline const uint64_t kParallelCommands = [] {
    auto set = env::getEnvVar("MULLION_D3D12_PARALLEL_COMMANDS");
    uint64_t count = 2048;
    std::from_chars(set.data(), set.data() + set.size(), count);
    return count;
  }();
  static inline const uint64_t kChunkCommands = std::min<uint64_t>(kParallelCommands, 512);
  mullion::mutex encode_mutex_;
  mullion::condition_variable encode_changed_, encoded_;
  std::deque<std::function<void()>> encode_jobs_;
  bool encode_stop_ = false;
  std::vector<mullion::thread> encode_threads_;

  static unsigned
  EncodeThreads() {
    static const unsigned threads = [] {
      auto set = env::getEnvVar("MULLION_D3D12_ENCODE_THREADS");
      unsigned count = 0;
      // a GPU capture keeps a copy of every buffer and heap the CPU writes for each command buffer that uses them, and
      // each thread encodes into a command buffer of its own: a process that may be captured encodes on one
      if (std::from_chars(set.data(), set.data() + set.size(), count).ec != std::errc{} || !count)
        count = env::getEnvVar("MTL_CAPTURE_ENABLED") == "1"
                    ? 1u
                    : std::clamp(mullion::thread::hardware_concurrency() / 2, 1u, 4u);
      return std::min(count, kMaxEncodeThreads);
    }();
    return threads;
  }

  void
  EncodeWorker() {
    env::setThreadName("mullion-encode-thread");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    qos::Render();
    std::unique_lock<mullion::mutex> lock(encode_mutex_);
    for (;;) {
      encode_changed_.wait(lock, [&] { return encode_stop_ || !encode_jobs_.empty(); });
      if (encode_stop_)
        return;
      auto job = std::move(encode_jobs_.front());
      encode_jobs_.pop_front();
      lock.unlock();
      job();
      job = {};
      lock.lock();
    }
  }

  // a pass EncodePass encodes with nothing of the queue's: no timestamps, no resolver words read back, no wait
  static bool
  Parallel(const EncoderData *pass) {
    if (pass->stamps)
      return false;
    switch (pass->type) {
    case EncoderType::Null:
    case EncoderType::Clear:
    case EncoderType::Blit:
    case EncoderType::Compute:
    case EncoderType::Resolve:
      return true;
    case EncoderType::Render:
      return !static_cast<const RenderEncoderData *>(pass)->omitted;
    case EncoderType::ComputeParts:
      return !static_cast<const ComputePartsEncoderData *>(pass)->indirect;
    // a flag of the command buffer's, which EncodeParallel carries to the next where it ends one
    case EncoderType::Settle:
      return AliasesInside();
    default:
      return false;
    }
  }

  // non-mutating per-submission decision to encode hoisted upload blits ahead of a render pass or merged render chain
  struct ApprovedHoist {
    RenderEncoderData *render = nullptr;
    BlitEncoderData *blit = nullptr;
    BlitEncoderData *pre_blit = nullptr;
    EncoderData *trailing_order_null = nullptr;
    // earliest list index in this ExecuteCommandLists submission whose trailing render pass (and any later list's
    // up to this list) was synchronously verified hazard-free ahead of `blit` / `pre_blit`
    uint32_t cross_list_safe_from = UINT32_MAX;
    bool
    HasBlit() const {
      return blit != nullptr || pre_blit != nullptr;
    }
  };

  void
  DumpHoistTrace() const {
    if (!trace::Heavy(trace::Pass))
      return;
    auto &t = device_->hoist_trace;
    const uint64_t hoist_imm = t.hoist_immediate.exchange(0, std::memory_order_relaxed);
    const uint64_t hoist_def = t.hoist_deferred.exchange(0, std::memory_order_relaxed);
    const uint64_t r_dis = t.refuse_disabled_or_state.exchange(0, std::memory_order_relaxed);
    const uint64_t r_non_render = t.refuse_non_render_cur.exchange(0, std::memory_order_relaxed);
    const uint64_t r_bounds = t.refuse_non_default_or_bounds.exchange(0, std::memory_order_relaxed);
    const uint64_t r_range = t.refuse_overlaps_range.exchange(0, std::memory_order_relaxed);
    const uint64_t r_tail = t.refuse_overlaps_tail.exchange(0, std::memory_order_relaxed);
    const uint64_t r_barrier = t.refuse_barrier_state.exchange(0, std::memory_order_relaxed);
    const uint64_t r_noview = t.refuse_no_view_usage.exchange(0, std::memory_order_relaxed);
    const uint64_t r_cbv_op = t.refuse_cbv_opaque.exchange(0, std::memory_order_relaxed);
    const uint64_t r_srv_op = t.refuse_srv_opaque.exchange(0, std::memory_order_relaxed);
    const uint64_t r_nonlin = t.refuse_non_linear_va.exchange(0, std::memory_order_relaxed);
    const uint64_t r_tbl = t.refuse_table_overlap.exchange(0, std::memory_order_relaxed);
    const uint64_t e_ok = t.exec_hoist_approved.exchange(0, std::memory_order_relaxed);
    const uint64_t e_ref = t.exec_hoist_refused.exchange(0, std::memory_order_relaxed);
    const uint64_t ec_ok = t.exec_chain_hoist_approved.exchange(0, std::memory_order_relaxed);
    const uint64_t ec_ref = t.exec_chain_hoist_refused.exchange(0, std::memory_order_relaxed);
    const uint64_t c_join = t.continue_joined.exchange(0, std::memory_order_relaxed);
    const uint64_t c_nr = t.continue_refused_not_render.exchange(0, std::memory_order_relaxed);
    const uint64_t c_tb = t.continue_refused_target_barriers.exchange(0, std::memory_order_relaxed);
    const uint64_t c_att = t.continue_refused_attachments.exchange(0, std::memory_order_relaxed);
    if (!(hoist_imm | hoist_def | r_dis | r_non_render | r_bounds | r_range | r_tail | r_barrier | r_noview |
          r_cbv_op | r_srv_op | r_nonlin | r_tbl | e_ok | e_ref | ec_ok | ec_ref | c_join | c_nr | c_tb | c_att))
      return;
    TRACE_IN(Pass, "queue ", this, ": hoist_trace imm=", hoist_imm, " def=", hoist_def, " r_state=", r_dis,
             " r_non_render=", r_non_render, " r_bounds=", r_bounds, " r_range=", r_range, " r_tail=", r_tail,
             " r_barrier=", r_barrier, " r_noview=", r_noview, " r_cbv_opaque=", r_cbv_op, " r_srv_opaque=", r_srv_op,
             " r_nonlin=", r_nonlin, " r_table=", r_tbl, " exec_ok=", e_ok, " exec_ref=", e_ref,
             " chain_ok=", ec_ok, " chain_ref=", ec_ref, " cont_join=", c_join, " cont_non_render=", c_nr,
             " cont_target_barriers=", c_tb, " cont_attachments=", c_att);
  }

  // true when Pass A's active attachments cover an implicit-decay COMMON -> RENDER_TARGET/DEPTH_WRITE acquire in Pass B
  template <typename HasColor>
  static bool
  TargetBarrierActiveInTargets(
      const RenderTargetBarrier &a, uint8_t dsv_readonly_flags, obj_handle_t depth_tex, obj_handle_t stencil_tex,
      HasColor &&has_color_tex
  ) {
    if (!a.texture)
      return false;
    if (a.is_dsv) {
      if (dsv_readonly_flags)
        return false;
      if (a.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
        return a.single_subresource && depth_tex == a.texture && stencil_tex == a.texture;
      return depth_tex == a.texture || stencil_tex == a.texture;
    }
    if (a.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
      return false;
    return has_color_tex(a.texture);
  }

  // true when Pass A's trailing target rest-state transitions match Pass B's leading target acquire transitions
  // symmetrically, or when Pass B has an implicit-decay COMMON -> RENDER_TARGET/DEPTH_WRITE leading acquire on an
  // attachment that was already active as an RTV/writable DSV in Pass A without an explicit trailing rest barrier
  template <typename IsActiveTarget>
  static bool
  TargetBarriersMatch(
      const std::array<RenderTargetBarrier, RenderEncoderData::kMaxTargetBarriers> &rest, uint8_t rest_count,
      const RenderEncoderData *b, IsActiveTarget &&is_active_target, bool pre_hoist_deferred_to_chain = false
  ) {
    if (b->leading_target_acquire_count == 0) {
      if (rest_count != 0)
        return false;
      return b->overlap != PassOverlap::Ordered || (pre_hoist_deferred_to_chain && b->ordered_only_by_pre_hoist);
    }
    if (b->overlap != PassOverlap::Ordered || !b->ordered_only_by_target_acquire ||
        b->leading_target_acquire_count < rest_count)
      return false;
    std::array<bool, RenderEncoderData::kMaxTargetBarriers> matched{};
    for (uint8_t i = 0; i < rest_count; i++) {
      const auto &r = rest[i];
      bool found = false;
      for (uint8_t j = 0; j < b->leading_target_acquire_count; j++) {
        const auto &a = b->leading_target_acquire[j];
        if (!matched[j] && a.texture == r.texture && a.subresource == r.subresource && a.state == r.state &&
            a.is_dsv == r.is_dsv) {
          matched[j] = true;
          found = true;
          break;
        }
      }
      if (!found)
        return false;
    }
    for (uint8_t j = 0; j < b->leading_target_acquire_count; j++) {
      if (matched[j])
        continue;
      const auto &a = b->leading_target_acquire[j];
      if (a.state != D3D12_RESOURCE_STATE_COMMON)
        return false;
      for (uint8_t i = 0; i < rest_count; i++)
        if (rest[i].texture == a.texture)
          return false;
      if (!is_active_target(a))
        return false;
    }
    return true;
  }

  // a list's first and last passes that encode, each null where a Null pass that orders or has timestamps is between
  // it and the list's end (MTLD3D12GraphicsCommandList's StartRecord and Close)
  static std::pair<EncoderData *, EncoderData *>
  Ends(EncoderData *list, const ApprovedHoist &hoist = {}, bool hoist_deferred_to_chain = false) {
    EncoderData *first = nullptr, *last = nullptr;
    bool open = true;
    auto visit = [&](EncoderData *pass) {
      if (pass->type == EncoderType::Null && !pass->stamps && last && last->type == EncoderType::Render &&
          static_cast<const RenderEncoderData *>(last)->trailing_rest_null == pass)
        return;
      bool orders = pass->type == EncoderType::Null && (pass->overlap == PassOverlap::Ordered || pass->stamps);
      if (pass->type != EncoderType::Null && !first && open)
        first = pass;
      open = open && !orders;
      if (pass->type != EncoderType::Null)
        last = pass;
      else if (orders)
        last = nullptr;
    };
    for (auto pass = list; pass; pass = pass->next) {
      if (pass == hoist.blit || pass == hoist.trailing_order_null ||
          (hoist_deferred_to_chain && pass == hoist.pre_blit))
        continue;
      if (pass == hoist.render) {
        if (hoist.blit && !hoist_deferred_to_chain)
          visit(hoist.blit);
        visit(hoist.render);
      } else {
        visit(pass);
      }
    }
    return {first, last};
  }

  using MetalRenderCommandEncoder =
      std::conditional_t<Metal4, WMT::Metal4RenderCommandEncoder, WMT::RenderCommandEncoder>;

  // a render pass the next one goes on in (Continues): its encoder, the fence its end updates, and the rectangles its
  // draws have set (of WMT::kPassRectangles)
  struct OpenPass {
    WMT::Reference<MetalRenderCommandEncoder> encoder{};
    WMT::Fence update;
    uint32_t scissors = 0, viewports = 0;
  };

  // value snapshot of the render pass held open across batched ExecuteCommandLists submissions so the next submission
  // never dereferences a RenderEncoderData from an earlier command list
  struct BatchPassDesc {
    struct Attachment {
      obj_handle_t texture = 0;
      uint16_t level = 0;
      uint16_t slice = 0;
      uint32_t depth_plane = 0;
      WMTStoreAction store_action = WMTStoreActionDontCare;
      bool has_resolve = false;
    };
    std::array<Attachment, 8> colors{};
    Attachment depth{};
    Attachment stencil{};
    obj_handle_t visibility_buffer = 0;
    uint32_t render_target_width = 0;
    uint32_t render_target_height = 0;
    uint16_t render_target_array_length = 0;
    uint8_t default_raster_sample_count = 0;
    uint8_t programmed_samples = 0;
    uint8_t dsv_readonly_flags = 0;
    bool rasterless = false;
    std::array<WMTSamplePosition, std::size(WMTRenderPassInfo{}.sample_positions)> sample_positions{};
    std::array<RenderTargetBarrier, RenderEncoderData::kMaxTargetBarriers> trailing_target_rest{};
    uint8_t trailing_target_rest_count = 0;
  };

  static void
  CloseOpenPass(OpenPass &open) {
    if (!open.encoder.handle)
      return;
    if (open.update.handle)
      open.encoder.updateFence(open.update, WMTRenderStageFragment);
    open.encoder.endEncoding();
    open = {};
  }

  static bool
  CanKeepBatchPass(const EncoderData *pass) {
    if (!pass || pass->type != EncoderType::Render || pass->stamps)
      return false;
    auto *r = static_cast<const RenderEncoderData *>(pass);
    if (r->writes_uav || r->used_depth_bounds || r->omitted)
      return false;
    auto storeable = [](const auto &att) {
      return !att.attachment || att.store_action == WMTStoreActionStore;
    };
    for (unsigned i = 0; i < r->colors.size(); i++)
      if (!storeable(r->colors[i]) || r->colors[i].resolve_attachment)
        return false;
    return storeable(r->depth) && storeable(r->stencil);
  }

  static BatchPassDesc
  SnapshotBatchPass(const RenderEncoderData *r) {
    BatchPassDesc desc{};
    for (unsigned i = 0; i < r->colors.size(); i++) {
      auto &src = r->colors[i];
      desc.colors[i] = {src.attachment.texture().handle, src.level, src.slice, src.depth_plane, src.store_action,
                        bool(src.resolve_attachment)};
    }
    desc.depth = {r->depth.attachment.texture().handle, r->depth.level, r->depth.slice, r->depth.depth_plane,
                  r->depth.store_action, false};
    desc.stencil = {r->stencil.attachment.texture().handle, r->stencil.level, r->stencil.slice, r->stencil.depth_plane,
                    r->stencil.store_action, false};
    desc.visibility_buffer = r->visibility_buffer;
    desc.render_target_width = r->render_target_width;
    desc.render_target_height = r->render_target_height;
    desc.render_target_array_length = r->render_target_array_length;
    desc.default_raster_sample_count = r->default_raster_sample_count;
    desc.programmed_samples = r->programmed_samples;
    desc.dsv_readonly_flags = r->dsv_readonly_flags;
    desc.rasterless = r->rasterless;
    desc.sample_positions = r->sample_positions;
    desc.trailing_target_rest = r->trailing_target_rest;
    desc.trailing_target_rest_count = r->trailing_target_rest_count;
    return desc;
  }

  static bool
  CanChainOnBatchPass(const EncoderData *pass) {
    if (!pass || pass->type != EncoderType::Render || pass->stamps)
      return false;
    auto *r = static_cast<const RenderEncoderData *>(pass);
    // cross-ExecuteCommandLists continuation declines passes that need pre-pass resolvers/copies or write
    // UAVs/stream output (which an earlier submission's draws cannot order without splitting)
    return !r->before_head.next.ptr && !r->omitted && !r->writes_uav;
  }

  static bool
  CanContinueBatchDesc(
      const BatchPassDesc &x, const EncoderData *b, uint32_t scissors, uint32_t viewports,
      bool pre_hoist_deferred_to_chain = false, MTLD3D12Device::HoistTraceCounters *trace_counters = nullptr
  ) {
    if (!CanChainOnBatchPass(b)) {
      if (trace_counters)
        trace_counters->continue_refused_not_render.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    auto *y = static_cast<const RenderEncoderData *>(b);
    auto is_active_target = [&](const RenderTargetBarrier &a) {
      return TargetBarrierActiveInTargets(a, x.dsv_readonly_flags, x.depth.texture, x.stencil.texture,
                                          [&](obj_handle_t tex) {
                                            for (const auto &c : x.colors)
                                              if (c.texture == tex)
                                                return true;
                                            return false;
                                          });
    };
    if (!TargetBarriersMatch(x.trailing_target_rest, x.trailing_target_rest_count, y, is_active_target,
                             pre_hoist_deferred_to_chain)) {
      if (trace_counters)
        trace_counters->continue_refused_target_barriers.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    auto same = [](const BatchPassDesc::Attachment &p, const auto &q) {
      return p.texture == q.attachment.texture().handle &&
             (!p.texture || (p.level == q.level && p.slice == q.slice && p.depth_plane == q.depth_plane &&
                             p.store_action == WMTStoreActionStore && q.load_action == WMTLoadActionLoad &&
                             q.store_action == WMTStoreActionStore));
    };
    for (unsigned i = 0; i < x.colors.size(); i++)
      if (!same(x.colors[i], y->colors[i]) || x.colors[i].has_resolve || y->colors[i].resolve_attachment) {
        if (trace_counters)
          trace_counters->continue_refused_attachments.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
    const bool ok = same(x.depth, y->depth) && same(x.stencil, y->stencil) &&
                    x.dsv_readonly_flags == y->dsv_readonly_flags &&
                    x.visibility_buffer == y->visibility_buffer && x.rasterless == y->rasterless &&
                    x.render_target_width == y->render_target_width &&
                    x.render_target_height == y->render_target_height &&
                    x.render_target_array_length == y->render_target_array_length &&
                    x.default_raster_sample_count == y->default_raster_sample_count &&
                    x.programmed_samples == y->programmed_samples &&
                    !memcmp(x.sample_positions.data(), y->sample_positions.data(), sizeof(x.sample_positions)) &&
                    scissors + y->scissors <= WMT::kPassRectangles &&
                    viewports + y->viewports <= WMT::kPassRectangles;
    if (!ok && trace_counters)
      trace_counters->continue_refused_attachments.fetch_add(1, std::memory_order_relaxed);
    return ok;
  }

  // whether render pass `b`, a list's first, goes on in the encoder of `a`, the last of the list before, as one pass
  // of Metal's: their draws may run in order in one ("the second command list (D) may begin executing work before all
  // work from the first (C) has finished", ID3D12CommandQueue::ExecuteCommandLists), and Metal then neither stores
  // the attachments nor loads them again. so `b` is no ordering point, has the attachments `a` stores and loads them,
  // counts in the same occlusion window, and needs no timestamp of either's end. its resolvers run before the pass it
  // goes on in (EncodePass's `joined`): as no ordering point is between the two, what they read was there then too
  static bool
  Continues(
      const EncoderData *a, const EncoderData *b, uint32_t scissors, uint32_t viewports,
      bool pre_hoist_deferred_to_chain = false, MTLD3D12Device::HoistTraceCounters *trace_counters = nullptr
  ) {
    if (!a || !b || a->type != EncoderType::Render || b->type != EncoderType::Render || a->stamps || b->stamps) {
      if (trace_counters)
        trace_counters->continue_refused_not_render.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    auto x = static_cast<const RenderEncoderData *>(a), y = static_cast<const RenderEncoderData *>(b);
    auto is_active_target = [&](const RenderTargetBarrier &acq) {
      return TargetBarrierActiveInTargets(acq, x->dsv_readonly_flags, x->depth.attachment.texture().handle,
                                          x->stencil.attachment.texture().handle, [&](obj_handle_t tex) {
                                            for (const auto &c : x->colors)
                                              if (c.attachment.texture().handle == tex)
                                                return true;
                                            return false;
                                          });
    };
    if (!TargetBarriersMatch(x->trailing_target_rest, x->trailing_target_rest_count, y, is_active_target,
                             pre_hoist_deferred_to_chain)) {
      if (trace_counters)
        trace_counters->continue_refused_target_barriers.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    auto same = [](auto &p, auto &q) {
      return p.attachment.texture().handle == q.attachment.texture().handle &&
             (!p.attachment || (p.level == q.level && p.slice == q.slice && p.depth_plane == q.depth_plane &&
                                p.store_action == WMTStoreActionStore && q.load_action == WMTLoadActionLoad &&
                                q.store_action == WMTStoreActionStore));
    };
    for (unsigned i = 0; i < x->colors.size(); i++)
      if (!same(x->colors[i], y->colors[i]) || x->colors[i].resolve_attachment || y->colors[i].resolve_attachment) {
        if (trace_counters)
          trace_counters->continue_refused_attachments.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
    const bool ok = same(x->depth, y->depth) && same(x->stencil, y->stencil) &&
                    x->dsv_readonly_flags == y->dsv_readonly_flags &&
                    x->visibility_buffer == y->visibility_buffer && x->rasterless == y->rasterless &&
                    x->render_target_width == y->render_target_width &&
                    x->render_target_height == y->render_target_height &&
                    x->render_target_array_length == y->render_target_array_length &&
                    x->default_raster_sample_count == y->default_raster_sample_count &&
                    x->programmed_samples == y->programmed_samples &&
                    !memcmp(x->sample_positions.data(), y->sample_positions.data(), sizeof(x->sample_positions)) &&
                    scissors + y->scissors <= WMT::kPassRectangles && viewports + y->viewports <= WMT::kPassRectangles;
    if (!ok && trace_counters)
      trace_counters->continue_refused_attachments.fetch_add(1, std::memory_order_relaxed);
    return ok;
  }

  // how many commands a pass has, with the one each of its lists starts with: what encoding it costs
  static uint64_t
  Commands(const EncoderData *pass) {
    switch (pass->type) {
    case EncoderType::Clear:
    case EncoderType::Render:
      return pass->commands + 2;
    case EncoderType::Blit:
    case EncoderType::Compute:
    case EncoderType::ComputeParts:
      return pass->commands + 1;
    default:
      return 1;
    }
  }

  // what the queue does and where it waits, with MULLION_LOG_LEVEL=trace: the last lines of a hang name it
  template <typename... Args>
  void
  Trace(const Args &...args) {
    if (Logger::logLevel() == LogLevel::Trace)
      TRACE(GetTickCount64(), " ms, queue ", this, " thread ", GetCurrentThreadId(), ": ", args...);
  }

  // true when the queue holds its work back: `work` is then done after what it holds, and `begin` starts holding
  template <typename Work>
  bool
  Hold(Work &&work, bool begin = false, Com<MTLD3D12Fence, false> pending_fence = {}) {
    std::unique_lock<mullion::mutex> lock(held_mutex_);
    if (!holding_ && !batch_open_ && !begin && !gate_->closed)
      return false;
    if (!held_thread_.joinable())
      held_thread_ = mullion::thread([this] { CommitHeld(); });
    holding_ = true;
    held_.push_back({++held_enqueued_, std::forward<Work>(work), std::move(pending_fence)});
    held_changed_.notify_all();
    return true;
  }

  bool
  Holding() {
    std::unique_lock<mullion::mutex> lock(held_mutex_);
    return holding_ || gate_->closed;
  }

  bool
  Queued() {
    std::unique_lock<mullion::mutex> lock(held_mutex_);
    return holding_ || batch_open_ || gate_->closed;
  }

  bool
  HoldsWork() final {
    return Holding();
  }

  void
  RequestFlushLocked() {
    if (batch_open_ || !held_.empty()) {
      flush_through_ = held_enqueued_;
      flush_requested_ = true;
      held_changed_.notify_all();
    }
  }

  void
  RequestFlush() {
    if (!BatchSubmit())
      return;
    std::lock_guard<mullion::mutex> lock(held_mutex_);
    RequestFlushLocked();
  }

  void
  CommitHeld() {
    env::setThreadName("mullion-held-work-thread");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    qos::Render();
    held_thread_id_ = GetCurrentThreadId();
    std::unique_lock<mullion::mutex> lock(held_mutex_);
    for (;;) {
      if (held_.empty()) {
        if (batch_open_) {
          auto now = std::chrono::steady_clock::now();
          bool should_flush =
              held_stop_ || (flush_requested_ && held_done_ >= flush_through_) || now >= batch_deadline_;
          if (!should_flush) {
            auto until = std::min(now + kBatchIdleTimeout, batch_deadline_);
            auto pred = [&] {
              return held_stop_ || !held_.empty() || (flush_requested_ && held_done_ >= flush_through_) || !batch_open_;
            };
            while (!pred()) {
              auto cur = std::chrono::steady_clock::now();
              if (cur >= until)
                break;
              // wait_for with a positive duration avoids mullion::condition_variable::wait_until's inverted subtraction
              held_changed_.wait_for(lock, std::chrono::ceil<std::chrono::milliseconds>(until - cur));
            }
            if (!held_.empty())
              continue;
            if (!batch_open_) {
              if (flush_requested_ && held_done_ >= flush_through_)
                flush_requested_ = false;
              continue;
            }
            should_flush = true;
          }
          if (should_flush) {
            uint64_t flushed_target = held_done_;
            lock.unlock();
            FlushBatch();
            lock.lock();
            if (flush_requested_ && flush_through_ <= flushed_target)
              flush_requested_ = false;
            if (held_stop_)
              return;
            continue;
          }
        }
        if (held_stop_)
          return;
        held_changed_.wait(lock, [&] { return held_stop_ || !held_.empty() || batch_open_; });
        if (held_stop_ && !batch_open_)
          return;
        continue;
      }
      if (held_stop_) {
        if (batch_open_) {
          lock.unlock();
          FlushBatch();
          lock.lock();
        }
        return;
      }
      // the deque is the lock's: the work is taken out of it before it runs, and its place stays until it is done
      auto seq = held_.front().seq;
      auto work = std::move(held_.front().run);
      held_.front().pending_fence = nullptr;
      lock.unlock();
      Trace("held work starts");
      work();
      work = {};
      lock.lock();
      held_.pop_front();
      held_done_ = seq;
      Trace("held work done, ", held_.size(), " left");
      if (held_.empty()) {
        holding_ = false;
        held_changed_.notify_all();
      }
      if (flush_requested_ && held_done_ >= flush_through_) {
        uint64_t flushed_target = held_done_;
        if (batch_open_) {
          lock.unlock();
          FlushBatch();
          lock.lock();
        }
        if (flush_requested_ && flush_through_ <= flushed_target)
          flush_requested_ = false;
      }
    }
  }

  // the list the queue records on (LaterEncoderData), and the memory of the last build it recorded there
  Com<ID3D12CommandAllocator> own_allocator_;
  Com<ID3D12GraphicsCommandList4> own_list_;
  std::vector<Com<ID3D12Resource>> own_buffers_;
  // top-level structures deserialized before every structure their instances name was there, which a serialized
  // structure's pointers need not be until it is used (DXR, "..._POSTBUILD_INFO_SERIALIZATION_DESC"): each is built
  // again when they are, unless something else has filled its memory by then
  struct Unresolved {
    D3D12_GPU_VIRTUAL_ADDRESS destination;
    std::shared_ptr<AccelerationStructure> structure;
    std::shared_ptr<const AccelerationStructureInputs> inputs;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS described;
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
  };
  std::vector<Unresolved> unresolved_;

  // the process's queues, for MULLION_TRACE_RESOURCE: what each has on the GPU when a tile mapping is made, and for
  // GetDeviceRemovedReason, which reads their command buffers' feedback (SettleCommandQueueFeedback)
  static inline mullion::mutex queues_mutex_;
  static inline std::vector<MTLD3D12CommandQueueImpl *> queues_;

  // command buffers whose work the GPU has finished, and whose fences are signalled, with Metal's feedback still to
  // come (the status, an error and GPU times: Metal 4's commit feedback handler gives them some milliseconds after the
  // queue's event, Metal 3's completed status comes after the slot's event): its sequence number with each. an error
  // read in one removes the device, as one read before the fences would have
  mullion::mutex feedback_mutex_;
  std::vector<std::pair<WMT::Reference<MetalCommandBuffer>, uint64_t>> unsettled_;

  // reads what feedback has come, all of it when `wait`
  void
  SettleFeedback(bool wait) {
    std::lock_guard lock(feedback_mutex_);
    std::erase_if(unsettled_, [&](auto &unsettled) {
      auto &[cmdbuf, seq] = unsettled;
      if (wait)
        cmdbuf.waitUntilCompleted();
      auto status = cmdbuf.status();
      if (status <= WMTCommandBufferStatusScheduled)
        return false;
      if (status == WMTCommandBufferStatusError) {
        bool first = SUCCEEDED(device_->RemovedReason());
        auto line = str::format(first ? "Device error: " : "", "queue ", this, ", command buffer ", seq,
                                first ? ": " : " fails too: ", cmdbuf.error().description().getUTF8String());
        if (first)
          ERR(line);
        else
          TRACE_IN(Gpu, line);
        device_->LoseDevice();
      }
      return true;
    });
  }

public:
  static void
  SettleAll(MTLD3D12Device *device) {
    std::lock_guard<mullion::mutex> lock(queues_mutex_);
    for (auto queue : queues_)
      if (queue->device_ == device)
        queue->SettleFeedback(true);
  }

  static void
  FlushAll(MTLD3D12Device *device) {
    if (!BatchSubmitEnabled())
      return;
    std::lock_guard<mullion::mutex> lock(queues_mutex_);
    for (auto queue : queues_)
      if (queue->device_ == device)
        queue->RequestFlush();
  }

  static void
  OutlastAll(MTLD3D12Device *device, const std::shared_ptr<void> &kept) {
    std::lock_guard<mullion::mutex> lock(queues_mutex_);
    for (auto queue : queues_)
      if (queue->device_ == device)
        queue->Outlast(kept);
  }

  // `kept` lives until what the queue was given before now has completed: the work held for its thread, which is
  // encoded there, and the command buffers on the GPU. the wait is the thread's, behind that work, so the caller
  // takes no lock a submission holds
  void
  Outlast(const std::shared_ptr<void> &kept) {
    {
      std::unique_lock<mullion::mutex> lock(held_mutex_);
      if (!holding_ && !batch_open_ && !gate_->closed && !inflight_cmdbuf_count_.load())
        return;
    }
    Hold([this, kept]() mutable {
      // ends after the lock, where the work has completed already
      std::function<void()> keeps = [kept = std::move(kept)] {};
      std::lock_guard<mullion::mutex> lock(mutex_commit_);
      uint64_t seq = batch_inflight_ ? inflight_cmdbuf_seq_.load(std::memory_order_relaxed)
                                     : inflight_cmdbuf_seq_.load(std::memory_order_relaxed) - 1;
      retired_.Expect(seq, std::move(keeps));
    }, true);
  }

private:

  std::string
  QueuesInFlight() {
    std::lock_guard<mullion::mutex> lock(queues_mutex_);
    std::string text;
    for (auto queue : queues_)
      if (queue->device_ == device_)
        text += str::format(text.empty() ? "" : ", ", queue == this ? "this " : "", queue, " ",
                            queue->inflight_cmdbuf_count_.load(), " in flight");
    return text;
  }

  // tile mappings: a Metal 4 queue makes them, once the work before has run and before the work after is committed
  // (Metal 4's mappings hold for the classic queue's work ordered after them)
  WMT::Reference<WMT::MTL4CommandQueue> mapping_queue_;
  Rc<Fence> mapped_;
  uint64_t mapping_value_ = 0;

  // mapping work, in order with the queue's other work: held with it, so the caller goes on to what a held wait
  // waits for. `update` owns what it names
  template <typename Update>
  void
  Map(Update &&update) {
    auto work = [this, update = std::forward<Update>(update)] {
      auto scope = StartCommitting();
      if (!mapping_queue_) {
        mapping_queue_ = device_->GetMTLDevice().newMTL4CommandQueue();
        mapped_ = new Fence(device_->GetMTLDevice());
      }
      Trace("tile mappings: waits for the work before");
      if (!scope.Settle())
        return;
      // nothing more reaches the GPU of a removed device (Gate::Run)
      if (FAILED(device_->RemovedReason()))
        return;
      // the heaps it maps from must be resident by now, as for a command buffer
      device_->CommitResidency();
      TRACE_IN(Resource, "queue ", this, ": tile mapping ", mapping_value_ + 1, " made; queues: ", QueuesInFlight());
      update(mapping_queue_);
      mapping_queue_.signalEvent(mapped_->sharedEvent(), ++mapping_value_);
      Trace("tile mappings: waits for mapping ", mapping_value_);
      mapped_->wait(mapping_value_);
      // a GPU wait orders mapping memory across queues (Metal, Resource synchronization: events)
      scope.Start();
      if constexpr (Metal4)
        if (!scope.inflight->cmdbuf)
          return;
      // a process that may be captured has only the CPU wait above: Metal's capture never sees the mapping queue's
      // signal, so a captured command buffer waiting for it is never scheduled, and every queue stops behind it
      static const bool capturable = env::getEnvVar("MTL_CAPTURE_ENABLED") == "1";
      if (!capturable)
        scope.inflight->cmdbuf.encodeWaitForEvent(mapped_->sharedEvent(), mapping_value_);
      Trace("tile mappings: done");
    };
    bool held_map = false;
    if (BatchContinuePass()) {
      std::lock_guard<mullion::mutex> chain_lock(submit_chain_mutex_);
      submit_chain_.Reset();
      held_map = Hold(work);
    } else {
      held_map = Hold(work);
    }
    if (!held_map)
      work();
  }

  // Metal lets go of the memory a resource's unmapped tiles had when the resource next has a tile mapped: until then
  // they read it, and take writes to it (seen of buffers, and of textures that shaders can write). a buffer has a tile
  // past its end for this (BufferAllocation), mapped to the device's spare tile. a texture's mapped tile, copied onto
  // itself, is such a mapping and changes none; with none mapped, its first tile is mapped to the spare tile and
  // unmapped again, which leaves that one tile reading the spare one
  std::function<void(WMT::MTL4CommandQueue)>
  Settle(const Tiling &tiling, MTLD3D12Resource *resource) {
    if (!tiling.texture)
      return [this, res = Com(resource)](WMT::MTL4CommandQueue queue) {
        auto buffer = res->buffer->current();
        queue.updateMappings(buffer->buffer(), false, device_->SpareTile(), std::vector<WMTSparseBufferMapping>{
            {WMTSparseMappingModeMap, buffer->sparse_tile_count, 1, 0}});
      };
    auto &mapped = resource->mapped_tiles;
    auto bound = std::find(mapped.begin(), mapped.end(), true);
    auto at = tiling.place(bound == mapped.end() ? 0 : bound - mapped.begin());
    if (bound != mapped.end())
      return [res = Com(resource), at](WMT::MTL4CommandQueue queue) {
        auto texture = res->texture->current()->texture();
        queue.copyMappings(texture, texture, true, std::vector<WMTSparseTextureMappingCopy>{
            {at.origin, at.size, at.level, at.slice, at.origin, at.level, at.slice}});
      };
    return [this, res = Com(resource), at](WMT::MTL4CommandQueue queue) mutable {
      for (auto mode : {WMTSparseMappingModeMap, WMTSparseMappingModeUnmap}) {
        at.mode = mode;
        queue.updateMappings(res->texture->current()->texture(), true, device_->SpareTile(), std::vector{at});
      }
    };
  }

  std::atomic_uint64_t inflight_cmdbuf_seq_ = 1;
  std::atomic_uint64_t inflight_cmdbuf_count_ = 0;
  std::atomic_uint64_t inflight_cmdbuf_stop_ = 0;

  std::shared_ptr<GPURecordTotals> record_totals_;
  std::shared_ptr<GPURecordChecks> own_checks_;

  struct InflightCommandBuffer {
    WMT::Reference<MetalCommandBuffer> cmdbuf{};
    WMT::Reference<WMT::Buffer> sparse_mappings{};
    std::shared_ptr<Gate> gate{};
    std::shared_ptr<GPURecordChecks> records{};
    HANDLE semaphore{};
    std::function<void()> completed{};
    std::vector<std::tuple<WMT::Reference<WMT::Buffer>, std::span<const uint32_t>, bool>> omitted{};
    // the timestamp queries the command buffer samples: the device's counter sample buffer it holds until it
    // completes, and where each sample taken is with the queries it is for
    WMT::Reference<WMT::CounterSampleBuffer> samples{};
    std::vector<std::pair<uint64_t, std::vector<std::pair<Com<MTLD3D12QueryHeap>, uint32_t>>>> sampled{};
    // the resolves of timestamps into readback buffers, which the CPU does when the command buffer completes
    struct Resolve {
      Com<MTLD3D12QueryHeap> heap;
      uint32_t first, count;
      Com<ID3D12Resource> readback;
      void *to;
      // how many of the command buffer's samples were taken before it: it reads its queries as they were then
      size_t after;
    };
    std::vector<Resolve> resolves{};
    // the allocators of the lists the command buffer is the last of
    std::vector<Com<MTLD3D12CommandAllocator>> allocators{};
    // MULLION_D3D12_GPU_ERRORS: the passes with indirect commands and where their resolvers keep their largest numbers
    std::vector<std::pair<std::string, const RenderEncoderData::Most *>> most{};
    // how many encoders of each kind it has, and whether it presents: what a report of one that does not complete says
    std::array<uint16_t, kEncoderTypes> encoders{};
    bool presents = false;
    // Metal 3: the buffer signals its slot's event after its work (EventWait); and whether what the completion thread
    // reads of it needs Metal to have completed it, not only the GPU its work (a dumped frame reads its status)
    bool signals = false, settles = false;
    diag::DebugGroups groups{};
    std::array<uint32_t, WMTMetal4AccelerationStructure + 1> physical{};
  };

  struct ProfileBuffer {
    uint32_t samples = 0;
    uint64_t committed = 0, cpu_begin = 0, gpu_begin = 0;
    struct Pass {
      const EncoderData *pass;
      uint64_t id;
      EncoderType type;
      uint32_t first, count, last;
      uint64_t encoding;
      std::string event;
    };
    std::vector<Pass> passes;
  };
  struct ProfileQueue {
    static inline std::atomic_uint64_t queues{0};
    uint64_t id = ++queues;
    std::array<ProfileBuffer, kCommandQueueSize> buffers;
  };
  std::unique_ptr<ProfileQueue> profile_ = diag::profile ? std::make_unique<ProfileQueue>() : nullptr;
  // the path of the queue's open events, which only its held work changes and reads (BeginEvent)
  std::string queue_events_;

  std::array<InflightCommandBuffer, kCommandQueueSize> inflight_cmdbuf_pool_;
  mullion::thread inflight_cmdbuf_wait_thread_;

  // a command buffer that does not complete stops the queue with no error from Metal: a thread reports the one the
  // completion thread has waited on for StuckTime(), with what Metal says of it and what is in it. a warning: one
  // list of very many draws takes as long
  static std::chrono::milliseconds
  StuckTime() {
    // MULLION_TRACE_GPU reports a command buffer sooner: after MULLION_TRACE_GPU_HANG_MS, 2 s unless it says
    static const auto time = [] {
      if (!trace::On(trace::Gpu))
        return std::chrono::milliseconds(10'000);
      auto given = env::getEnvVar("MULLION_TRACE_GPU_HANG_MS");
      return std::chrono::milliseconds(given.empty() ? 2000 : std::max(1, std::atoi(given.c_str())));
    }();
    return time;
  }
  mullion::mutex watch_mutex_;
  mullion::condition_variable watch_changed_;
  uint64_t watched_seq_ = 0;
  bool watch_stop_ = false;
  mullion::thread watch_thread_;

  void
  Watch() {
    env::setThreadName("mullion-cmdbuf-watch-thread");
    std::unique_lock<mullion::mutex> lock(watch_mutex_);
    while (!watch_stop_) {
      auto seq = watched_seq_;
      // the same one still, after the time: it is reported once, and the thread sleeps until another is waited on
      if (watch_changed_.wait_for(lock, StuckTime(), [&] { return watch_stop_ || watched_seq_ != seq; }) || !seq)
        continue;
      auto &inflight = inflight_cmdbuf_pool_[seq % kCommandQueueSize];
      std::string encoders;
      for (auto count : inflight.encoders)
        encoders += std::to_string(count) + " ";
      WARN("command buffer ", seq, " of queue ", this, " has not completed for ", StuckTime().count(),
          " ms; Metal's status of it is ", uint64_t(inflight.cmdbuf.status()), " (2 committed, 3 scheduled); encoders by kind: ",
          encoders, inflight.presents ? "and a present" : "");
      FLIGHT_IN(Gpu, "queue %p: command buffer %llu has not completed in %lld ms, status %llu", this, seq,
             int64_t(StuckTime().count()), uint64_t(inflight.cmdbuf.status()));
      WMTFlightDump("a stuck command buffer");
      watch_changed_.wait(lock, [&] { return watch_stop_ || watched_seq_ != seq; });
    }
  }

  // the command buffer the completion thread waits on, 0 for none
  void
  Watched(uint64_t seq) {
    std::lock_guard<mullion::mutex> lock(watch_mutex_);
    watched_seq_ = seq;
    watch_changed_.notify_all();
  }

  mullion::mutex mutex_commit_;
  struct DeferredFollow {
    Com<MTLD3D12Fence, false> fence;
    uint64_t value;
    uint64_t seq;
  };
  // synchronous cross-ExecuteCommandLists render-chain decision computed while descriptor heaps are live/frozen
  struct CrossEclPlan {
    uint64_t join_chain_id = 0;
    uint32_t join_start_pos = 0;
    uint32_t join_count = 0;
    uint64_t tail_chain_id = 0;
    uint32_t tail_head_list = 0;
    uint32_t tail_head_pos = 0;
  };
  // under submit_chain_mutex_ (acquired only on application submission threads, strictly outside held_mutex_):
  // lightweight summary of the active continuable render chain across batched ExecuteCommandLists calls
  struct SubmitChain {
    uint64_t chain_id = 0;
    uint32_t scissors = 0;
    uint32_t viewports = 0;
    BatchPassDesc tail_desc{};
    // one entry per render pass in the chain; null means opaque reads (fail closed for future hoisted blits)
    std::vector<std::shared_ptr<RenderPassReadSummary>> reads;

    bool
    Active() const {
      return chain_id != 0;
    }

    void
    Reset() {
      chain_id = 0;
      scissors = 0;
      viewports = 0;
      tail_desc = {};
      reads.clear();
    }
  };
  mullion::mutex submit_chain_mutex_;
  SubmitChain submit_chain_;
  uint64_t next_chain_id_ = 0;

  // under mutex_commit_: deferred-open continuable render chain held across batched ExecuteCommandLists + Signal
  // calls so later lists' hoisted upload blits can encode sequentially before opening one merged Metal render encoder;
  // all command allocators for entries and blits are pinned on `batch_inflight_->allocators` until GPU retirement
  struct PendingRenderChain {
    uint64_t chain_id = 0;
    uint32_t head_pos = 0;
    uint32_t tail_pos = 0;
    bool head_ordered = false;
    uint32_t scissors = 0;
    uint32_t viewports = 0;
    WMT::Reference<WMT::Buffer> sparse_mappings{};
    BatchPassDesc tail_desc{};
    std::string head_event;
    std::vector<BlitEncoderData *> blits;
    std::vector<RenderEncoderData *> entries;

    bool
    Empty() const {
      return entries.empty();
    }
  };

  // under mutex_commit_: the open batched command buffer, its counters, any deferred-open render chain held across
  // submissions, and Signals waiting for its commit
  InflightCommandBuffer *batch_inflight_ = nullptr;
  PendingRenderChain pending_chain_{};
  uint32_t batch_lists_ = 0;
  uint64_t batch_commands_ = 0;
  bool batch_has_signal_ = false;
  std::chrono::steady_clock::time_point batch_opened_at_{};
  std::vector<DeferredFollow> batch_follow_;
  std::vector<Com<MTLD3D12Fence, false>> batch_pending_fences_;

  // encodes all accumulated hoisted blits sequentially ahead of one merged Metal render encoder covering the entire
  // deferred-open render chain, preserving `order_next_` for any following work
  void
  FlushPendingChainLocked(InflightCommandBuffer *inflight) {
    if (pending_chain_.Empty())
      return;
    auto chain = std::exchange(pending_chain_, {});
    if (!inflight || !inflight->cmdbuf || FAILED(device_->RemovedReason()))
      return;
    MetalCommandBuffer cmdbuf = inflight->cmdbuf;
    const bool saved_order_next = order_next_;
    order_next_ = chain.head_ordered;
    auto &pool = device_->timestamp_samples;
    auto encode_simple = [&](EncoderData *pass, bool force_ordered, OpenPass &open, bool keep,
                             std::span<EncoderData *const> joined) -> bool {
      inflight->encoders[size_t(pass->type)]++;
      WMTSampleBufferAttachmentInfo attachment{};
      typename ProfileBuffer::Pass *profiled = nullptr;
      std::string event;
      if (diag::events && !open.encoder.handle) {
        event = !chain.head_event.empty() ? chain.head_event
                                          : queue_events_ + (pass->event_path ? pass->event_path : "");
        inflight->groups.Enter(cmdbuf, event);
      }
      if (profile_) {
        auto &buffer = profile_->buffers[inflight_cmdbuf_seq_.load() % kCommandQueueSize];
        if (!inflight->samples && buffer.passes.empty())
          inflight->samples = pool.Take(device_->GetMTLDevice(), false, Metal4);
        auto count = pass->type == EncoderType::Render ? WMTRenderTimestampSamples : WMTTimestampSamplesPerStage;
        uint32_t first = ~0u;
        uint64_t reserved = std::min<uint64_t>(inflight->sampled.size(), pool.limit);
        if (inflight->samples && !open.encoder.handle && buffer.samples + reserved <= pool.limit &&
            count <= pool.limit - buffer.samples - reserved) {
          buffer.samples += count;
          first = pool.limit - buffer.samples;
          attachment = {inflight->samples, first, first + count - 1};
        }
        buffer.passes.push_back({pass, pass->id, pass->type, first, uint32_t(count),
                                 uint32_t(attachment.end_of_encoder_sample_index), diag::Now(), event});
        profiled = &buffer.passes.back();
      }
      if (force_ordered && !open.encoder.handle)
        order_next_ = true;
      PassSync sync = open.encoder.handle ? PassSync{} : NextSync(pass);
      const bool ok =
          EncodePass(cmdbuf, pass, attachment, chain.sparse_mappings, *inflight, nullptr, sync, open, keep, joined);
      if (ok)
        order_aliases_ = false;
      if (profiled) {
        profiled->encoding = diag::Now() - profiled->encoding;
        if (profiled->first != ~0u)
          profiled->first = uint32_t(attachment.start_of_encoder_sample_index);
      }
      return ok;
    };

    OpenPass open;
    bool ok = true;
    for (BlitEncoderData *blit : chain.blits) {
      if (!encode_simple(blit, false, open, false, {})) {
        ok = false;
        break;
      }
    }
    if (ok) {
      std::vector<EncoderData *> joined;
      if (chain.entries.size() > 1) {
        joined.reserve(chain.entries.size() - 1);
        for (size_t i = 1; i < chain.entries.size(); i++)
          joined.push_back(chain.entries[i]);
      }
      const bool had_blits = !chain.blits.empty();
      for (size_t i = 0; i < chain.entries.size(); i++) {
        const bool keep = i + 1 < chain.entries.size();
        const bool force_ord = (i == 0) && had_blits;
        const std::span<EncoderData *const> joined_span =
            i == 0 ? std::span<EncoderData *const>(joined) : std::span<EncoderData *const>{};
        if (!encode_simple(chain.entries[i], force_ord, open, keep, joined_span)) {
          ok = false;
          break;
        }
      }
    }
    CloseOpenPass(open);
    order_next_ = order_next_ || saved_order_next || (chain.entries.back()->trailing_rest_null != nullptr);
  }

  // commits `inflight` under mutex_commit_, dispatches any deferred Metal 4 Follows and releases pending_signals
  WMT::Reference<MetalCommandBuffer>
  EndCommandBufferLocked(InflightCommandBuffer *inflight) {
    FlushPendingChainLocked(inflight);
    auto ended = inflight->cmdbuf;
    if constexpr (!Metal4) {
      if (EventWait() &&
          (++ends_since_signal_ == ends_between_signals_ || inflight->presents || batch_has_signal_)) {
        // last, after all the buffer's work; the slot is the sequence number's until it retires
        auto seq = inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
        ended.encodeSignalEvent(slot_events_[seq % kCommandQueueSize], seq);
        inflight->signals = true;
      }
      if (batch_has_signal_ && ends_since_signal_)
        ends_between_signals_ = std::exchange(ends_since_signal_, 0);
    }
    if (diag::events)
      inflight->groups.Enter(ended, {});
    if (diag::trace_encoders) {
      auto &counts = inflight->physical;
      uint32_t render = counts[WMTMetal4Render], compute = counts[WMTMetal4Compute], blit = counts[WMTMetal4Blit];
      if constexpr (Metal4) {
        auto feedback = ended.feedback();
        render = feedback.render_passes;
        compute = feedback.compute_passes;
        blit = 0;
      }
      Logger::info(
          str::format("D3D12 encoders Metal", Metal4 ? 4 : 3, ": render=", render, " compute=", compute, " blit=", blit)
      );
      DumpHoistTrace();
    }
    (inflight->gate = gate_)->Commit(
        ended, profile_ ? &profile_->buffers[inflight_cmdbuf_seq_.load() % kCommandQueueSize].committed : nullptr
    );
    FLIGHT_HEAVY(Gpu, "queue %p: command buffer %llu is %#llx", this, inflight_cmdbuf_seq_.load(), ended.handle);
    inflight_cmdbuf_seq_.fetch_add(1, std::memory_order_release);
    inflight_cmdbuf_seq_.notify_one();

    auto follow = std::exchange(batch_follow_, {});
    auto pending_fences = std::exchange(batch_pending_fences_, {});
    batch_lists_ = 0;
    batch_commands_ = 0;
    batch_has_signal_ = false;
    batch_opened_at_ = {};
    {
      std::lock_guard<mullion::mutex> held_lock(held_mutex_);
      if (batch_open_) {
        batch_open_ = false;
        held_changed_.notify_all();
      }
    }
    if constexpr (Metal4) {
      for (auto &deferred : follow)
        gate_->After([queue = this, device = device_, event = completion_event_, fence = std::move(deferred.fence),
                      Value = deferred.value, seq = deferred.seq] {
          Follow(queue, device, event, fence.ptr(), Value, seq);
        });
    }
    for (auto &fence : pending_fences)
      fence->pending_signals.fetch_sub(1, std::memory_order_release);
    return ended;
  }

  void
  EndBatchLocked() {
    if (!batch_inflight_)
      return;
    auto pool = WMT::MakeAutoreleasePool();
    auto *inflight = std::exchange(batch_inflight_, nullptr);
    EndCommandBufferLocked(inflight);
  }

  void
  FlushBatch() {
    std::lock_guard<mullion::mutex> lock(mutex_commit_);
    EndBatchLocked();
  }

  void
  CommandBufferWaitingThread() {
    env::setThreadName("mullion-cmdbuf-waiting-thread");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    qos::Render();

    uint64_t internal_seq = 1;
    for (;;) {
      wait_while(inflight_cmdbuf_seq_, internal_seq, std::memory_order_acquire);
      if (inflight_cmdbuf_stop_.load() == internal_seq)
        break;
      auto &inflight = inflight_cmdbuf_pool_[internal_seq % kCommandQueueSize];

      wait_while(inflight.gate->closed, true);
      // a cancelled gate's: it never runs, and nothing of the queue's follows it
      if (inflight.cmdbuf.status() < WMTCommandBufferStatusCommitted) {
        for (auto &allocator : inflight.allocators)
          if (allocator)
            allocator->pending--;
        if (inflight.semaphore)
          ReleaseSemaphore(inflight.semaphore, 1, nullptr);
        inflight = {};
        retired_.Reach(internal_seq);
        inflight_cmdbuf_count_.fetch_sub(1, std::memory_order_release);
        inflight_cmdbuf_count_.notify_one();
        internal_seq++;
        continue;
      }
      Trace("waits for command buffer ", internal_seq);
      Watched(internal_seq);
      // Metal 4: the queue's event says the work is done; its feedback may come later, and only what reads it now
      // waits for it here: the profile, for its GPU times, and a dumped frame, for its status
      // Metal 3: the slot's event likewise, unless what is read now needs Metal to have completed the buffer: the
      // profile's GPU times, its counter samples (resolveCounterRange), or a dumped frame's status
      if constexpr (Metal4)
        profile_ || inflight.settles ? inflight.cmdbuf.waitUntilCompleted() : inflight.cmdbuf.waitForGPU();
      else if (inflight.cmdbuf.status() <= WMTCommandBufferStatusScheduled) {
        if (profile_ || !inflight.signals || inflight.samples || inflight.settles)
          inflight.cmdbuf.waitUntilCompleted();
        else
          inflight.cmdbuf.waitUntilSignaled(slot_events_[internal_seq % kCommandQueueSize], internal_seq);
      }
      auto completed = profile_ ? diag::Now() : 0;
      Watched(0);
      Trace("command buffer ", internal_seq, " completed");
      FLIGHT_HEAVY(Gpu, "queue %p: command buffer %llu completes, status %llu", this, internal_seq,
             uint64_t(inflight.cmdbuf.status()));
      device_->CheckAtomicLocks();
      if (record_totals_)
        CompareGPURecords(inflight.records, record_totals_);
      // read once: Metal may fail the buffer between two reads, and an error neither the report below nor the list of
      // buffers whose status is to come sees would be lost
      const auto status = inflight.cmdbuf.status();
      if (status == WMTCommandBufferStatusError) {
        // the first says why; Metal fails what follows a fault of the process's too. MULLION_TRACE_GPU has them all:
        // one Metal calls an innocent victim of a GPU recovery leaves the one at fault to another command buffer
        bool first = SUCCEEDED(device_->RemovedReason());
        if (first || trace::On(trace::Gpu)) {
          auto report = [&](const std::string &line) {
            if (first)
              ERR(line);
            else
              TRACE_IN(Gpu, line);
          };
          report(str::format(first ? "Device error: " : "", "queue ", this, ", command buffer ", internal_seq,
                             first ? ": " : " fails too: ", inflight.cmdbuf.error().description().getUTF8String()));
          for (auto &[label, most] : inflight.most)
            report(str::format("indirect commands of ", label, ": ", most->words[5], " commands of at most ",
                               most->call->max_count, most->call->max_count_buffer ? " with a count buffer" : "",
                               ", arguments at ", (void *)most->call->argument_buffer, "; the most instances ",
                               most->words[0], ", vertices or indices ", most->words[1], ", start ", most->words[2],
                               ", base vertex ", most->words[3], ", start instance ", most->words[4]));
        }
        device_->LoseDevice();
      }

      std::vector<uint64_t> clock(profile_ && profile_->buffers[internal_seq % kCommandQueueSize].samples
                                      ? device_->timestamp_samples.limit
                                      : inflight.sampled.size(),
                                  profile_ ? ~uint64_t(0) : 0);
      if (inflight.samples) {
        inflight.samples.resolveCounterRange(0, clock.size(), clock.data(), clock.size() * sizeof(uint64_t));
        device_->timestamp_samples.Return(std::move(inflight.samples));
      }
      if (profile_) {
        auto &buffer = profile_->buffers[internal_seq % kCommandQueueSize];
        uint64_t cpu_end, gpu_end;
        device_->GetMTLDevice().sampleTimestamps(cpu_end, gpu_end);
        auto lines = diag::Line("cmdbuf", profile_->id, internal_seq, buffer.committed, completed,
                                inflight.cmdbuf.gpuStartTime(), inflight.cmdbuf.gpuEndTime());
        lines += diag::Line("calibration", profile_->id, internal_seq, buffer.cpu_begin, buffer.gpu_begin, cpu_end, gpu_end);
        for (auto &pass : buffer.passes) {
          const char *kind = pass.type == EncoderType::Clear     ? "Clear"
                             : pass.type == EncoderType::Render  ? "Render"
                             : pass.type == EncoderType::Blit    ? "Blit"
                             : pass.type == EncoderType::Compute || pass.type == EncoderType::ComputeParts ? "Compute"
                             : pass.type == EncoderType::Resolve ? "Resolve"
                                                                 : "AccelerationStructure";
          std::string runs;
          auto name = [&](uint64_t pipeline) {
            auto label = device_->PassName(pass.pass, false, pipeline);
            return label.empty() ? str::format(kind, ':', pipeline) : label;
          };
          if (pass.type == EncoderType::Render || pass.type == EncoderType::Compute ||
              pass.type == EncoderType::ComputeParts) {
            std::shared_lock<mullion::shared_mutex> patch_lock(device_->pso_patch_lock);
            if (pass.type == EncoderType::Render)
              runs = diag::PipelineRuns(static_cast<const RenderEncoderData *>(pass.pass)->cmd_head, name);
            else if (pass.type == EncoderType::Compute)
              runs = diag::PipelineRuns(static_cast<const ComputeEncoderData *>(pass.pass)->cmd_head, name);
            else {
              // one dispatch, which the queue cuts in parts: its pipeline, the fewest parts it takes and its groups
              auto data = static_cast<const ComputePartsEncoderData *>(pass.pass);
              auto size = data->indirect ? WMTSize{data->indirect->ThreadGroupCountX, data->indirect->ThreadGroupCountY,
                                                   data->indirect->ThreadGroupCountZ}
                                         : data->size;
              uint64_t groups = size.width * size.height * size.depth;
              runs = str::format(name(reinterpret_cast<const wmtcmd_compute_setpso *>(data->cmd_head.next.ptr)->pso),
                                 '*', (groups + data->at_once - 1) / data->at_once, '*', groups, "*0");
            }
          }
          auto line = diag::Line("pass", profile_->id, internal_seq, pass.id, kind, pass.encoding, runs);
          line.pop_back();
          // the profile's clock is nanoseconds, the queries' the queue's frequency
          for (uint32_t i = 0; i < pass.count; i++) {
            auto time = pass.first == ~0u ? ~uint64_t(0) : clock[i + 1 == pass.count ? pass.last : pass.first + i];
            line += str::format('\t', time == ~uint64_t(0) ? time : Rescale(time, kGPUTimestampFrequency, timestamp_frequency_));
          }
          lines += line + '\n';
          if (!pass.event.empty())
            lines += diag::Line("event", profile_->id, internal_seq, pass.id, pass.event);
          // the attachments of a render or clear pass, as D3D11's profile has them, and how each is loaded and stored
          if (pass.type == EncoderType::Render || pass.type == EncoderType::Clear) {
            auto data = static_cast<const RenderEncoderData *>(pass.pass);
            auto target = [&](const char *binding, unsigned slot, WMT::Texture texture, unsigned level, unsigned slice,
                              WMTLoadAction load, WMTStoreAction store) {
              if (texture)
                lines += diag::Line("target", profile_->id, internal_seq, pass.id, binding, slot, texture.handle,
                                    texture.width(), texture.height(), uint64_t(texture.pixelFormat()), level, slice,
                                    texture.arrayLength(), uint32_t(load), uint32_t(store));
            };
            for (unsigned i = 0; i < data->colors.size(); i++) {
              auto &color = data->colors[i];
              target("color", i, color.attachment.texture(), color.level, color.slice, color.load_action,
                     color.store_action);
            }
            target("depth", 0, data->depth.attachment.texture(), data->depth.level, data->depth.slice,
                   data->depth.load_action, data->depth.store_action);
            target("stencil", 0, data->stencil.attachment.texture(), data->stencil.level, data->stencil.slice,
                   data->stencil.load_action, data->stencil.store_action);
          }
        }
        diag::Write(lines);
        buffer = {};
      }
      // samples and resolves in the order the lists had them: a query sampled again after a resolve is another value
      size_t read = 0;
      auto sample = [&](size_t until) {
        for (; read < until; read++)
          for (auto &[heap, query] : inflight.sampled[read].second)
            heap->timestamps[query] = clock[inflight.sampled[read].first];
      };
      for (auto &resolve : inflight.resolves) {
        sample(resolve.after);
        memcpy(resolve.to, &resolve.heap->timestamps[resolve.first], resolve.count * sizeof(uint64_t));
      }
      sample(inflight.sampled.size());
      uint32_t omitted[2] = {};
      if (status != WMTCommandBufferStatusError)
        for (auto &[buffer, words, scratch] : inflight.omitted)
          for (auto word : words)
            omitted[scratch] = std::max(omitted[scratch], word);
      if (omitted[0])
        WARN("Omitted indirect mesh draw (GS) because of too many object threadgroups (", omitted[0], ")");
      if (omitted[1]) {
        for (auto budget = device_->so_scratch_budget.load();
             omitted[1] > budget && !device_->so_scratch_budget.compare_exchange_weak(budget, omitted[1]);) {
        }
        ERR("Stream output from an indirect command needed ", omitted[1], " bytes of scratch, more than it had: the "
            "command was not run, and lists recorded from now on have that much");
      }
      if (status <= WMTCommandBufferStatusScheduled) {
        std::lock_guard lock(feedback_mutex_);
        unsettled_.emplace_back(inflight.cmdbuf, internal_seq);
      }
      for (auto &allocator : inflight.allocators)
        if (allocator)
          allocator->pending--;
      if (inflight.completed)
        inflight.completed();
      if (inflight.semaphore) {
        if (diag::profile)
          diag::LatencyReleased(inflight.semaphore);
        ReleaseSemaphore(inflight.semaphore, 1, nullptr);
      }

      inflight = {};
      // what feedback has come of the command buffers before, without waiting for more: this one's completion is not
      // held behind it. what is still to come is read at the next one, or by GetDeviceRemovedReason, which waits for
      // it. before the fences: a command buffer keeps what its passes used until it is settled, and an application
      // that sees its fence reached takes what it released before as given back (d3d12_copy_memory)
      if (Metal4 || EventWait())
        SettleFeedback(false);
      retired_.Reach(internal_seq);

      inflight_cmdbuf_count_.fetch_sub(1, std::memory_order_release);
      inflight_cmdbuf_count_.notify_one();

      internal_seq++;
    }
  };

  struct CommittingScope {
    MTLD3D12CommandQueueImpl *queue;
    std::lock_guard<mullion::mutex> lock;
    InflightCommandBuffer *inflight = nullptr;
    WMT::Reference<WMT::Object> pool;
    bool keep_open = false;

    explicit CommittingScope(MTLD3D12CommandQueueImpl *queue, bool reuse_batch = false) :
        queue(queue), lock(queue->mutex_commit_) {
      if (reuse_batch && queue->batch_inflight_) {
        inflight = std::exchange(queue->batch_inflight_, nullptr);
        pool = WMT::MakeAutoreleasePool();
      } else {
        if (queue->batch_inflight_)
          queue->EndBatchLocked();
        Start();
      }
    };

    // a slot is the scope's from here to its retirement: it is waited for and counted under the lock, so two
    // submitters never pass one free slot, and counted before the completion thread hears of it. `encoded` is a
    // command buffer of the queue's encoded already (Metal 3), which the slot then has
    void
    Start(WMT::Reference<MetalCommandBuffer> encoded = {}) {
      wait_while(queue->inflight_cmdbuf_count_, kCommandQueueSize, std::memory_order_acquire);
      queue->inflight_cmdbuf_count_.fetch_add(1, std::memory_order_relaxed);
      auto seq = queue->inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
      inflight = &queue->inflight_cmdbuf_pool_[seq % kCommandQueueSize];
      pool = WMT::MakeAutoreleasePool();
      if constexpr (Metal4) {
        const bool needs_alias_ordering = !encoded && queue->order_aliases_;
        inflight->cmdbuf = encoded ? std::move(encoded) : queue->NewCommandBuffer(seq);
        if (!inflight->cmdbuf)
          queue->device_->LoseDevice();
        else if (needs_alias_ordering)
          inflight->cmdbuf.orderAliases();
      } else {
        inflight->cmdbuf = encoded ? std::move(encoded) : queue->queue_.commandBuffer();
      }
      if (queue->BatchSubmit())
        queue->batch_opened_at_ = std::chrono::steady_clock::now();
      if (queue->profile_) {
        auto &buffer = queue->profile_->buffers[seq % kCommandQueueSize];
        queue->device_->GetMTLDevice().sampleTimestamps(buffer.cpu_begin, buffer.gpu_begin);
      }
    };

    WMT::Reference<MetalCommandBuffer>
    End() {
      auto ended = queue->EndCommandBufferLocked(std::exchange(inflight, nullptr));
      pool = nullptr;
      return ended;
    }

    // what follows sees memory the work so far reached through aliased addresses (a reserved buffer's tiles and a
    // resource placed over the same heap memory): Metal 4 begins the next encoder with a barrier of resource-alias
    // visibility, Metal 3 ends the command buffer and starts the next behind a GPU wait on an MTLSharedEvent it
    // signals; neither waits on the CPU (d3d12_sparse_remap, d3d12_alias_submissions)
    void
    OrderAliases() {
      queue->FlushPendingChainLocked(inflight);
      if constexpr (Metal4) {
        inflight->cmdbuf.orderAliases(AliasesInside());
        // and again at each command buffer after it, until a pass has taken it: one that ends first, or that is only a
        // queue's wait, has no encoder to begin with the barrier
        queue->order_aliases_ = true;
      } else {
        auto value = ++queue->alias_value_;
        inflight->cmdbuf.encodeSignalEvent(queue->alias_event_, value);
        End();
        Start();
        inflight->cmdbuf.encodeWaitForEvent(queue->alias_event_, value);
      }
    }

    // ends the command buffer and waits for it, past the fence a Wait before it names: what the work so far leaves
    // in memory is then there. false when the queue ended behind that Wait
    bool
    Settle() {
      auto ended = End();
      wait_while(queue->gate_->closed, true);
      if (ended.status() < WMTCommandBufferStatusCommitted)
        return false;
      ended.waitUntilCompleted();
      return true;
    }

    ~CommittingScope() {
      if (!inflight)
        return;
      if (keep_open) {
        queue->batch_inflight_ = std::exchange(inflight, nullptr);
        pool = nullptr;
        std::lock_guard<mullion::mutex> held_lock(queue->held_mutex_);
        queue->batch_open_ = true;
        queue->batch_deadline_ = queue->batch_opened_at_ + BatchMaxAge();
      } else {
        End();
      }
    }
  };

  CommittingScope
  StartCommitting(bool reuse_batch = false) {
    return CommittingScope(this, reuse_batch);
  }

  // a Metal 4 command buffer for the slot of sequence number `seq`, whose commit signals that number
  WMT::Reference<MetalCommandBuffer>
  NewCommandBuffer(uint64_t seq) {
    return WMT::Reference<MetalCommandBuffer>(MTL4CommandBuffer_new(
        queue_, fence_, completion_event_, seq, device_->GetGlobalResidencySet(),
        {kCustomBufferArgumentIndex0 + 1, D3D12_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT,
         D3D12_COMMONSHADER_SAMPLER_SLOT_COUNT}
    ));
  }

public:
  ULONG STDMETHODCALLTYPE
  Release() override {
    auto refs = --m_refCount;
    if (!refs) {
      // a queued Present can release the queue's last reference on the thread its destructor joins
      if (held_thread_id_ == GetCurrentThreadId())
        mullion::thread([this] { ReleasePrivate(); }).detach();
      else
        ReleasePrivate();
    }
    return refs;
  }

  MTLD3D12CommandQueueImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12CommandQueue, IMTLSwapChainFactory>(pDevice),
      inflight_cmdbuf_wait_thread_([this]() { this->CommandBufferWaitingThread(); }),
      watch_thread_([this] { Watch(); }) {
    std::lock_guard<mullion::mutex> lock(queues_mutex_);
    queues_.push_back(this);
  }

  ~MTLD3D12CommandQueueImpl() {
    {
      std::lock_guard<mullion::mutex> lock(queues_mutex_);
      std::erase(queues_, this);
    }
    if (held_thread_.joinable()) {
      {
        std::unique_lock<mullion::mutex> lock(held_mutex_);
        RequestFlushLocked();
        // the lists given before are committed, unless the queue waits for a fence
        held_changed_.wait(lock, [&] { return (held_.empty() && !batch_open_) || gate_->closed; });
        held_stop_ = true;
        held_changed_.notify_all();
        // a wait the queue will never see the end of
        gate_->Open(true);
      }
      held_thread_.join();
      for (auto &item : held_)
        if (item.pending_fence) {
          item.pending_fence->pending_signals.fetch_sub(1, std::memory_order_release);
          item.pending_fence = nullptr;
        }
    }
    // the held work's encoding has ended with it
    {
      std::lock_guard<mullion::mutex> lock(encode_mutex_);
      encode_stop_ = true;
      encode_changed_.notify_all();
    }
    for (auto &thread : encode_threads_)
      thread.join();
    std::lock_guard<mullion::mutex> lock(mutex_commit_);
    // the marker first: the completion thread reads it as soon as the sequence moves
    inflight_cmdbuf_stop_.store(inflight_cmdbuf_seq_.load());
    inflight_cmdbuf_seq_.fetch_add(1);
    inflight_cmdbuf_seq_.notify_one();
    inflight_cmdbuf_wait_thread_.join();
    {
      std::lock_guard<mullion::mutex> watch(watch_mutex_);
      watch_stop_ = true;
      watch_changed_.notify_all();
    }
    watch_thread_.join();
    if (record_totals_) {
      ReportGPURecords(record_totals_);
      device_->ReportPipelineTotals();
    }
    DumpHoistTrace();
  }

  HRESULT
  Initialize(const D3D12_COMMAND_QUEUE_DESC *pDesc) {
    if (diag::errors)
      record_totals_ = CreateGPURecordTotals();
    // TODO: validate and normalize
    desc_ = *pDesc;
    desc_.NodeMask = 1; // typically 1 GPU only

    auto metal_device = device_->GetMTLDevice();
    if constexpr (Metal4) {
      queue_ = metal_device.newMTL4CommandQueue();
      completion_event_ = metal_device.newSharedEvent();
      if (!completion_event_)
        return E_OUTOFMEMORY;
      timestamp_frequency_ = MTLDevice_queryTimestampFrequency(metal_device);
    } else {
      // the slots' command buffers, and those encoded ahead of them on the encoding threads
      queue_ = metal_device.newCommandQueue(kCommandQueueSize + kMaxEncodeThreads);
      alias_event_ = metal_device.newSharedEvent();
      if (!alias_event_)
        return E_OUTOFMEMORY;
      if (EventWait())
        for (auto &event : slot_events_)
          if (!(event = metal_device.newSharedEvent()))
            return E_OUTOFMEMORY;
    }
    if (!queue_)
      return FAIL(E_FAIL);
    if constexpr (!Metal4)
      queue_.addResidencySet(device_->GetGlobalResidencySet());
    gate_->device = device_;

    fence_ = metal_device.newFence();
    for (auto &fence : group_fences_)
      if (!(fence = metal_device.newFence()))
        return E_FAIL;
    // the work before the first present is frame 0, as Present numbers the work after it
    capture_.frame(metal_device, 0);
    if (profile_) {
      UINT64 cpu, gpu;
      GetClockCalibration(&gpu, &cpu);
      diag::Write(diag::Line("clock", diag::Nanoseconds(cpu), Rescale(gpu, kGPUTimestampFrequency, timestamp_frequency_)));
    }

    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12CommandQueue)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(IMTLSwapChainFactory)) {
      *ppvObject = ref_and_cast<IMTLSwapChainFactory>(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1))
      return E_NOINTERFACE;

    if (riid == __uuidof(ID3D11Device) || riid == __uuidof(ID3D11Device1) || riid == __uuidof(ID3D11Device2) ||
        riid == __uuidof(ID3D11Device3) || riid == __uuidof(ID3D11Device4) || riid == __uuidof(ID3D11Device5))
      return E_NOINTERFACE;

    if (riid == kD3D12CommandQueueDownlevelUUID)
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(ID3D12CommandQueue), riid)) {
      WARN("D3D12CommandQueue: Unknown interface query ", str::format(riid));
    }

    return MTLD3D12Pageable::QueryInterface(riid, ppvObject);
  }

  void STDMETHODCALLTYPE UpdateTileMappings(
      ID3D12Resource *resource, UINT region_count, const D3D12_TILED_RESOURCE_COORDINATE *region_start_coordinates,
      const D3D12_TILE_REGION_SIZE *region_sizes, ID3D12Heap *heap, UINT range_count,
      const D3D12_TILE_RANGE_FLAGS *range_flags, const UINT *heap_range_offsets, const UINT *range_tile_counts,
      D3D12_TILE_MAPPING_FLAGS flags
  ) {
    if (trace::On(trace::Resource)) {
      // where the regions start, and their sizes in tiles: up to 8 of them, every one with heavy
      std::string regions;
      for (UINT region = 0; region < region_count && (region < 8 || trace::Heavy(trace::Resource)); region++)
        regions += str::format(region ? ", " : " (", region_start_coordinates ? region_start_coordinates[region].X : 0u,
                               ",", region_start_coordinates ? region_start_coordinates[region].Y : 0u, ",",
                               region_start_coordinates ? region_start_coordinates[region].Z : 0u, " subresource ",
                               region_start_coordinates ? region_start_coordinates[region].Subresource : 0u, ": ",
                               region_sizes ? region_sizes[region].NumTiles : 0u, " tiles");
      std::string ranges;
      for (UINT range = 0; range < range_count && range < 8; range++)
        ranges += str::format(range ? ", " : " (", "flags ", range_flags ? uint32_t(range_flags[range]) : 0u,
                              " heap tile ", heap_range_offsets ? heap_range_offsets[range] : 0u, ": ",
                              range_tile_counts ? range_tile_counts[range] : 0u, " tiles");
      TRACE_IN(Resource, "queue ", this, ": UpdateTileMappings of ", resource, ", ", region_count, " regions",
               regions.empty() ? "" : regions + (region_count > 8 && !trace::Heavy(trace::Resource) ? ", ...)" : ")"),
               ", ", range_count, " ranges", ranges.empty() ? "" : ranges + (range_count > 8 ? ", ...)" : ")"),
               ", heap ", heap, ", flags ", uint32_t(flags));
    }
    if (trace::Heavy(trace::Resource))
      for (UINT range = 0; range < range_count; range++)
        TRACE_IN(Resource, "  range ", range, ": flags ", range_flags ? uint32_t(range_flags[range]) : 0u, ", heap tile ",
                 heap_range_offsets ? heap_range_offsets[range] : 0u, ", tiles ",
                 range_tile_counts ? range_tile_counts[range] : 0u);
    // D3D12's regions and heap ranges, walked tile by tile together, become Metal operations over runs of tiles along
    // x with consecutive heap tiles. Metal applies them in order, so a tile named twice keeps the last mapping
    Tiling tiling(resource);
    D3D12_TILED_RESOURCE_COORDINATE coordinate{};
    D3D12_TILE_REGION_SIZE size{region_start_coordinates ? 1 : tiling.total};
    D3D12_TILE_RANGE_FLAGS range_flag = D3D12_TILE_RANGE_FLAG_NONE;
    UINT range_size = ~0u, range_offset = 0;
    std::vector<WMTSparseTextureMapping> operations;
    auto &mapped = static_cast<MTLD3D12Resource *>(resource)->mapped_tiles;
    mapped.resize(tiling.texture ? tiling.total : 0);
    for (UINT region = 0, region_tile = 0, range = 0, range_tile = 0; region < region_count && range < range_count;) {
      if (!range_tile) {
        range_flag = range_flags ? range_flags[range] : D3D12_TILE_RANGE_FLAG_NONE;
        // no counts: one range covers the regions, and several are a tile each
        range_size = range_tile_counts ? range_tile_counts[range] : range_count == 1 ? ~0u : 1;
        range_offset = heap_range_offsets ? heap_range_offsets[range] : 0;
      }
      if (!region_tile) {
        coordinate = region_start_coordinates ? region_start_coordinates[region] : coordinate;
        size = region_sizes ? region_sizes[region] : size;
      }
      if (range_flag != D3D12_TILE_RANGE_FLAG_SKIP) {
        auto tile = tiling.index(coordinate, size, region_tile);
        auto op = tiling.place(tile);
        op.mode = range_flag == D3D12_TILE_RANGE_FLAG_NULL ? WMTSparseMappingModeUnmap : WMTSparseMappingModeMap;
        if (tiling.texture)
          mapped[tile] = op.mode == WMTSparseMappingModeMap;
        op.heap_tile = range_flag == D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE ? range_offset : range_offset + range_tile;
        auto *last = operations.empty() ? nullptr : &operations.back();
        if (last && last->mode == op.mode && last->level == op.level && last->slice == op.slice &&
            last->origin.y == op.origin.y && last->origin.z == op.origin.z &&
            last->origin.x + last->size.width == op.origin.x &&
            (op.mode == WMTSparseMappingModeUnmap || last->heap_tile + last->size.width == op.heap_tile))
          last->size.width++;
        else
          operations.push_back(op);
      }
      if (++range_tile == range_size)
        range++, range_tile = 0;
      if (++region_tile == size.NumTiles)
        region++, region_tile = 0;
    }
    // a texture with all its memory has nothing to map in Metal (MTLD3D12Resource::dense_tiles)
    if (operations.empty() || static_cast<MTLD3D12Resource *>(resource)->dense_tiles)
      return;
    std::function<void(WMT::MTL4CommandQueue)> settle = [](auto) {};
    if (operations.back().mode == WMTSparseMappingModeUnmap)
      settle = Settle(tiling, static_cast<MTLD3D12Resource *>(resource));
    Map([this, texture = tiling.texture, res = Com(static_cast<MTLD3D12Resource *>(resource)), settle = std::move(settle),
         heap = Com(static_cast<MTLD3D12Heap *>(heap)), operations = std::move(operations)](WMT::MTL4CommandQueue queue) {
      WMT::Object heap_handle = heap != nullptr ? heap->heap : WMT::Heap{};
      if (texture) {
        queue.updateMappings(res->texture->current()->texture(), true, heap_handle, operations);
        settle(queue);
        return;
      }
      // a buffer's tiles are its x
      std::vector<WMTSparseBufferMapping> ranges;
      for (auto &op : operations)
        ranges.push_back({op.mode, op.origin.x, op.size.width, op.heap_tile});
      queue.updateMappings(res->buffer->current()->buffer(), false, heap_handle, ranges);
      settle(queue);
      device_->UpdateSparseBufferMappings(res->buffer->current(), ranges);
    });
  };

  void STDMETHODCALLTYPE CopyTileMappings(
      ID3D12Resource *dst_resource, const D3D12_TILED_RESOURCE_COORDINATE *dst_region_start_coordinate,
      ID3D12Resource *src_resource, const D3D12_TILED_RESOURCE_COORDINATE *src_region_start_coordinate,
      const D3D12_TILE_REGION_SIZE *region_size, D3D12_TILE_MAPPING_FLAGS flags
  ) {
    TRACE_IN(Resource, "queue ", this, ": CopyTileMappings from ", src_resource, " to ", dst_resource, ", ",
             region_size ? region_size->NumTiles : 0u, " tiles, flags ", uint32_t(flags));
    Tiling source(src_resource), destination(dst_resource);
    if (source.texture != destination.texture) {
      ERR("CopyTileMappings: Metal copies mappings between buffers or between textures only");
      return;
    }
    std::vector<WMTSparseTextureMappingCopy> operations;
    auto src = static_cast<MTLD3D12Resource *>(src_resource), dst = static_cast<MTLD3D12Resource *>(dst_resource);
    src->mapped_tiles.resize(source.texture ? source.total : 0);
    dst->mapped_tiles.resize(source.texture ? destination.total : 0);
    const auto mapped = src->mapped_tiles;
    bool unmaps = false;
    for (UINT n = 0; n < region_size->NumTiles; n++) {
      auto from_tile = source.index(*src_region_start_coordinate, *region_size, n);
      auto to_tile = destination.index(*dst_region_start_coordinate, *region_size, n);
      auto from = source.place(from_tile), to = destination.place(to_tile);
      operations.push_back({from.origin, from.size, from.level, from.slice, to.origin, to.level, to.slice});
      if (source.texture)
        unmaps |= !(dst->mapped_tiles[to_tile] = mapped[from_tile]);
    }
    // regions of one resource may overlap, with the result of a copy through a temporary one. Metal copies the tiles
    // in order, so a copy to later tiles goes from its last tile back, as memmove does
    if (src_resource == dst_resource && region_size->NumTiles &&
        destination.index(*dst_region_start_coordinate, *region_size, 0) >
            source.index(*src_region_start_coordinate, *region_size, 0))
      std::reverse(operations.begin(), operations.end());
    // nor between textures of which either has all its memory: such a texture keeps its own
    if (src->dense_tiles || dst->dense_tiles)
      return;
    // a copy of a tile that is not mapped unmaps; which of a buffer's are is not kept here
    std::function<void(WMT::MTL4CommandQueue)> settle = [](auto) {};
    if (unmaps || !source.texture)
      settle = Settle(destination, dst);
    Map([this, texture = source.texture, src = Com(src), dst = Com(dst), settle = std::move(settle),
         operations = std::move(operations)](WMT::MTL4CommandQueue queue) {
      if (texture) {
        queue.copyMappings(src->texture->current()->texture(), dst->texture->current()->texture(), true, operations);
        settle(queue);
        return;
      }
      std::vector<WMTSparseBufferMappingCopy> ranges;
      for (auto &op : operations)
        ranges.push_back({op.origin.x, 1, op.destination_origin.x});
      queue.copyMappings(src->buffer->current()->buffer(), dst->buffer->current()->buffer(), false, ranges);
      settle(queue);
      device_->CopySparseBufferMappings(src->buffer->current(), dst->buffer->current(), ranges);
    });
  };

  // synchronously verifies whether a later list's deferred-hoist copy destinations are hazard-free ahead of an earlier
  // list's render pass (direct VB/IB/root CBV/SRV/hoisted ranges + live CBV/SRV descriptor-table overlap)
  static bool
  IsHoistSafeBeforePass(std::span<const DeferredHoistDstRange> dst_ranges, const RenderPassReadSummary &reads) {
    if (reads.opaque_buffer_reads || dst_ranges.empty())
      return false;
    std::vector<DeferredHoistExactCheck> exact_checks;
    for (const auto &dst : dst_ranges) {
      if (dst.dst_va_begin >= dst.dst_va_end)
        return false;
      if (BufferRangesOverlap(reads.buffer_ranges, dst.dst_va_begin, dst.dst_va_end))
        return false;
      if (!reads.used_cbv_table && !reads.used_srv_table)
        continue;
      if (!dst.usage)
        return false;
      const uint8_t live_usage = dst.usage.Load(std::memory_order_acquire);
      const bool need_cbv = reads.used_cbv_table && ((live_usage & MTLD3D12Resource::kEverHadCBV) != 0);
      const bool need_srv = reads.used_srv_table && ((live_usage & MTLD3D12Resource::kEverHadSRV) != 0);
      if (!need_cbv && !need_srv)
        continue;
      if ((need_cbv && reads.cbv_table_opaque) || (need_srv && reads.srv_table_opaque) || !dst.usage.IsLinearVA())
        return false;
      exact_checks.push_back({dst.dst_va_begin, dst.dst_va_end, need_cbv, need_srv});
    }
    if (!exact_checks.empty() && TableSlicesOverlapChecks(reads.table_slices, exact_checks))
      return false;
    return true;
  }

  void STDMETHODCALLTYPE
  ExecuteCommandLists(UINT Count, ID3D12CommandList *const *ppCommandLists) {
    device_->AgeTexturePool();
    for (UINT i = 0; i < Count; i++)
      if (static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[i])->encoder_count ==
          std::numeric_limits<size_t>::max()) {
        device_->LoseDevice(DXGI_ERROR_INVALID_CALL);
        return;
      }
    // capture live emulation bits synchronously at ExecuteCommandLists: any descriptor referenced by these lists
    // (including version 1.0, DESCRIPTORS_VOLATILE, and directly indexed heaps) must already have been written
    const unsigned live = device_->sampler_emulations.load(std::memory_order_acquire);
    const bool imported_aliases = device_->ImportedAliases();
    // what the lists recorded, which is theirs no longer: the application may record them again at once
    std::vector<EncoderData *> recorded(Count);
    std::vector<Com<MTLD3D12CommandAllocator>> allocators(Count);
    std::vector<std::shared_ptr<PsoPatchList>> patches;
    std::vector<ApprovedHoist> hoists;
    bool any_hoist = false;
    for (UINT i = 0; i < Count; i++) {
      auto list = static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[i]);
      recorded[i] = list->entry;
      if ((allocators[i] = list->recorded_on))
        allocators[i]->pending++;
      if (list->pso_patches && (list->pso_patches->left_out.load(std::memory_order_acquire) & live))
        patches.push_back(list->pso_patches);
      if (const auto &cand = list->deferred_hoist;
          cand && cand->render && (cand->blit || cand->pre_blit) && cand->pass_reads) {
        bool ok = !imported_aliases;
        std::vector<DeferredHoistExactCheck> exact_checks;
        for (const auto &check : cand->checks) {
          if (!ok)
            break;
          const uint8_t live_usage = check.usage.Load(std::memory_order_acquire);
          const uint8_t conflict = live_usage & check.required_absent;
          if (!conflict)
            continue;
          const bool need_cbv = (conflict & MTLD3D12Resource::kEverHadCBV) != 0;
          const bool need_srv = (conflict & MTLD3D12Resource::kEverHadSRV) != 0;
          if ((need_cbv && cand->pass_reads->cbv_table_opaque) || (need_srv && cand->pass_reads->srv_table_opaque) ||
              !check.usage.IsLinearVA() || check.dst_va_begin >= check.dst_va_end) {
            ok = false;
            break;
          }
          exact_checks.push_back({check.dst_va_begin, check.dst_va_end, need_cbv, need_srv});
        }
        if (ok && !exact_checks.empty() && TableSlicesOverlapChecks(cand->pass_reads->table_slices, exact_checks))
          ok = false;
        if (ok) {
          if (hoists.empty())
            hoists.resize(Count);
          hoists[i] = {cand->render, cand->blit, cand->pre_blit, cand->trailing_order_null, i};
          any_hoist = true;
          if (unlikely(trace::Heavy(trace::Pass)))
            device_->hoist_trace.exec_hoist_approved.fetch_add(1, std::memory_order_relaxed);
        } else if (unlikely(trace::Heavy(trace::Pass))) {
          device_->hoist_trace.exec_hoist_refused.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
    // synchronously verify multi-list hoist chains before returning so descriptor heaps are read at ExecuteCommandLists
    if (any_hoist && Count > 1 && !imported_aliases) {
      std::vector<const RenderEncoderData *> chain_renders(Count, nullptr);
      uint32_t chain_start = 0;
      auto e0 = Ends(recorded[0], hoists[0], false);
      EncoderData *prev_last = e0.second;
      if (prev_last && prev_last->type == EncoderType::Render)
        chain_renders[0] = static_cast<const RenderEncoderData *>(prev_last);
      for (UINT m = 1; m < Count; m++) {
        const bool has_hoist = hoists[m].HasBlit();
        auto em = Ends(recorded[m], hoists[m], has_hoist);
        if (em.second && em.second->type == EncoderType::Render)
          chain_renders[m] = static_cast<const RenderEncoderData *>(em.second);
        const bool can_link =
            prev_last && em.first && (!has_hoist || em.first == hoists[m].render) &&
            Continues(prev_last, em.first, 0, 0, hoists[m].pre_blit != nullptr);
        if (!can_link) {
          chain_start = m;
          prev_last = em.second;
          continue;
        }
        if (has_hoist) {
          auto *list_m = static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[m]);
          const auto &cand_m = list_m->deferred_hoist;
          uint32_t safe_from = m;
          if (cand_m && !cand_m->dst_ranges.empty()) {
            for (uint32_t j = m; j-- > chain_start;) {
              auto *list_j = static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[j]);
              const auto &reads_j = list_j->pass_read_summary;
              if (!reads_j || !chain_renders[j] || reads_j->render != chain_renders[j] ||
                  !IsHoistSafeBeforePass(cand_m->dst_ranges, *reads_j))
                break;
              safe_from = j;
            }
          }
          hoists[m].cross_list_safe_from = safe_from;
          if (safe_from > chain_start) {
            if (unlikely(trace::Heavy(trace::Pass)))
              device_->hoist_trace.exec_chain_hoist_refused.fetch_add(1, std::memory_order_relaxed);
            chain_start = m;
            prev_last = em.second;
            continue;
          }
        }
        if (em.first != em.second)
          chain_start = m;
        prev_last = em.second;
      }
    }
    CrossEclPlan cross_ecl{};
    auto hoist_for = [&](uint32_t i) -> ApprovedHoist { return i < hoists.size() ? hoists[i] : ApprovedHoist{}; };
    auto read_summary_for = [&](uint32_t i, const EncoderData *render) -> std::shared_ptr<RenderPassReadSummary> {
      auto *list_i = static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[i]);
      const auto &s = list_i->pass_read_summary;
      return (s && s->render == render && !s->opaque_buffer_reads) ? s : nullptr;
    };
    auto hoist_safe_for_chain = [&](uint32_t m, const std::vector<std::shared_ptr<RenderPassReadSummary>> &reads) {
      if (imported_aliases)
        return false;
      auto *list_m = static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[m]);
      const auto &cand_m = list_m->deferred_hoist;
      if (!cand_m || cand_m->dst_ranges.empty())
        return false;
      for (size_t k = reads.size(); k-- > 0;)
        if (!reads[k] || !IsHoistSafeBeforePass(cand_m->dst_ranges, *reads[k]))
          return false;
      return true;
    };
    Trace("ExecuteCommandLists of ", Count);
    FLIGHT_HEAVY(Sync, "queue %p: ExecuteCommandLists of %llu", this, uint64_t(Count));
    if (BatchContinuePass()) {
      std::lock_guard<mullion::mutex> chain_lock(submit_chain_mutex_);
      if (Count > 0) {
        bool joined_all_and_keepable = false;
        if (submit_chain_.Active()) {
          for (UINT m = 0; m < Count; m++) {
            const auto h = hoist_for(m);
            const bool has_hoist = h.HasBlit();
            auto em = Ends(recorded[m], h, has_hoist);
            const bool hoist_on_first = has_hoist && em.first == h.render;
            if (!em.first || !CanChainOnBatchPass(em.first) ||
                !CanContinueBatchDesc(submit_chain_.tail_desc, em.first, submit_chain_.scissors,
                                      submit_chain_.viewports, hoist_on_first && h.pre_blit != nullptr))
              break;
            if (hoist_on_first && !hoist_safe_for_chain(m, submit_chain_.reads)) {
              if (unlikely(trace::Heavy(trace::Pass)))
                device_->hoist_trace.exec_chain_hoist_refused.fetch_add(1, std::memory_order_relaxed);
              break;
            }
            if (m == 0) {
              cross_ecl.join_chain_id = submit_chain_.chain_id;
              cross_ecl.join_start_pos = uint32_t(submit_chain_.reads.size());
            }
            cross_ecl.join_count = m + 1;
            auto *r = static_cast<const RenderEncoderData *>(em.first);
            submit_chain_.reads.push_back(read_summary_for(m, em.first));
            submit_chain_.tail_desc = SnapshotBatchPass(r);
            submit_chain_.scissors += r->scissors;
            submit_chain_.viewports += r->viewports;
            if (em.first != em.second || !CanKeepBatchPass(em.first))
              break;
            if (m + 1 == Count)
              joined_all_and_keepable = true;
          }
          if (joined_all_and_keepable) {
            cross_ecl.tail_chain_id = submit_chain_.chain_id;
            cross_ecl.tail_head_list = 0;
            cross_ecl.tail_head_pos = cross_ecl.join_start_pos;
          } else {
            submit_chain_.Reset();
          }
        }
        if (!submit_chain_.Active()) {
          uint32_t new_head = UINT32_MAX;
          for (UINT m = cross_ecl.join_count; m < Count; m++) {
            const auto h = hoist_for(m);
            const bool has_hoist = h.HasBlit();
            if (submit_chain_.Active()) {
              auto em = Ends(recorded[m], h, has_hoist);
              const bool hoist_on_first = has_hoist && em.first == h.render;
              bool linked = em.first && CanChainOnBatchPass(em.first) &&
                            CanContinueBatchDesc(submit_chain_.tail_desc, em.first, submit_chain_.scissors,
                                                 submit_chain_.viewports, hoist_on_first && h.pre_blit != nullptr) &&
                            (!hoist_on_first || hoist_safe_for_chain(m, submit_chain_.reads));
              if (linked) {
                auto *r = static_cast<const RenderEncoderData *>(em.first);
                submit_chain_.reads.push_back(read_summary_for(m, em.first));
                submit_chain_.tail_desc = SnapshotBatchPass(r);
                submit_chain_.scissors += r->scissors;
                submit_chain_.viewports += r->viewports;
                if (em.first == em.second && CanKeepBatchPass(em.first))
                  continue;
              }
              submit_chain_.Reset();
              new_head = UINT32_MAX;
            }
            auto em = Ends(recorded[m], h, false);
            if (em.second && CanKeepBatchPass(em.second)) {
              auto *r = static_cast<const RenderEncoderData *>(em.second);
              new_head = m;
              submit_chain_.chain_id = ++next_chain_id_;
              submit_chain_.tail_desc = SnapshotBatchPass(r);
              submit_chain_.scissors = r->scissors;
              submit_chain_.viewports = r->viewports;
              submit_chain_.reads = {read_summary_for(m, em.second)};
            }
          }
          if (submit_chain_.Active()) {
            cross_ecl.tail_chain_id = submit_chain_.chain_id;
            cross_ecl.tail_head_list = new_head;
            cross_ecl.tail_head_pos = 0;
          }
        }
      }
      auto work = [this, recorded = std::move(recorded), allocators = std::move(allocators),
                   patches = std::move(patches), hoists = std::move(hoists), live, cross_ecl]() mutable {
        auto began = profile_ ? diag::Now() : 0;
        Commit(recorded, std::move(allocators), patches, live, hoists, cross_ecl);
        if (profile_)
          diag::Write(diag::Line("span", "execute", recorded.size(), GetCurrentThreadId(), began, diag::Now() - began));
      };
      // hold submit_chain_mutex_ across Hold() so chain order matches FIFO order in held_ under concurrent submitters
      Hold(work, true);
    } else {
      auto work = [this, recorded = std::move(recorded), allocators = std::move(allocators),
                   patches = std::move(patches), hoists = std::move(hoists), live, cross_ecl]() mutable {
        auto began = profile_ ? diag::Now() : 0;
        Commit(recorded, std::move(allocators), patches, live, hoists, cross_ecl);
        if (profile_)
          diag::Write(diag::Line("span", "execute", recorded.size(), GetCurrentThreadId(), began, diag::Now() - began));
      };
      // the queue's thread encodes the lists, so the application's thread goes on recording
      Hold(work, true);
    }
    Trace("ExecuteCommandLists returns");
  }

  static WMT::RenderPipelineState
  ResolveGraphicsPipeline(MTLD3D12GraphicsPipelineState *gpso, const PsoPatchEntry::GraphicsVariant &v) {
    gpso->WaitPipeline();
    bool strip = v.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP ||
                 v.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ||
                 v.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ ||
                 v.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
    bool passes_adjacency = gpso->adjacency &&
                            v.topology >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ &&
                            v.topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
    WMT::RenderPipelineState base;
    if (v.counting && gpso->threads_per_patch)
      base = gpso->tessellation_counting;
    else if (passes_adjacency || gpso->patches)
      base = gpso->TopologyPipeline(v.topology, v.counting);
    else if (gpso->geometry_shader && (strip || v.counting))
      base = gpso->GeometryPipeline(strip, v.counting);
    else
      base = gpso->pso;
    return gpso->RenderTargets(
        base, v.rtv_mask, v.dsv_planar_flags, v.statistics, v.occluded, v.coarse, v.dsv_format, v.color_formats
    );
  }

  // cold path: resolves fuller Metal pipelines outside the lock, then patches recorded SetPSO slots under
  // device_->pso_patch_lock so concurrent encoding on another queue or a profile walk cannot observe a torn swap
  void
  PatchCommandLists(const std::vector<std::shared_ptr<PsoPatchList>> &patches, unsigned live) {
    struct Candidate {
      size_t index;
      Com<MTLD3D12PipelineState, false> pso;
    };
    struct Resolved {
      size_t index;
      Com<MTLD3D12PipelineState, false> pso;
      obj_handle_t metal_pso = 0;
      uint64_t groups_at_once = 0;
    };
    std::vector<Candidate> todo;
    std::vector<Resolved> resolved;
    for (const auto &patch_list : patches) {
      if (!patch_list || !(patch_list->left_out.load(std::memory_order_acquire) & live))
        continue;
      todo.clear();
      {
        std::shared_lock<mullion::shared_mutex> lock(device_->pso_patch_lock);
        if (!(patch_list->left_out.load(std::memory_order_acquire) & live))
          continue;
        for (size_t i = 0; i < patch_list->entries.size(); i++) {
          auto &entry = patch_list->entries[i];
          if (entry.left_out & live)
            todo.push_back({i, entry.pso});
        }
      }
      if (todo.empty())
        continue;
      resolved.clear();
      resolved.reserve(todo.size());
      for (auto &item : todo) {
        auto &entry = patch_list->entries[item.index];
        MTLD3D12PipelineState *cur = item.pso.ptr();
        while (cur && (cur->left_out & (live | device_->sampler_emulations.load(std::memory_order_acquire))))
          cur = static_cast<MTLD3D12PipelineState *>(cur->Fuller(device_));
        if (!cur)
          continue;
        obj_handle_t metal = 0;
        uint64_t groups_at_once = 0;
        if (entry.is_compute) {
          auto *cpso = static_cast<MTLD3D12ComputePipelineState *>(cur);
          cpso->WaitPipeline();
          metal = cpso->pso;
          groups_at_once = cpso->groups_at_once;
        } else {
          auto *gpso = static_cast<MTLD3D12GraphicsPipelineState *>(cur);
          if (!gpso->failed)
            metal = ResolveGraphicsPipeline(gpso, entry.graphics);
        }
        if (!metal)
          continue;
        if (diag::profile && entry.pass)
          device_->NamePass(entry.pass, cur->name, metal);
        resolved.push_back({item.index, cur, metal, groups_at_once});
      }
      if (resolved.empty())
        continue;
      std::unique_lock<mullion::shared_mutex> lock(device_->pso_patch_lock);
      for (auto &item : resolved) {
        auto &entry = patch_list->entries[item.index];
        if (!(entry.left_out & ~item.pso->left_out))
          continue;
        *entry.pso_slot = item.metal_pso;
        if (entry.at_once_slot)
          *entry.at_once_slot = item.groups_at_once;
        patch_list->kept_pipelines.push_back(std::move(entry.pso));
        entry.pso = std::move(item.pso);
        entry.left_out = entry.pso->left_out;
      }
      unsigned remaining = 0;
      for (const auto &entry : patch_list->entries)
        remaining |= entry.left_out;
      patch_list->left_out.store(remaining, std::memory_order_release);
    }
  }

  void
  Commit(
      const std::vector<EncoderData *> &recorded, std::vector<Com<MTLD3D12CommandAllocator>> &&allocators = {},
      const std::vector<std::shared_ptr<PsoPatchList>> &patches = {}, unsigned live = 0,
      const std::vector<ApprovedHoist> &hoists = {}, const CrossEclPlan &cross_ecl = {}
  ) {
    if (!patches.empty())
      PatchCommandLists(patches, live);
    // "calling ExecuteCommandLists twice in succession ... guarantees that the first workload (A) finishes before the
    // second workload (B)": the call's first pass waits for all before it
    order_next_ = true;
    auto scope = StartCommitting(BatchSubmit());
    // the lists' allocators stay, and count the lists as pending, until the last command buffer of theirs completes
    struct Keeps {
      CommittingScope &scope;
      std::vector<Com<MTLD3D12CommandAllocator>> allocators;
      ~Keeps() {
        assert(scope.inflight);
        if (scope.inflight->allocators.empty()) {
          scope.inflight->allocators = std::move(allocators);
          return;
        }
        scope.inflight->allocators.reserve(scope.inflight->allocators.size() + allocators.size());
        for (auto &allocator : allocators)
          scope.inflight->allocators.push_back(std::move(allocator));
      }
    } keeps{scope, std::move(allocators)};
    if constexpr (Metal4)
      if (!scope.inflight->cmdbuf)
        return;
    WMT::Reference<WMT::Buffer> sparse_mappings;
    if (device_->HasSparseBuffers()) {
      // another queue's mappings change the table, and a Wait may be for them: it is read past the Wait's fence
      if (gate_->closed)
        gate_->closed.wait(true);
      sparse_mappings = device_->SparseBufferMappingsBuffer();
      if (!sparse_mappings && device_->HasSparseBuffers()) {
        device_->LoseDevice();
        return;
      }
      if ((scope.inflight->sparse_mappings && scope.inflight->sparse_mappings != sparse_mappings) ||
          (!pending_chain_.Empty() && pending_chain_.sparse_mappings != sparse_mappings)) {
        scope.End();
        scope.Start();
        if constexpr (Metal4)
          if (!scope.inflight->cmdbuf)
            return;
      }
    }
    static const bool isolate = !env::getEnvVar("MULLION_D3D12_ISOLATE").empty();
    MetalCommandBuffer cmdbuf = scope.inflight->cmdbuf;
    uint64_t queries = 0, submission_commands = 0;
    for (auto list : recorded)
      for (auto pass = list; pass; pass = pass->next) {
        submission_commands += Commands(pass);
        if (profile_)
          queries += !!pass->stamps;
      }
    // ends the command buffer and waits for it: what the work so far leaves in memory is then there
    auto settle = [&] {
      std::shared_ptr<GPURecordChecks> checks;
      if (record_totals_)
        checks = scope.inflight->records;
      scope.Settle();
      if (record_totals_)
        CompareGPURecords(checks, record_totals_);
      scope.Start();
      cmdbuf = scope.inflight->cmdbuf;
    };
    // whether the queue has run a build or a copy into the structure at the address
    auto built = [&](D3D12_GPU_VIRTUAL_ADDRESS address) {
      auto structure = device_->LookupAccelerationStructure(address);
      return structure && structure->built;
    };
    auto resolved = [&](const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &instances) {
      return std::ranges::all_of(instances, [&](auto &instance) {
        return !instance.AccelerationStructure || built(instance.AccelerationStructure);
      });
    };
    // how deep in the queue's own list the passes are
    unsigned own = 0;
    // each list's first and last passes, and whether its first goes on in the last of the list before (Continues):
    // not where something of the queue's is between passes
    std::vector<std::pair<EncoderData *, EncoderData *>> ends(recorded.size());
    std::vector<char> joins(recorded.size());
    // deferred-hoist blits collected onto the head of a merged render chain (`chain_blits[head]` runs ahead of
    // `ends[head].second`, while each joined list `m > head` with `hoist_to_chain[m]` skips its own blit)
    std::vector<char> hoist_to_chain(recorded.size());
    std::vector<std::vector<BlitEncoderData *>> chain_blits;
    auto hoist_for = [&](size_t i) -> ApprovedHoist { return i < hoists.size() ? hoists[i] : ApprovedHoist{}; };
    for (uint32_t i = 0; i < recorded.size(); i++)
      ends[i] = Ends(recorded[i], hoist_for(i));
    const bool can_use_pending_chain = BatchContinuePass() && !isolate && !record_totals_ && unresolved_.empty() &&
                                       !recorded.empty() && SUCCEEDED(device_->RemovedReason());
    size_t start_list = 0;
    EncoderData *first_list_resume = nullptr;
    bool first_list_skip_hoist = false;
    if (!pending_chain_.Empty()) {
      bool joined_pending = false;
      if (can_use_pending_chain && cross_ecl.join_count > 0 &&
          pending_chain_.chain_id == cross_ecl.join_chain_id &&
          pending_chain_.tail_pos + 1 == cross_ecl.join_start_pos &&
          pending_chain_.sparse_mappings.handle == sparse_mappings.handle) {
        uint32_t joined = 0;
        for (uint32_t k = 0; k < cross_ecl.join_count && k < recorded.size(); k++) {
          const auto h = hoist_for(k);
          const bool has_hoist = h.HasBlit();
          auto ek = Ends(recorded[k], h, has_hoist);
          const bool hoist_on_first = has_hoist && ek.first == h.render;
          if (!ek.first || !CanChainOnBatchPass(ek.first) ||
              !CanContinueBatchDesc(pending_chain_.tail_desc, ek.first, pending_chain_.scissors,
                                    pending_chain_.viewports, hoist_on_first && h.pre_blit != nullptr))
            break;
          auto *r = static_cast<RenderEncoderData *>(ek.first);
          pending_chain_.head_ordered = true;
          pending_chain_.tail_pos++;
          pending_chain_.scissors += r->scissors;
          pending_chain_.viewports += r->viewports;
          pending_chain_.tail_desc = SnapshotBatchPass(r);
          if (hoist_on_first) {
            if (h.pre_blit)
              pending_chain_.blits.push_back(h.pre_blit);
            if (h.blit)
              pending_chain_.blits.push_back(h.blit);
            if (unlikely(trace::Heavy(trace::Pass)))
              device_->hoist_trace.exec_chain_hoist_approved.fetch_add(1, std::memory_order_relaxed);
          }
          pending_chain_.entries.push_back(r);
          if (unlikely(trace::Heavy(trace::Pass)))
            device_->hoist_trace.continue_joined.fetch_add(1, std::memory_order_relaxed);
          joined++;
          if (ek.first != ek.second) {
            FlushPendingChainLocked(scope.inflight);
            first_list_resume = ek.first->next;
            first_list_skip_hoist = hoist_on_first;
            start_list = k;
            joined_pending = true;
            break;
          }
          if (!CanKeepBatchPass(r)) {
            FlushPendingChainLocked(scope.inflight);
            start_list = k + 1;
            joined_pending = true;
            break;
          }
        }
        if (!joined_pending && joined > 0) {
          start_list = joined;
          joined_pending = true;
          if (start_list < recorded.size())
            FlushPendingChainLocked(scope.inflight);
        }
      }
      if (!joined_pending)
        FlushPendingChainLocked(scope.inflight);
    }
    // the rectangles of the pass a list's last goes on in for remaining intra-call chains
    uint32_t scissors = 0;
    uint32_t viewports = 0;
    uint32_t chain_head = uint32_t(start_list);
    for (uint32_t i = uint32_t(start_list); i < recorded.size(); i++) {
      const auto h = hoist_for(i);
      if (i > start_list && !isolate && !record_totals_) {
        if (Continues(ends[i - 1].second, ends[i].first, scissors, viewports)) {
          joins[i] = true;
          if (unlikely(trace::Heavy(trace::Pass)))
            device_->hoist_trace.continue_joined.fetch_add(1, std::memory_order_relaxed);
        } else if (h.HasBlit() && h.cross_list_safe_from <= chain_head) {
          auto deferred_ends = Ends(recorded[i], h, true);
          if (deferred_ends.first == h.render &&
              Continues(ends[i - 1].second, deferred_ends.first, scissors, viewports, h.pre_blit != nullptr,
                        trace::Heavy(trace::Pass) ? &device_->hoist_trace : nullptr)) {
            joins[i] = true;
            hoist_to_chain[i] = true;
            ends[i] = deferred_ends;
            if (chain_blits.empty())
              chain_blits.resize(recorded.size());
            if (h.pre_blit)
              chain_blits[chain_head].push_back(h.pre_blit);
            if (h.blit)
              chain_blits[chain_head].push_back(h.blit);
            if (unlikely(trace::Heavy(trace::Pass))) {
              device_->hoist_trace.exec_chain_hoist_approved.fetch_add(1, std::memory_order_relaxed);
              device_->hoist_trace.continue_joined.fetch_add(1, std::memory_order_relaxed);
            }
          }
        } else if (unlikely(trace::Heavy(trace::Pass))) {
          Continues(ends[i - 1].second, ends[i].first, scissors, viewports, false, &device_->hoist_trace);
        }
      }
      if (i > start_list && (!joins[i] || ends[i].first != ends[i].second)) {
        scissors = viewports = 0;
        chain_head = i;
      } else if (i == start_list && (first_list_resume || ends[i].first != ends[i].second)) {
        scissors = viewports = 0;
        chain_head = i;
      }
      if (auto last = ends[i].second; last && last->type == EncoderType::Render)
        scissors += static_cast<RenderEncoderData *>(last)->scissors,
            viewports += static_cast<RenderEncoderData *>(last)->viewports;
    }
    const bool may_keep_batch_pass =
        can_use_pending_chain &&
        batch_lists_ + uint32_t(recorded.size()) < kBatchMaxLists &&
        batch_commands_ + submission_commands < kBatchMaxCommands &&
        std::chrono::steady_clock::now() - batch_opened_at_ < BatchMaxAge();
    OpenPass open;
    struct CloseOpenGuard {
      OpenPass &open;
      ~CloseOpenGuard() { CloseOpenPass(open); }
    } close_open_guard{open};
    // a list's passes, and those of the list the queue records on. `kept` goes on in the next list's first
    auto encode = [&](auto &encode, EncoderData *current, MTLD3D12CommandAllocator *allocator,
                      const EncoderData *kept = nullptr, std::span<EncoderData *const> joined = {},
                      ApprovedHoist hoist = {}, const EncoderData *chain_blits_target = nullptr,
                      std::span<BlitEncoderData *const> extra_blits = {}, bool skip_own_hoist_blit = false,
                      const EncoderData *stop_before = nullptr) -> void {
      auto records = record_totals_
                         ? static_cast<MTLD3D12CommandAllocatorImpl *>(allocator)->GPURecordsFor(current) : nullptr;
      // records commands on the queue's list, which is free once what it recorded before has run, as are that
      // recording's buffers, and encodes them here
      auto record = [&](auto &&commands) {
        if (own_list_) {
          // the queue's waits completed its last recording; the completion thread may not have compared it
          if (record_totals_)
            CompareGPURecords(own_checks_, record_totals_);
          if (HRESULT hr = own_allocator_->Reset(); FAILED(hr)) {
            ERR("CommandQueue: private allocator Reset failed: ", hr);
            return;
          }
          if (FAILED(own_list_->Reset(own_allocator_.ptr(), nullptr)))
            own_list_ = nullptr;
        }
        if (!own_allocator_ &&
            FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&own_allocator_))))
          return;
        if (!own_list_ && FAILED(device_->CreateCommandList(
                             0, D3D12_COMMAND_LIST_TYPE_DIRECT, own_allocator_.ptr(), nullptr, IID_PPV_ARGS(&own_list_)
                         ))) {
          return;
        }
        auto list = static_cast<MTLD3D12GraphicsCommandList *>(own_list_.ptr());
        list->leaves_for_later = false;
        own_buffers_.clear();
        bool recorded = commands(list);
        if (HRESULT hr = list->Close(); FAILED(hr)) {
          ERR("CommandQueue: private list Close failed: ", hr);
          return;
        }
        if (!recorded)
          return;
        own++;
        encode(encode, list->entry, static_cast<MTLD3D12CommandAllocator *>(own_allocator_.ptr()));
        if (record_totals_)
          own_checks_ = scope.inflight->records;
        own--;
      };
      const uint32_t *decided = nullptr;
      auto encode_one = [&](EncoderData *&pass, bool force_ordered) -> bool {
        // with MULLION_D3D12_ISOLATE set every pass is a command buffer that is waited for, and the trace names each:
        // the last one named is the one the GPU does not finish
        if (isolate) {
          settle();
          Trace("pass ", pass->id, " of kind ", uint32_t(pass->type), " starts");
        }
        // indirect dimensions and bindings are read only after their resolver has finished
        if (pass->type == EncoderType::ComputeParts && static_cast<ComputePartsEncoderData *>(pass)->indirect)
          settle();
        if (record_totals_ && pass->type != EncoderType::Render && pass->type != EncoderType::Compute)
          SnapshotGPURecords(records, pass, "unlabelled", scope.inflight->records);
        scope.inflight->encoders[size_t(pass->type)]++;
        WMTSampleBufferAttachmentInfo attachment{};
        typename ProfileBuffer::Pass *profiled = nullptr;
        auto &pool = device_->timestamp_samples;
        uint32_t profile_samples =
            BatchSubmit() && profile_ ? profile_->buffers[inflight_cmdbuf_seq_.load() % kCommandQueueSize].samples : 0;
        // a command buffer has one buffer of samples: when it is full the next begins
        if (pass->stamps && scope.inflight->samples &&
            scope.inflight->sampled.size() + profile_samples >= pool.limit) {
          scope.End();
          scope.Start();
          cmdbuf = scope.inflight->cmdbuf;
          if constexpr (Metal4)
            if (!cmdbuf)
              return false;
        }
        // acquire a timestamp sample buffer before profile_ records the pass; if the pool is exhausted, flush any
        // open batch on this queue (which may hold a Signal another queue's Wait needs before returning its buffer)
        // and on sibling queues before blocking
        if (pass->stamps && !scope.inflight->samples) {
          scope.inflight->samples = pool.Take(device_->GetMTLDevice(), false, Metal4);
          if (!scope.inflight->samples) {
            if (batch_lists_ > 0 || batch_has_signal_) {
              scope.End();
              scope.Start();
              cmdbuf = scope.inflight->cmdbuf;
              if constexpr (Metal4)
                if (!cmdbuf)
                  return false;
            }
            FlushBatchedCommandQueues(device_);
            scope.inflight->samples = pool.Take(device_->GetMTLDevice(), true, Metal4);
          }
        }
        // a pass in the open encoder is in its events
        std::string event;
        if (diag::events && !open.encoder.handle)
          scope.inflight->groups.Enter(cmdbuf, event = queue_events_ + (pass->event_path ? pass->event_path : ""));
        if (profile_ &&
            (pass->type == EncoderType::Clear || pass->type == EncoderType::Render ||
             pass->type == EncoderType::Blit || pass->type == EncoderType::Compute ||
             pass->type == EncoderType::ComputeParts ||
             pass->type == EncoderType::Resolve || pass->type == EncoderType::AccelerationStructure)) {
          auto &buffer = profile_->buffers[inflight_cmdbuf_seq_.load() % kCommandQueueSize];
          if (!scope.inflight->samples && buffer.passes.empty())
            scope.inflight->samples = pool.Take(device_->GetMTLDevice(), false, Metal4);
          auto count = pass->type == EncoderType::Render ? WMTRenderTimestampSamples : WMTTimestampSamplesPerStage;
          uint32_t first = ~0u;
          // queries keep their slots; extra profile passes stay unsampled instead of splitting a command buffer
          uint64_t reserved = std::min<uint64_t>(scope.inflight->sampled.size() + queries, pool.limit);
          if (scope.inflight->samples && !open.encoder.handle && buffer.samples + reserved <= pool.limit &&
              count <= pool.limit - buffer.samples - reserved) {
            buffer.samples += count;
            first = pool.limit - buffer.samples;
            attachment = {scope.inflight->samples, first, first + count - 1};
          }
          buffer.passes.push_back({pass, pass->id, pass->type, first, uint32_t(count),
                                   uint32_t(attachment.end_of_encoder_sample_index), diag::Now(), event});
          profiled = &buffer.passes.back();
        }
        if (pass->stamps) {
          if (profile_)
            queries--;
          if (!scope.inflight->samples) {
            ERR("EndQuery: Metal has no counter sample buffer for a timestamp");
          } else {
            // the profile's sample of the pass's end is the queries' too
            if (!attachment.sample_buffer)
              attachment = {scope.inflight->samples, ~0ull /* MTLCounterDontSample */, scope.inflight->sampled.size()};
            auto &[slot, taken] = scope.inflight->sampled.emplace_back();
            slot = attachment.end_of_encoder_sample_index;
            for (auto stamp = pass->stamps; stamp; stamp = stamp->next)
              taken.push_back({stamp->heap, stamp->query});
          }
        }
        // what a pass of Metal's waits for and updates, in the order the passes are submitted. one of none orders the
        // next where it is Ordered (a list's end, MTLD3D12GraphicsCommandList's Close)
        PassSync sync;
        switch (pass->type) {
        case EncoderType::Null:
        case EncoderType::Clear:
        case EncoderType::Render:
        case EncoderType::Blit:
        case EncoderType::Compute:
        case EncoderType::ComputeParts:
        case EncoderType::Resolve:
          if (force_ordered && !open.encoder.handle)
            order_next_ = true;
          // a pass that goes on in the open encoder is ordered as the one it goes on in
          sync = open.encoder.handle ? PassSync{} : NextSync(pass);
          break;
        default:
          break;
        }
        switch (pass->type) {
        case EncoderType::Null:
          break;
        case EncoderType::Clear:
        case EncoderType::Render:
        case EncoderType::Blit:
        case EncoderType::Compute:
        case EncoderType::ComputeParts:
        case EncoderType::Resolve:
          if (!EncodePass(cmdbuf, pass, attachment, sparse_mappings, *scope.inflight, records, sync, open,
                          pass == kept && unresolved_.empty(), joined))
            return false;
          // its encoder began with an aliasing barrier the queue carried (OrderAliases)
          order_aliases_ = false;
          break;
        case EncoderType::AccelerationStructure: {
          // which structures are built is the device's, and another queue's builds change it
          wait_while(gate_->closed, true);
          auto data = static_cast<AccelerationStructureEncoderData *>(pass);
          for (auto filled = data->filled; filled; filled = filled->next) {
            auto &structure = *filled->structure;
            structure.built = true;
            if (filled->kept)
              structure.inputs = filled->kept->shared_from_this();
            else if (filled->from)
              structure.inputs = filled->from->inputs;
            else
              structure.inputs = nullptr;
          }
          if (diag::trace_encoders)
            scope.inflight->physical[WMTMetal4AccelerationStructure]++;
          auto encoder = attachment.sample_buffer ? cmdbuf.accelerationStructureCommandEncoder(attachment)
                                                  : cmdbuf.accelerationStructureCommandEncoder();
          PassSync all;
          WaitAll([&](WMT::Fence fence) { all.waits[all.wait_count++] = fence; });
          encoder.waitForFences(all.waits, all.wait_count);
          encoder.encodeCommands(&data->cmd_head);
          if constexpr (!Metal4)
            encoder.updateFence(fence_);
          if constexpr (Metal4)
            encoder.endSegment();
          else
            encoder.endEncoding();
          break;
        }
        case EncoderType::Upscale: {
          // MetalFX after all the work before it, and the work after it after MetalFX: an encoder that waits for
          // the queue's fences updates the scaler's, which MetalFX waits for and updates, and one that waits for that
          // updates the queue's (as the D3D11 context's scaler boundaries)
          auto data = static_cast<UpscaleEncoderData *>(pass);
          WMT::Fence scaler_fence = data->temporal   ? data->temporal->fence()
                                    : data->spatial  ? data->spatial->fence()
                                    : data->denoised ? data->denoised->fence()
                                                     : data->interpolator->fence();
          if (diag::trace_encoders)
            scope.inflight->physical[WMTMetal4Blit] += 2;
          auto begin = cmdbuf.blitCommandEncoder();
          WaitAll([&](WMT::Fence fence) { begin.waitForFence(fence); });
          begin.updateFence(scaler_fence);
          begin.endEncoding();
          if (data->temporal) {
            cmdbuf.encodeTemporalScale(
                data->temporal->scaler(), data->color, data->output, data->depth, data->motion, data->exposure,
                data->reactive, scaler_fence, data->props
            );
          } else if (data->spatial) {
            cmdbuf.encodeSpatialScale(data->spatial->scaler(), data->color, data->output, scaler_fence);
          } else if (data->denoised) {
            auto args = data->denoise;
            args.fence = scaler_fence.handle;
            cmdbuf.encodeDenoisedScale(data->denoised->scaler(), args);
          } else {
            auto args = data->interpolate;
            args.fence = scaler_fence.handle;
            cmdbuf.encodeFrameInterpolation(data->interpolator->interpolator(), args);
          }
          auto end = cmdbuf.blitCommandEncoder();
          end.waitForFence(scaler_fence);
          end.updateFence(WMT::Fence(fence_));
          end.endEncoding();
          break;
        }
        case EncoderType::ResolveTimestamps: {
          auto data = static_cast<ResolveTimestampsData *>(pass);
          if (data->readback) {
            scope.inflight->resolves.push_back({data->heap, data->start, data->count, data->readback,
                                                static_cast<char *>(data->memory) + data->dst_offset,
                                                scope.inflight->sampled.size()});
            break;
          }
          // custom heaps may be read by later GPU work: the CPU writes them only after earlier work has completed
          Trace("waits for the timestamps of command buffer ", inflight_cmdbuf_seq_.load());
          if (scope.Settle())
            retired_.Expect(inflight_cmdbuf_seq_ - 1)->wait(false);
          WMTBufferInfo info{data->count * sizeof(uint64_t), WMTResourceStorageModeShared};
          auto staging = data->memory ? WMT::Reference<WMT::Buffer>{} : device_->GetMTLDevice().newBuffer(info);
          memcpy(data->memory ? static_cast<char *>(data->memory) + data->dst_offset : info.memory.ptr,
                 &data->heap->timestamps[data->start], data->count * sizeof(uint64_t));
          scope.Start();
          cmdbuf = scope.inflight->cmdbuf;
          if (data->memory)
            break;
          if (diag::trace_encoders)
            scope.inflight->physical[WMTMetal4Blit]++;
          auto encoder = cmdbuf.blitCommandEncoder();
          WaitAll([&](WMT::Fence fence) { encoder.waitForFence(fence); });
          encoder.copyFromBuffer(staging, 0, data->dst, data->dst_offset, data->count * sizeof(uint64_t));
          if constexpr (!Metal4)
            encoder.updateFence(fence_);
          if constexpr (Metal4)
            encoder.endSegment();
          else
            encoder.endEncoding();
          break;
        }
        case EncoderType::Settle:
          // an aliasing barrier once a reserved buffer exists, which orders nothing until one of its tiles was mapped
          // or two buffers over the application's memory were alive: Starfield's 300 a frame (#32) cost 36 ms of
          // command buffers on Metal 3 and 10 ms on Metal 4 with none
          if (device_->SparseTilesMapped() || device_->ImportedAliases()) {
            scope.OrderAliases();
            cmdbuf = scope.inflight->cmdbuf;
          }
          break;
        case EncoderType::Predicate: {
          // what its region's kernel decided is in memory once the command buffer with the kernel has completed
          auto data = static_cast<PredicateEncoderData *>(pass);
          if (std::exchange(decided, data->skips) != data->skips)
            settle();
          if (*data->skips)
            pass = data->end;
          break;
        }
        case EncoderType::Later: {
          auto data = static_cast<LaterEncoderData *>(pass);
          // GPU memory, read once the work so far has run
          auto read = [&](D3D12_GPU_VIRTUAL_ADDRESS address, uint64_t length) {
            uint64_t offset;
            auto allocation = device_->LookupBufferByVA(address, &offset);
            WMTBufferInfo info{length, WMTResourceStorageModeShared};
            auto staging = device_->GetMTLDevice().newBuffer(info);
            if (diag::trace_encoders)
              scope.inflight->physical[WMTMetal4Blit]++;
            auto encoder = cmdbuf.blitCommandEncoder();
            WaitAll([&](WMT::Fence fence) { encoder.waitForFence(fence); });
            if (allocation)
              encoder.copyFromBuffer(allocation->buffer(), offset, staging, 0, length);
            if constexpr (!Metal4)
              encoder.updateFence(fence_);
            if constexpr (Metal4)
              encoder.endSegment();
            else
              encoder.endEncoding();
            settle();
            auto bytes = static_cast<const char *>(info.memory.get());
            return std::vector<char>(bytes, bytes + length);
          };
          bool deserialize = data->command == LaterEncoderData::Copy &&
                             data->mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE;
          D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc = data->build;
          std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
          std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
          if (deserialize && !Deserialized(data->source, data->destination, read, desc, geometries, instances))
            break;
          // reading the serialized structure has waited already
          if (!deserialize)
            settle();
          // instances of structures that are not there yet are of none until they are
          bool waits = deserialize && !resolved(instances);
          auto placed = instances;
          for (auto &instance : placed)
            if (!built(instance.AccelerationStructure))
              instance.AccelerationStructure = 0;
          record([&](MTLD3D12GraphicsCommandList *list) {
            if (deserialize && !Place(desc, placed))
              return false;
            if (deserialize || data->command == LaterEncoderData::Build)
              list->BuildRaytracingAccelerationStructure(&desc, data->information_count, data->information);
            else if (data->command == LaterEncoderData::Copy)
              list->CopyRaytracingAccelerationStructure(data->destination, data->source, data->mode);
            else
              list->EmitRaytracingAccelerationStructurePostbuildInfo(data->information, data->source_count, data->sources);
            return true;
          });
          if (auto structure = waits ? device_->LookupAccelerationStructure(data->destination) : nullptr)
            unresolved_.push_back({data->destination, structure, structure->inputs, desc.Inputs, std::move(instances)});
          break;
        }
        }
        if (profiled) {
          profiled->encoding = diag::Now() - profiled->encoding;
          // Metal 4 may start the pass with the sample the pass before it ended with
          if (profiled->first != ~0u)
            profiled->first = uint32_t(attachment.start_of_encoder_sample_index);
        }
        return true;
      };
      while (current && current != stop_before) {
        if (current == hoist.blit || current == hoist.trailing_order_null ||
            (skip_own_hoist_blit && current == hoist.pre_blit)) {
          current = current->next;
          continue;
        }
        BlitEncoderData *own_blit =
            (current == hoist.render && hoist.blit && !skip_own_hoist_blit) ? hoist.blit : nullptr;
        const bool emit_extra = current == chain_blits_target && !extra_blits.empty();
        if (own_blit || emit_extra) {
          if (own_blit) {
            EncoderData *blit = own_blit;
            if (!encode_one(blit, false))
              return;
          }
          if (emit_extra) {
            for (BlitEncoderData *extra : extra_blits) {
              EncoderData *blit = extra;
              if (!encode_one(blit, false))
                return;
            }
          }
          if (!encode_one(current, true))
            return;
        } else if (!encode_one(current, false)) {
          return;
        }
        current = current->next;
        // what an application's pass has filled may be what a deserialized top-level structure waited for
        for (size_t i = 0; !own && i < unresolved_.size();) {
          auto &waiting = unresolved_[i];
          bool there = device_->LookupAccelerationStructure(waiting.destination) == waiting.structure &&
                       waiting.structure->inputs == waiting.inputs;
          if (there && !resolved(waiting.instances)) {
            i++;
            continue;
          }
          auto ready = std::move(waiting);
          unresolved_.erase(unresolved_.begin() + i);
          if (!there)
            continue;
          settle();
          record([&](MTLD3D12GraphicsCommandList *list) {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc{ready.destination, ready.described};
            if (!Place(desc, ready.instances))
              return false;
            list->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);
            return true;
          });
        }
      }
    };
    // lists whose every pass encodes on any thread, as many as follow each other: their passes, and what they cost.
    // not with what keeps state of a slot's own (profiles, GPU records, encoder counts)
    std::vector<std::pair<EncoderData *, uint64_t>> passes;
    // which of them goes on in the next list's first, and the passes that go on in a list's last
    std::vector<char> kept;
    std::vector<char> force_ordered;
    std::vector<EncoderData *> chain;
    bool parallel = EncodeThreads() > 1 && !profile_ && !record_totals_ && !isolate &&
                    !diag::trace_encoders;
    const size_t defer_head = cross_ecl.tail_head_list;
    bool will_defer_tail = false;
    if (may_keep_batch_pass && pending_chain_.Empty() && cross_ecl.tail_chain_id != 0 &&
        defer_head >= start_list && defer_head < recorded.size() && !joins[defer_head] &&
        !(defer_head == start_list && first_list_resume != nullptr) &&
        ends[defer_head].second && CanKeepBatchPass(ends[defer_head].second)) {
      bool tail_ok =
          ends[defer_head].first == ends[defer_head].second || !(parallel && submission_commands >= kParallelCommands);
      for (size_t k = defer_head + 1; tail_ok && k < recorded.size(); k++)
        tail_ok = joins[k] && ends[k].first == ends[k].second && CanChainOnBatchPass(ends[k].first) &&
                  CanKeepBatchPass(ends[k].second);
      will_defer_tail = tail_ok;
    }
    const size_t encode_limit = will_defer_tail ? defer_head : recorded.size();
    for (size_t i = start_list; i < encode_limit;) {
      size_t j = i;
      uint64_t commands = 0;
      passes.clear();
      kept.clear();
      force_ordered.clear();
      size_t chain_start_j = i;
      size_t chain_start_passes = 0;
      uint64_t chain_start_commands = 0;
      const bool allow_parallel = parallel && unresolved_.empty() && !(i == start_list && first_list_resume != nullptr);
      for (; allow_parallel && j < encode_limit; j++) {
        if (!joins[j]) {
          chain_start_j = j;
          chain_start_passes = passes.size();
          chain_start_commands = commands;
        }
        const auto hoist = hoist_for(j);
        const std::span<BlitEncoderData *const> extra_blits =
            j < chain_blits.size() ? std::span<BlitEncoderData *const>(chain_blits[j])
                                   : std::span<BlitEncoderData *const>{};
        auto push_pass = [&](EncoderData *pass, bool ordered) {
          if (!Parallel(pass))
            return false;
          commands += passes.emplace_back(pass, Commands(pass)).second;
          kept.push_back(j + 1 < encode_limit && joins[j + 1] && pass == ends[j].second);
          force_ordered.push_back(ordered);
          return true;
        };
        bool ok = true;
        for (auto pass = recorded[j]; pass; pass = pass->next) {
          if (pass == hoist.blit || pass == hoist.trailing_order_null ||
              (hoist_to_chain[j] && pass == hoist.pre_blit))
            continue;
          BlitEncoderData *own_blit =
              (pass == hoist.render && hoist.blit && !hoist_to_chain[j]) ? hoist.blit : nullptr;
          const bool emit_extra = pass == ends[j].second && !extra_blits.empty();
          if (own_blit || emit_extra) {
            if (own_blit && !push_pass(own_blit, false)) {
              ok = false;
              break;
            }
            if (emit_extra) {
              for (BlitEncoderData *extra : extra_blits) {
                if (!push_pass(extra, false)) {
                  ok = false;
                  break;
                }
              }
              if (!ok)
                break;
            }
            if (!push_pass(pass, true)) {
              ok = false;
              break;
            }
          } else if (!push_pass(pass, false)) {
            ok = false;
            break;
          }
        }
        if (!ok) {
          // roll back the whole chain so pre-hoisted chain_blits are never split across parallel and serial runs
          passes.resize(chain_start_passes);
          kept.resize(chain_start_passes);
          force_ordered.resize(chain_start_passes);
          commands = chain_start_commands;
          j = chain_start_j;
          break;
        }
      }
      // the run's last render pass has no list after it here
      if (auto last = std::ranges::find(passes.rbegin(), passes.rend(), EncoderType::Render,
                                        [](auto &pass) { return pass.first->type; });
          last != passes.rend())
        kept[passes.rend() - last - 1] = false;
      if (commands >= kParallelCommands && passes.size() > 1) {
        CloseOpenPass(open);
        if (!EncodeParallel(scope, passes, kept, force_ordered, commands, sparse_mappings))
          return;
        cmdbuf = scope.inflight->cmdbuf;
        i = j;
        continue;
      }
      // one thread encodes the lists of a run in order, and without encoding threads all of them. a list's last pass
      // goes on in the first of each list after it that joins, while that first is also its list's last
      j = parallel ? std::max(j, i + 1) : encode_limit;
      while (j < encode_limit && joins[j])
        j++;
      for (; i < j; i++) {
        chain.clear();
        for (auto k = i + 1; k < j && joins[k] && (k == i + 1 || ends[k - 1].first == ends[k - 1].second); k++)
          chain.push_back(ends[k].first);
        const EncoderData *kept_pass = !chain.empty() ? ends[i].second : nullptr;
        const std::span<BlitEncoderData *const> extra_blits =
            i < chain_blits.size() ? std::span<BlitEncoderData *const>(chain_blits[i])
                                   : std::span<BlitEncoderData *const>{};
        EncoderData *entry_pass = (i == start_list && first_list_resume) ? first_list_resume : recorded[i];
        const bool skip_hoist =
            (i == start_list && first_list_resume) ? first_list_skip_hoist : (hoist_to_chain[i] != 0);
        encode(encode, entry_pass, keeps.allocators[i].ptr(), kept_pass, chain, hoist_for(i), ends[i].second,
               extra_blits, skip_hoist);
      }
    }
    CloseOpenPass(open);
    if (will_defer_tail) {
      const bool head_has_prefix = ends[defer_head].first != ends[defer_head].second;
      if (head_has_prefix) {
        // encode passes before the deferred head (including any pre_blit on the head) in their natural order
        encode(encode, recorded[defer_head], keeps.allocators[defer_head].ptr(), nullptr, {}, hoist_for(defer_head),
               nullptr, {}, false, ends[defer_head].second);
        CloseOpenPass(open);
      }
      if (unresolved_.empty() && scope.inflight && scope.inflight->cmdbuf && SUCCEEDED(device_->RemovedReason())) {
        auto *head_render = static_cast<RenderEncoderData *>(ends[defer_head].second);
        const auto head_hoist = hoist_for(defer_head);
        pending_chain_.chain_id = cross_ecl.tail_chain_id;
        pending_chain_.head_pos = cross_ecl.tail_head_pos;
        pending_chain_.tail_pos = cross_ecl.tail_head_pos + uint32_t(recorded.size() - 1 - defer_head);
        pending_chain_.head_ordered = std::exchange(order_next_, false);
        pending_chain_.sparse_mappings = sparse_mappings;
        pending_chain_.head_event =
            diag::events ? queue_events_ + (head_render->event_path ? head_render->event_path : "") : std::string();
        if (head_hoist.blit && head_hoist.render == head_render)
          pending_chain_.blits.push_back(head_hoist.blit);
        if (defer_head < chain_blits.size())
          for (BlitEncoderData *extra : chain_blits[defer_head])
            pending_chain_.blits.push_back(extra);
        pending_chain_.entries.push_back(head_render);
        pending_chain_.scissors = head_render->scissors;
        pending_chain_.viewports = head_render->viewports;
        for (size_t k = defer_head + 1; k < recorded.size(); k++) {
          auto *rk = static_cast<RenderEncoderData *>(ends[k].first);
          pending_chain_.entries.push_back(rk);
          pending_chain_.scissors += rk->scissors;
          pending_chain_.viewports += rk->viewports;
        }
        pending_chain_.tail_desc = SnapshotBatchPass(pending_chain_.entries.back());
      } else {
        for (size_t k = defer_head; k < recorded.size(); k++) {
          chain.clear();
          for (auto m = k + 1;
               m < recorded.size() && joins[m] && (m == k + 1 || ends[m - 1].first == ends[m - 1].second); m++)
            chain.push_back(ends[m].first);
          const EncoderData *kept_pass = !chain.empty() ? ends[k].second : nullptr;
          const std::span<BlitEncoderData *const> extra_blits =
              k < chain_blits.size() ? std::span<BlitEncoderData *const>(chain_blits[k])
                                     : std::span<BlitEncoderData *const>{};
          EncoderData *entry_pass = (k == defer_head && head_has_prefix) ? ends[defer_head].second : recorded[k];
          encode(encode, entry_pass, keeps.allocators[k].ptr(), kept_pass, chain, hoist_for(k), ends[k].second,
                 extra_blits, hoist_to_chain[k] != 0);
        }
        CloseOpenPass(open);
      }
    }
    if (BatchSubmit() && scope.inflight && scope.inflight->cmdbuf && SUCCEEDED(device_->RemovedReason())) {
      batch_lists_ += uint32_t(std::max<size_t>(recorded.size(), 1));
      batch_commands_ += submission_commands;
      if (batch_lists_ < kBatchMaxLists && batch_commands_ < kBatchMaxCommands &&
          std::chrono::steady_clock::now() - batch_opened_at_ < BatchMaxAge())
        scope.keep_open = true;
    }
  };

  // encodes a pass of draws, copies, dispatches or a resolve into `cmdbuf`: it needs nothing of the queue's but its
  // fences (`sync`), so the encoding threads run it too (EncodeParallel). `attachment` is the caller's: a Metal 4 pass
  // may start with the sample the pass before it ended with, which the bridge writes into it. false when the device
  // is lost
  bool
  EncodePass(
      MetalCommandBuffer cmdbuf, EncoderData *current, WMTSampleBufferAttachmentInfo &attachment,
      WMT::Buffer sparse_mappings, InflightCommandBuffer &inflight, const GPUListRecords *records, const PassSync &sync,
      OpenPass &open, bool keep, std::span<EncoderData *const> joined = {}
  ) {
    auto wait = [&](auto &encoder) { encoder.waitForFences(sync.waits, sync.wait_count); };
    // a Metal 4 pass of compute or blit work with no fence of its own is a segment of the buffer's one compute
    // encoder (NextSync), and so is a render pass's work before it
    auto end = [&](auto &encoder) {
      if constexpr (Metal4)
        if (!sync.update.handle || current->type == EncoderType::Render || current->type == EncoderType::Clear)
          return encoder.endSegment();
      if (sync.update.handle)
        encoder.updateFence(sync.update);
      encoder.endEncoding();
    };
    switch (current->type) {
    case EncoderType::Clear:
    case EncoderType::Render: {
      auto data = static_cast<RenderEncoderData *>(current);
      // a pass the next goes on in (`keep`, Continues) leaves its encoder open, which then ends with the next's draws
      // and updates the first pass's fence
      auto draw = [&](auto &encoder) {
        {
          std::shared_lock<mullion::shared_mutex> patch_lock(device_->pso_patch_lock);
          encoder.encodeCommands(&data->cmd_head);
        }
        open.scissors += data->scissors, open.viewports += data->viewports;
        if (keep)
          return;
        if (open.update.handle)
          encoder.updateFence(open.update, WMTRenderStageFragment);
        encoder.endEncoding();
        open = {};
      };
      if (open.encoder.handle) {
        draw(open.encoder);
        break;
      }
      WMTRenderPassInfo render_pass_info;
      WMT::InitializeRenderPassInfo(render_pass_info);
      {
        for (unsigned i = 0; i < std::size(render_pass_info.colors); i++) {
          auto &color_data = data->colors[i];
          if (!color_data.attachment)
            continue;
          auto &color_info = render_pass_info.colors[i];
          color_info.texture = color_data.attachment.texture();
          color_info.load_action = color_data.load_action;
          color_info.store_action = color_data.store_action;
          if (memoryless_report::Enabled())
            memoryless_report::Observe(color_data.attachment.texture(), color_data.load_action, color_data.store_action);
          color_info.level = color_data.level;
          color_info.slice = color_data.slice;
          color_info.depth_plane = color_data.depth_plane;
          color_info.clear_color = color_data.clear_color;
          color_info.resolve_texture = color_data.resolve_attachment.texture();
          color_info.resolve_level = color_data.resolve_level;
          color_info.resolve_slice = color_data.resolve_slice;
          color_info.resolve_depth_plane = color_data.resolve_depth_plane;
        }
        if (data->depth.attachment) {
          auto &depth_info = render_pass_info.depth;
          auto &depth_data = data->depth;
          depth_info.texture = depth_data.attachment.texture();
          depth_info.load_action = depth_data.load_action;
          depth_info.store_action = depth_data.store_action;
          if (memoryless_report::Enabled())
            memoryless_report::Observe(depth_data.attachment.texture(), depth_data.load_action, depth_data.store_action);
          depth_info.level = depth_data.level;
          depth_info.slice = depth_data.slice;
          depth_info.depth_plane = depth_data.depth_plane;
          depth_info.clear_depth = depth_data.clear_depth;
        }
        if (data->stencil.attachment) {
          auto &stencil_info = render_pass_info.stencil;
          auto &stencil_data = data->stencil;
          stencil_info.texture = stencil_data.attachment.texture();
          stencil_info.load_action = stencil_data.load_action;
          stencil_info.store_action = stencil_data.store_action;
          stencil_info.level = stencil_data.level;
          stencil_info.slice = stencil_data.slice;
          stencil_info.depth_plane = stencil_data.depth_plane;
          stencil_info.clear_stencil = stencil_data.clear_stencil;
        }
        render_pass_info.default_raster_sample_count = data->default_raster_sample_count;
        render_pass_info.programmed_samples = data->programmed_samples;
        std::ranges::copy(data->sample_positions, render_pass_info.sample_positions);
        render_pass_info.render_target_array_length = data->render_target_array_length;
        render_pass_info.render_target_width = data->render_target_width;
        render_pass_info.render_target_height = data->render_target_height;
        render_pass_info.visibility_buffer = data->visibility_buffer;
        // a slot is zero until the one pass that counts in it does (VisibilitySlot)
        render_pass_info.visibility_accumulate = true;
      }
      if (fusion_report::Enabled())
        fusion_report::Observe(render_pass_info);
      // its work before it, and that of the passes that go on in it
      auto befores = [&](auto &&each) {
        each(data);
        for (auto pass : joined)
          each(static_cast<RenderEncoderData *>(pass));
      };
      bool before_any = false, omitted_any = false;
      befores([&](auto pass) { before_any |= !!pass->before_head.next.get(), omitted_any |= !!pass->omitted; });
      if (before_any) {
        if (diag::trace_encoders)
          inflight.physical[WMTMetal4Compute]++;
        auto before = cmdbuf.computeCommandEncoder(true);
        wait(before);
        // a kernel before the pass reads the pass's resources as its draws do
        if (sparse_mappings) {
          inflight.sparse_mappings = sparse_mappings;
          wmtcmd_compute_setbuffer binding{};
          binding.type = WMTComputeCommandSetBuffer;
          binding.buffer = sparse_mappings;
          binding.index = kSparseBufferArgumentIndex;
          before.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&binding));
        }
        befores([&](auto pass) {
          if (pass->before_head.next.get())
            before.encodeCommands(&pass->before_head);
        });
        end(before);
        if (omitted_any) {
          size_t count = 0;
          befores([&](auto pass) {
            for (auto omitted = pass->omitted; omitted; omitted = omitted->next)
              count += omitted->words;
          });
          WMTBufferInfo info{count * sizeof(uint32_t), WMTResourceStorageModeShared};
          auto buffer = device_->GetMTLDevice().newBuffer(info);
          if (!buffer) {
            device_->LoseDevice();
            return false;
          }
          // a replay may overwrite the resolver's words before the completion thread runs
          if (diag::trace_encoders)
            inflight.physical[WMTMetal4Blit]++;
          auto copy = cmdbuf.blitCommandEncoder();
          if constexpr (!Metal4)
            if (sync.update.handle)
              copy.waitForFence(sync.update);
          size_t offset = 0;
          befores([&](auto pass) {
            for (auto omitted = pass->omitted; omitted; omitted = omitted->next) {
              copy.copyFromBuffer(omitted->buffer, omitted->offset, buffer, offset * sizeof(uint32_t), omitted->words * sizeof(uint32_t));
              inflight.omitted.emplace_back(
                  buffer, std::span(static_cast<const uint32_t *>(info.memory.get()) + offset, omitted->words),
                  omitted->scratch
              );
              offset += omitted->words;
            }
          });
          end(copy);
        }
      }
      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Render]++;
      auto encoder = attachment.sample_buffer ? cmdbuf.renderCommandEncoder(render_pass_info, attachment)
                                              : cmdbuf.renderCommandEncoder(render_pass_info);
      if ((record_totals_ || trace::Heavy(trace::Pass)) && current->type == EncoderType::Render) {
        auto label = "render " + device_->PassName(current, !profile_);
        if (trace::Heavy(trace::Pass))
          TRACE_IN(Pass, "queue ", this, ": ", label);
        if (record_totals_) {
          SnapshotGPURecords(records, current, label, inflight.records);
          for (auto most = data->most; most; most = most->next)
            inflight.most.emplace_back(label, most);
        }
        encoder.setLabel(WMT::String::string(label.c_str(), WMTUTF8StringEncoding));
      }
      if (current->type == EncoderType::Clear)
        encoder.setLabel(WMT::String::string("ClearPass", WMTUTF8StringEncoding));
      // the object and mesh stages read what earlier passes wrote as the vertex stage does. a pass that draws to what
      // one of its group drew to waits for that one's pixels before its own. the waits go to Metal in one call
      std::array<wmtcmd_render_fence_op, std::tuple_size_v<decltype(sync.waits)> + 1 +
                                             std::tuple_size_v<decltype(sync.pixels)>>
          waits;
      unsigned waited = 0;
      auto wait_for = [&](WMT::Fence fence, WMTRenderStages stages) {
        auto &op = waits[waited] = {WMTRenderCommandWaitForFence, {}, {}, fence.handle, stages};
        if (waited++)
          waits[waited - 2].next.set(&op);
      };
      for (unsigned i = 0; i < sync.wait_count; i++)
        wait_for(sync.waits[i], WMTRenderStagePreRaster);
      if (before_any && sync.update.handle)
        wait_for(sync.update, WMTRenderStagePreRaster);
      for (unsigned i = 0; i < sync.pixel_count; i++)
        wait_for(sync.pixels[i], WMTRenderStageFragment);
      if (waited)
        encoder.encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(waits.data()));
      if (sparse_mappings) {
        inflight.sparse_mappings = sparse_mappings;
        encoder.setVertexBuffer(sparse_mappings, 0, kSparseBufferArgumentIndex);
        encoder.setFragmentBuffer(sparse_mappings, 0, kSparseBufferArgumentIndex);
        encoder.setObjectBuffer(sparse_mappings, 0, kSparseBufferArgumentIndex);
        encoder.setMeshBuffer(sparse_mappings, 0, kSparseBufferArgumentIndex);
      }
      open.update = sync.update;
      if (keep)
        open.encoder = encoder;
      draw(encoder);
      break;
    }
    case EncoderType::Blit: {
      auto data = static_cast<BlitEncoderData *>(current);
      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Blit]++;
      auto encoder = attachment.sample_buffer ? cmdbuf.blitCommandEncoderWithSampleBuffers(&attachment, 1)
                                              : cmdbuf.blitCommandEncoder();
      wait(encoder);
      encoder.encodeCommands(&data->cmd_head);
      end(encoder);
      break;
    }
    case EncoderType::Compute: {
      auto data = static_cast<ComputeEncoderData *>(current);
      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Compute]++;
      bool concurrent = DispatchesOverlap(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
      auto encoder = attachment.sample_buffer ? cmdbuf.computeCommandEncoder(attachment, concurrent)
                                              : cmdbuf.computeCommandEncoder(concurrent);
      if (record_totals_ || trace::Heavy(trace::Pass)) {
        auto label = "compute " + device_->PassName(current, !profile_);
        if (trace::Heavy(trace::Pass))
          TRACE_IN(Pass, "queue ", this, ": ", label);
        if (record_totals_)
          SnapshotGPURecords(records, current, label, inflight.records);
        encoder.setLabel(WMT::String::string(label.c_str(), WMTUTF8StringEncoding));
      }
      wait(encoder);
      if (sparse_mappings || data->rays) {
        inflight.sparse_mappings = sparse_mappings;
        wmtcmd_compute_setbuffer binding{};
        binding.type = WMTComputeCommandSetBuffer;
        binding.buffer = sparse_mappings ? sparse_mappings.handle : device_->GetNullBufferHandle();
        binding.index = kSparseBufferArgumentIndex;
        encoder.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&binding));
      }
      {
        std::shared_lock<mullion::shared_mutex> patch_lock(device_->pso_patch_lock);
        encoder.encodeCommands(&data->cmd_head);
      }
      end(encoder);
      break;
    }
    case EncoderType::ComputeParts: {
      auto data = static_cast<ComputePartsEncoderData *>(current);
      auto size = data->indirect ? WMTSize{data->indirect->ThreadGroupCountX, data->indirect->ThreadGroupCountY,
                                         data->indirect->ThreadGroupCountZ} : data->size;
      const std::array<uint64_t, 3> extent{size.width, size.height, size.depth};
      auto pipeline = reinterpret_cast<const wmtcmd_compute_setpso *>(data->cmd_head.next.ptr);
      assert(pipeline->type == WMTComputeCommandSetPSO);
      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Compute]++;
      auto encoder = attachment.sample_buffer ? cmdbuf.computeCommandEncoder(attachment, true)
                                              : cmdbuf.computeCommandEncoder(true);
      wait(encoder);
      if (sparse_mappings) {
        inflight.sparse_mappings = sparse_mappings;
        wmtcmd_compute_setbuffer binding{};
        binding.type = WMTComputeCommandSetBuffer;
        binding.buffer = sparse_mappings;
        binding.index = kSparseBufferArgumentIndex;
        encoder.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&binding));
      }
      auto parts = [&](auto &parts, std::array<uint64_t, 3> origin, std::array<uint64_t, 3> size) -> void {
        if (size[0] * size[1] * size[2] > data->at_once) {
          auto axis = std::max_element(size.begin(), size.end()) - size.begin();
          auto half = size;
          half[axis] /= 2;
          parts(parts, origin, half);
          origin[axis] += half[axis];
          size[axis] -= half[axis];
          return parts(parts, origin, size);
        }
        wmtcmd_compute_dispatch_part part{};
        part.type = WMTComputeCommandDispatchPart;
        part.origin = {origin[0], origin[1], origin[2]};
        part.size = {size[0], size[1], size[2]};
        part.threadgroup_size = pipeline->threadgroup_size;
        encoder.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&part));
        wmtcmd_compute_memory_barrier barrier{};
        barrier.type = WMTComputeCommandMemoryBarrier;
        barrier.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
        encoder.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&barrier));
      };
      {
        std::shared_lock<mullion::shared_mutex> patch_lock(device_->pso_patch_lock);
        encoder.encodeCommands(&data->cmd_head);
        parts(parts, {}, extent);
      }
      end(encoder);
      break;
    }
    case EncoderType::Resolve: {
      auto data = static_cast<ResolveEncoderData *>(current);

      WMTRenderPassInfo info;
      WMT::InitializeRenderPassInfo(info);
      info.colors[0].texture = data->src.texture();
      info.colors[0].load_action = WMTLoadActionLoad;
      info.colors[0].store_action = WMTStoreActionStoreAndMultisampleResolve;
      info.colors[0].resolve_texture = data->dst.texture();

      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Render]++;
      auto encoder = attachment.sample_buffer ? cmdbuf.renderCommandEncoder(info, attachment)
                                              : cmdbuf.renderCommandEncoder(info);
      for (unsigned i = 0; i < sync.wait_count; i++)
        encoder.waitForFence(sync.waits[i], WMTRenderStageFragment);
      encoder.setLabel(WMT::String::string("ResolvePass", WMTUTF8StringEncoding));
      if (sync.update.handle)
        encoder.updateFence(sync.update, WMTRenderStageFragment);
      encoder.endEncoding();

      break;
    }
    case EncoderType::Settle:
      // the encoding threads' aliasing barriers (Parallel); the queue's are the scope's (OrderAliases). none while no
      // reserved buffer's tile was mapped (SparseTilesMapped) and no two buffers over the application's memory were
      // alive (ImportedAliases)
      if constexpr (Metal4)
        if (device_->SparseTilesMapped() || device_->ImportedAliases())
          cmdbuf.orderAliases(true);
      break;
    default:
      break;
    }
    return true;
  }

  // encodes passes on the encoding threads, in parts of about the same cost: the first part follows what the scope's
  // command buffer has, and the scope ends with the last part's. false when the device is lost
  bool
  EncodeParallel(
      CommittingScope &scope, const std::vector<std::pair<EncoderData *, uint64_t>> &passes,
      const std::vector<char> &kept, const std::vector<char> &force_ordered, uint64_t commands,
      WMT::Buffer sparse_mappings
  ) {
    auto parts = unsigned(std::min<uint64_t>({EncodeThreads(), commands / std::max<uint64_t>(kChunkCommands, 1), passes.size()}));
    if (encode_threads_.size() + 1 < parts) {
      std::lock_guard<mullion::mutex> lock(encode_mutex_);
      while (encode_threads_.size() + 1 < parts)
        encode_threads_.emplace_back([this] { EncodeWorker(); });
    }
    // where each part begins, and the end: not inside a render pass that goes on in the next list's first
    std::vector<size_t> bounds{0};
    uint64_t sum = 0;
    bool going = false;
    for (size_t i = 0; i + 1 < passes.size() && bounds.size() < parts; i++) {
      if (passes[i].first->type == EncoderType::Render)
        going = kept[i];
      if ((sum += passes[i].second) * parts >= commands * bounds.size() && !going)
        bounds.push_back(i + 1);
    }
    bounds.push_back(passes.size());
    parts = bounds.size() - 1;
    // the passes' waits and updates are the queue's, in their order
    std::vector<PassSync> syncs;
    syncs.reserve(passes.size());
    going = false;
    for (size_t i = 0; i < passes.size(); i++) {
      auto pass = passes[i].first;
      if (force_ordered[i] && !going)
        order_next_ = true;
      syncs.push_back(going ? PassSync{} : NextSync(pass));
      if (pass->type == EncoderType::Render)
        going = kept[i];
    }
    std::vector<WMT::Reference<MetalCommandBuffer>> buffers(parts);
    buffers[0] = scope.inflight->cmdbuf;
    // whether each part begins after an aliasing barrier that no encoder has taken yet: one a part ends with is the
    // next part's, as OrderAliases carries it to the next command buffer. the last's is the queue's after them
    std::vector<bool> carried(parts + 1);
    carried[0] = order_aliases_;
    const bool mapped = device_->SparseTilesMapped() || device_->ImportedAliases();
    for (unsigned k = 0; k < parts; k++) {
      carried[k + 1] = carried[k];
      for (auto i = bounds[k]; i < bounds[k + 1]; i++)
        if (passes[i].first->type == EncoderType::Settle)
          carried[k + 1] = carried[k + 1] || mapped;
        else if (passes[i].first->type != EncoderType::Null)
          carried[k + 1] = false;
    }
    // a part's command buffer is the slot's after the one before, which commits it next
    for (unsigned k = 1; k < parts; k++) {
      if constexpr (Metal4) {
        buffers[k] = NewCommandBuffer(inflight_cmdbuf_seq_.load(std::memory_order_relaxed) + k);
        // each part's encoders run apart from the first part's, so each orders aliased memory itself
        if ((order_aliases_ || carried[k]) && buffers[k])
          buffers[k].orderAliases();
      } else {
        buffers[k] = queue_.commandBuffer();
      }
      if (!buffers[k]) {
        device_->LoseDevice();
        return false;
      }
    }
    // the parts the encoding threads have yet to finish, under the lock
    unsigned left = parts - 1;
    std::atomic<bool> lost = false;
    // the application's events open on each part's command buffer: the first part's are the slot's, and each later
    // part's become the slot's with its command buffer
    std::vector<diag::DebugGroups> groups(parts);
    auto part = [&](unsigned k) {
      InflightCommandBuffer unused;
      WMTSampleBufferAttachmentInfo unsampled{};
      OpenPass render;
      std::vector<EncoderData *> chain;
      auto &open = k ? groups[k] : scope.inflight->groups;
      for (auto i = bounds[k]; i < bounds[k + 1] && !lost; i++) {
        if (diag::events && !render.encoder.handle)
          open.Enter(buffers[k], queue_events_ + (passes[i].first->event_path ? passes[i].first->event_path : ""));
        // the passes that go on in one this opens: the next of each kept pass
        chain.clear();
        for (auto q = i + 1; kept[i] && !render.encoder.handle && q < bounds[k + 1]; q++)
          if (passes[q].first->type != EncoderType::Null) {
            chain.push_back(passes[q].first);
            if (!kept[q])
              break;
          }
        if (!EncodePass(buffers[k], passes[i].first, unsampled, sparse_mappings, unused, nullptr, syncs[i], render,
                        kept[i], chain))
          lost = true;
      }
      CloseOpenPass(render);
    };
    {
      std::lock_guard<mullion::mutex> lock(encode_mutex_);
      for (unsigned k = 1; k < parts; k++)
        encode_jobs_.emplace_back([&, k] {
          {
            // the encoders this thread makes are released with the pool, before the queue's thread hears of it
            auto pool = WMT::MakeAutoreleasePool();
            part(k);
          }
          std::lock_guard<mullion::mutex> lock(encode_mutex_);
          if (!--left)
            encoded_.notify_all();
        });
      encode_changed_.notify_all();
    }
    part(0);
    {
      std::unique_lock<mullion::mutex> lock(encode_mutex_);
      encoded_.wait(lock, [&] { return !left; });
    }
    for (unsigned k = 0; k < parts; k++) {
      for (auto i = bounds[k]; i < bounds[k + 1]; i++)
        scope.inflight->encoders[size_t(passes[i].first->type)]++;
      order_aliases_ = carried[k + 1];
      if (sparse_mappings)
        scope.inflight->sparse_mappings = sparse_mappings;
      if (k + 1 < parts) {
        scope.End();
        scope.Start(std::move(buffers[k + 1]));
        scope.inflight->groups = std::move(groups[k + 1]);
      }
    }
    return !lost;
  }

  // the build that gives back the structure serialized at `Source` (CopyRaytracingAccelerationStructure,
  // DESERIALIZE): a serialized structure is its inputs. `read` gives GPU memory
  template <typename Read>
  bool
  Deserialized(
      D3D12_GPU_VIRTUAL_ADDRESS Source, D3D12_GPU_VIRTUAL_ADDRESS Destination, Read &&read,
      D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC &desc, std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> &geometries,
      std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &instances
  ) {
    D3D12_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER header;
    memcpy(&header, read(Source, sizeof(header)).data(), sizeof(header));
    if (device_->CheckDriverMatchingIdentifier(
            D3D12_SERIALIZED_DATA_RAYTRACING_ACCELERATION_STRUCTURE, &header.DriverMatchingIdentifier
        ) != D3D12_DRIVER_MATCHING_IDENTIFIER_COMPATIBLE_WITH_DEVICE) {
      ERR("CopyRaytracingAccelerationStructure: nothing this device serialized is at the source address");
      return false;
    }
    SerializedInputs described;
    auto pointers = header.NumBottomLevelAccelerationStructurePointersAfterHeader;
    memcpy(&described, read(Source + SerializedInputsOffset(pointers), sizeof(described)).data(), sizeof(described));
    bool top = described.type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    auto bytes = read(Source, SerializedLayout(top, described.count, described.size).data);
    desc = {Destination};
    DeserializedInputs(described, bytes.data(), Source, desc.Inputs, geometries, instances);
    return true;
  }

  // gives a deserialized structure's build the memory an application gives a build: its instances' and its scratch
  bool
  Place(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC &desc, const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &instances) {
    auto buffer = [&](D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
      D3D12_HEAP_PROPERTIES props{heap};
      D3D12_RESOURCE_DESC of{D3D12_RESOURCE_DIMENSION_BUFFER, 0, std::max<UINT64>(size, 1), 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                             {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
      device_->CreateCommittedResource(
          &props, D3D12_HEAP_FLAG_NONE, &of, state, nullptr, IID_PPV_ARGS(&own_buffers_.emplace_back())
      );
      return own_buffers_.back().ptr();
    };
    if (desc.Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
      auto placed = buffer(
          D3D12_HEAP_TYPE_UPLOAD, instances.size() * sizeof(instances[0]), D3D12_RESOURCE_FLAG_NONE,
          D3D12_RESOURCE_STATE_GENERIC_READ
      );
      void *mapped;
      if (!placed || FAILED(placed->Map(0, nullptr, &mapped)))
        return false;
      memcpy(mapped, instances.data(), instances.size() * sizeof(instances[0]));
      desc.Inputs.InstanceDescs = placed->GetGPUVirtualAddress();
    }
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes;
    device_->GetRaytracingAccelerationStructurePrebuildInfo(&desc.Inputs, &sizes);
    auto scratch = buffer(
        D3D12_HEAP_TYPE_DEFAULT, sizes.ScratchDataSizeInBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS
    );
    if (scratch)
      desc.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
    return scratch;
  }

  // a marker is an instant, which no pass is named by
  void STDMETHODCALLTYPE SetMarker(UINT metadata, const void *data, UINT size) {};

  // the queue's events hold the lists executed in them: the queue's thread keeps their path, in order with the lists
  void STDMETHODCALLTYPE
  BeginEvent(UINT metadata, const void *data, UINT size) {
    if (diag::events)
      Hold([this, name = diag::EventName(metadata, data, size)] { diag::PushEvent(queue_events_, name); }, true);
  };

  void STDMETHODCALLTYPE
  EndEvent() {
    if (diag::events)
      Hold([this] { diag::PopEvent(queue_events_); }, true);
  };

  // a Signal's command buffer `seq` of `event` is committed: a Wait for its value waits for it on the GPU from now on,
  // and one that came first opens its gate behind such a wait (MTLD3D12Fence::Opener). it may run on another thread
  // as the queue goes, so it has what it needs of the queue's, and `queue` only names it
  static void
  Follow(
      const void *queue, const void *device, const WMT::Reference<WMT::SharedEvent> &event, MTLD3D12Fence *fence,
      uint64_t Value, uint64_t seq
  ) {
    std::vector<MTLD3D12Fence::Opener> due;
    {
      std::lock_guard<mullion::mutex> lock(fence->following_mutex);
      // gates open on other threads, so a later Signal of this queue's may be followed first: the Signals stay in the
      // order of their values. those the CPU has seen reached need no GPU wait, and the oldest go past kFollowed
      auto &followed = fence->following;
      uint64_t reached = fence->completion->value.load();
      std::erase_if(followed, [&](auto &signal) { return signal.value <= reached; });
      auto at = std::find_if(followed.begin(), followed.end(), [&](auto &signal) { return signal.value > Value; });
      followed.insert(at, {Value, device, event, seq});
      while (followed.size() > MTLD3D12Fence::kFollowed)
        followed.pop_front();
      std::erase_if(fence->openers, [&](auto &opener) {
        if (!*opener.closed)
          return true;
        if (opener.value > Value || opener.device != device)
          return false;
        due.push_back(std::move(opener));
        return true;
      });
    }
    if (!due.empty() && Logger::logLevel() == LogLevel::Trace)
      TRACE(GetTickCount64(), " ms, queue ", queue, ": Signal of fence ", fence, " to ", Value, " opens ", due.size(),
            " gates on the GPU");
    for (auto &opener : due)
      opener.open(event, seq);
  }

  HRESULT STDMETHODCALLTYPE
  Signal(ID3D12Fence *pFence, UINT64 Value) {
    auto fence = Com<MTLD3D12Fence, false>(static_cast<MTLD3D12Fence *>(pFence));
    const bool track_pending = fence && BatchSubmit();
    if (track_pending) {
      fence->signal_epoch.fetch_add(1, std::memory_order_relaxed);
      fence->pending_signals.fetch_add(1, std::memory_order_seq_cst);
    }
    // from the CPU, once the work before has completed and what it left for the CPU is done
    auto work = [this, fence, Value, track_pending] {
      // after a submission another thread is in the middle of
      std::lock_guard<mullion::mutex> lock(mutex_commit_);
      if (batch_inflight_) {
        const uint64_t seq = inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
        batch_has_signal_ = true;
        retired_.Expect(seq, [this, fence, Value] {
          Trace("fence ", fence.ptr(), " reaches ", Value);
          FLIGHT_HEAVY(Sync, "fence %p reaches %llu", fence.ptr(), Value);
          fence->Signaled(Value);
        });
        if constexpr (Metal4)
          batch_follow_.push_back({fence, Value, seq});
        if (track_pending)
          batch_pending_fences_.push_back(fence);
        if (fence->IsShared() || fence->completion->HasWaiter(Value) || FAILED(device_->RemovedReason()))
          EndBatchLocked();
        return;
      }
      if (ends_since_signal_)
        ends_between_signals_ = std::exchange(ends_since_signal_, 0);
      // a GPU wait for a buffer behind a closed gate could outlast Metal's patience: the Signal is followed once the
      // buffer is committed
      if constexpr (Metal4)
        gate_->After([queue = this, device = device_, event = completion_event_, fence, Value,
                      seq = inflight_cmdbuf_seq_ - 1] { Follow(queue, device, event, fence.ptr(), Value, seq); });
      retired_.Expect(inflight_cmdbuf_seq_ - 1, [this, fence, Value] {
        Trace("fence ", fence.ptr(), " reaches ", Value);
        FLIGHT_HEAVY(Sync, "fence %p reaches %llu", fence.ptr(), Value);
        fence->Signaled(Value);
      });
      if (track_pending)
        fence->pending_signals.fetch_sub(1, std::memory_order_release);
    };
    Trace("Signal of fence ", pFence, " to ", Value);
    FLIGHT_HEAVY(Sync, "queue %p: Signal of fence %p to %llu", this, pFence, Value);
    bool held_signal = false;
    if (BatchContinuePass() && fence && fence->IsShared()) {
      std::lock_guard<mullion::mutex> chain_lock(submit_chain_mutex_);
      submit_chain_.Reset();
      held_signal = Hold(work, false, track_pending ? fence : Com<MTLD3D12Fence, false>{});
    } else {
      held_signal = Hold(work, false, track_pending ? fence : Com<MTLD3D12Fence, false>{});
    }
    if (!held_signal)
      work();
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  Wait(ID3D12Fence *pFence, UINT64 Value) {
    auto gate = std::make_shared<Gate>();
    gate->device = device_;
    gate->closed = true;
    // a value a Signal of this device's has given, after work it has committed, is waited for on the GPU: what the
    // queue commits from here on waits for the Signal's command buffer, which can only take as long as its work. a
    // value no such Signal has given yet closes the gate, which that Signal opens the same way once it is committed.
    // only with MULLION_D3D12_GPU_WAITS=1 (read once): otherwise the CPU sees the value, as on Metal 3. Unreal's async
    // compute (Subnautica 2) had a queue's GPU wait for the other's completion event stall the GPU 4 seconds in every
    // 5 (Metal's limit on a wait, no error): about one frame in a hundred got through. waits on the CPU have none
    static const bool gpu_waits = env::getEnvVar("MULLION_D3D12_GPU_WAITS") == "1";
    if constexpr (Metal4) if (gpu_waits) {
      auto fence = static_cast<MTLD3D12Fence *>(pFence);
      auto open = [gate, queue = queue_](const WMT::Reference<WMT::SharedEvent> &event, uint64_t seq) mutable {
        gate->OpenOnGPU(event, seq, [&](auto &signal, uint64_t number) { queue.waitForEvent(signal, number); });
      };
      std::unique_lock<mullion::mutex> lock(fence->following_mutex);
      // the first Signal to reach the value, not a later one (MTLD3D12Fence::following)
      auto first = std::find_if(fence->following.begin(), fence->following.end(),
                                [&](auto &signal) { return signal.value >= Value; });
      MTLD3D12Fence::Following following = first != fence->following.end() ? *first : MTLD3D12Fence::Following{};
      if (fence->completion->value < Value && following.value >= Value && following.device == device_) {
        lock.unlock();
        open(following.event, following.seq);
      } else if (fence->completion->value < Value) {
        std::erase_if(fence->openers, [](auto &opener) { return !*opener.closed; });
        fence->openers.push_back({Value, device_, std::shared_ptr<std::atomic<bool>>(gate, &gate->closed), open});
      }
    }
    auto *fence = static_cast<MTLD3D12Fence *>(pFence);
    if (gate->closed && !fence->completion->Expect(Value, [gate] { gate->Open(); }))
      fence->FlushIfPending(device_);
    auto work = [this, gate] {
      FlushBatch();
      wait_while(gate_->closed, true);
      {
        // after a submission another thread is in the middle of
        std::scoped_lock lock(mutex_commit_, held_mutex_);
        if (held_stop_)
          return;
        if constexpr (Metal4)
          gate->Install([this](auto &signal, uint64_t number) { queue_.waitForEvent(signal, number); });
        gate_ = gate;
        held_changed_.notify_all();
      }
      // a Signal follows the last command buffer: an empty one is behind the gate for one with no work before it
      if (gate->closed)
        StartCommitting();
    };
    Trace("Wait for fence ", pFence, " at ", Value,
          gate->closed ? ", which holds the queue" : gate->Waits() ? ", which waits on the GPU" : ", which it has had");
    FLIGHT_HEAVY(Sync, "queue %p: Wait for fence %p at %llu, holding %llu", this, pFence, Value, uint64_t(bool(gate->closed)));
    // MULLION_TRACE_SYNC: only the Waits that hold the queue's work back, which a hang waits on; heavy has every one
    if (gate->closed && !trace::Heavy(trace::Sync))
      TRACE_IN(Sync, "queue ", this, ": Wait for fence ", pFence, " at ", Value, " holds the queue's work");
    // a gate a Signal opened already still has the queue wait on the GPU
    if (gate->Waits()) {
      if (BatchContinuePass()) {
        std::lock_guard<mullion::mutex> chain_lock(submit_chain_mutex_);
        submit_chain_.Reset();
        if (!Hold(work))
          Hold(work, true);
      } else if (!Hold(work)) {
        Hold(work, true);
      }
    }
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  GetTimestampFrequency(UINT64 *pFrequency) {
    if (!pFrequency)
      return FAIL(E_INVALIDARG);
    *pFrequency = timestamp_frequency_;
    return S_OK;
  };

  // the GPU timestamp paired with the performance counter halfway through taking it
  HRESULT STDMETHODCALLTYPE
  GetClockCalibration(UINT64 *gpu_timestamp, UINT64 *cpu_timestamp) {
    if (!gpu_timestamp || !cpu_timestamp)
      return FAIL(E_INVALIDARG);
    LARGE_INTEGER before, after;
    uint64_t metal_cpu;
    QueryPerformanceCounter(&before);
    device_->GetMTLDevice().sampleTimestamps(metal_cpu, *gpu_timestamp);
    *gpu_timestamp = Rescale(*gpu_timestamp, timestamp_frequency_, kGPUTimestampFrequency);
    QueryPerformanceCounter(&after);
    *cpu_timestamp = before.QuadPart + (after.QuadPart - before.QuadPart) / 2;
    return S_OK;
  };

  D3D12_COMMAND_QUEUE_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_COMMAND_QUEUE_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  };

  HRESULT STDMETHODCALLTYPE
  CreateSwapChain(
      IDXGIFactory1 *pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGISwapChain1 **ppSwapChain
  ) {
    if (desc_.Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (hWnd == GetDesktopWindow())
      return FAIL(E_ACCESSDENIED);
    return mullion::CreateSwapChain(pFactory, device_, this, hWnd, pDesc, pFullscreenDesc, ppSwapChain);
  }

  // the presents the queue holds back keep their swap chains: they are run first, unless the queue waits for a fence,
  // which only the application ends
  void STDMETHODCALLTYPE
  ReleasedSwapChains() override {
    std::unique_lock<mullion::mutex> lock(held_mutex_);
    RequestFlushLocked();
    held_changed_.wait(lock, [&] { return (held_.empty() && !batch_open_) || gate_->closed; });
  }

  HRESULT
  Present(
      IUnknown *swapchain, Presenter *presenter, ID3D12Resource *backbuffer, TextureViewKey view,
      HANDLE hLantecyWaitable, double after, uint64_t id, uint64_t number, ID3D12Resource *previous,
      std::vector<PresentCopy> copies, SpatialScaler *scaler, WMT::Texture upscaled, bool occluded
  ) override {
    if (device_->NamesPasses()) {
      std::chrono::steady_clock::time_point unset;
      device_->first_present.compare_exchange_strong(unset, std::chrono::steady_clock::now());
    }
    auto state = presenter->synchronizeLayerProperties();
    state.layer_props.display_sync_enabled = after > 0;
    auto enqueue_present = [&] {
      return Queued() &&
             Hold([this, swapchain = Com(swapchain), presenter, backbuffer = Com(backbuffer), view, hLantecyWaitable,
                   after, id, number, state, previous = Com(previous), copies, scaler = Rc(scaler),
                   upscaled = WMT::Reference<WMT::Texture>(upscaled), occluded] {
               Commit(
                   presenter, backbuffer.ptr(), view, state, hLantecyWaitable, after, id, number, previous.ptr(),
                   copies, scaler.ptr(), upscaled, occluded
               );
             });
    };
    bool held_present = false;
    if (BatchContinuePass()) {
      std::lock_guard<mullion::mutex> chain_lock(submit_chain_mutex_);
      submit_chain_.Reset();
      held_present = enqueue_present();
    } else {
      held_present = enqueue_present();
    }
    if (held_present)
      return S_OK;
    return Commit(
        presenter, backbuffer, view, state, hLantecyWaitable, after, id, number, previous, copies, scaler, upscaled,
        occluded
    );
  }

  void
  DumpFrame(ID3D12Resource *backbuffer, InflightCommandBuffer &inflight, uint64_t id, uint64_t number) {
    static const auto range = [] {
      std::array<uint64_t, 2> range{};
      auto begin = dump_frames.data(), end = begin + dump_frames.size();
      auto first = std::from_chars(begin, end, range[0]);
      if (first.ec == std::errc() && first.ptr != end && *first.ptr == ':') {
        auto count = std::from_chars(first.ptr + 1, end, range[1]);
        if (count.ec == std::errc() && count.ptr == end)
          return range;
      }
      ERR("D3D12 frame range invalid: expected first:count");
      return std::array<uint64_t, 2>{};
    }();
    if (number < range[0] || number - range[0] >= range[1])
      return;
    static const auto directory = [] {
      auto path = env::getEnvVar("MULLION_LOG_PATH");
      if (path.empty() || path == "none") {
        WARN("D3D12 frame directory missing: MULLION_LOG_PATH must name a directory");
        return std::string();
      }
      return path + (path.back() == '/' ? "" : "/");
    }();
    if (directory.empty())
      return;
    D3D12_RESOURCE_DESC desc;
    backbuffer->GetDesc(&desc);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 row, size;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, &row, &size);
    std::ostringstream name;
    name << directory << env::getExeBaseName() << "_swap_" << GetCurrentProcessId() << "_" << id << "_"
         << std::setfill('0') << std::setw(std::numeric_limits<uint64_t>::digits10 + 1) << number << ".frame";
    auto path = name.str();
    WMTBufferInfo info{.length = size, .options = WMTResourceStorageModeShared};
    info.memory.set(nullptr);
    WMT::Reference<WMT::Buffer> buffer = device_->GetMTLDevice().newBuffer(info);
    if (!buffer) {
      ERR("D3D12 frame failed: ", path, ": readback allocation failed");
      return;
    }
    auto resource = static_cast<MTLD3D12Resource *>(backbuffer);
    auto &view = resource->texture->view(resource->texture->fullView);
    wmtcmd_blit_copy_from_texture_to_buffer copy{.type = WMTBlitCommandCopyFromTextureToBuffer};
    copy.src = view.texture.handle;
    copy.size = {uint32_t(desc.Width), desc.Height, 1};
    copy.dst = buffer.handle;
    copy.bytes_per_row = footprint.Footprint.RowPitch;
    if (diag::trace_encoders)
      inflight.physical[WMTMetal4Blit]++;
    auto blit = inflight.cmdbuf.blitCommandEncoder();
    WaitAll([&](WMT::Fence fence) { blit.waitForFence(fence); });
    blit.encodeCommands((const wmtcmd_blit_nop *)&copy);
    if constexpr (!Metal4)
      blit.updateFence(fence_);
    blit.endEncoding();
    inflight.completed = [present = std::move(inflight.completed), buffer, pixels = info.memory.get(),
                          cmdbuf = inflight.cmdbuf, desc, footprint, row, number, path]() mutable {
      if (present)
        present();
      // Metal 4's completion comes when the GPU is done, before the status does (SettleFeedback): only an error fails
      if (cmdbuf.status() == WMTCommandBufferStatusError) {
        ERR("D3D12 frame failed: ", path, ": GPU work failed");
        return;
      }
      std::ofstream file(str::topath(path.c_str()).c_str(), std::ios::binary);
      file << "mullion frame " << number << ' ' << desc.Width << ' ' << desc.Height << ' ' << uint32_t(desc.Format)
           << ' ' << row << '\n';
      for (UINT y = 0; y < desc.Height && file; y++)
        file.write((const char *)pixels + uint64_t(y) * footprint.Footprint.RowPitch, row);
      file.close();
      if (!file)
        ERR("D3D12 frame failed: ", path, ": file could not be written");
      else
        Logger::info(str::format("D3D12 frame written: ", path));
    };
  }

  HRESULT
  Commit(
      Presenter *presenter, ID3D12Resource *backbuffer, TextureViewKey shown, const Presenter::PresentState &state,
      HANDLE hLantecyWaitable, double after, uint64_t id, uint64_t number, ID3D12Resource *previous,
      const std::vector<PresentCopy> &copies, SpatialScaler *scaler, WMT::Texture upscaled, bool occluded
  ) {
    Trace("Present");
    FLIGHT_HEAVY(Present, "queue %p: Present %llu", this, number);
    auto scope = StartCommitting();
    auto &cmdbuf = scope.inflight->cmdbuf;
    if constexpr (Metal4)
      if (!cmdbuf)
        return device_->RemovedReason();
    if (profile_)
      diag::Frame(device_->GetMTLDevice(), profile_->id, inflight_cmdbuf_seq_.load());

    auto g = reinterpret_cast<MTLD3D12Resource *>(backbuffer);
    auto &view = g->texture->view(g->texture->fullView);
    if (!copies.empty()) {
      auto p = reinterpret_cast<MTLD3D12Resource *>(previous);
      auto blit = cmdbuf.blitCommandEncoder();
      WaitAll([&](WMT::Fence fence) { blit.waitForFence(fence); });
      for (auto [to, from] : copies)
        for (uint32_t eye = 0; eye < g->texture->arrayLength(); eye++) {
          wmtcmd_blit_copy_from_texture_to_texture copy{.type = WMTBlitCommandCopyFromTextureToTexture};
          copy.src = p->texture->view(p->texture->fullView).texture.handle;
          copy.src_slice = eye;
          copy.src_origin = {uint32_t(to.left + from.x), uint32_t(to.top + from.y), 0};
          copy.src_size = {uint32_t(to.right - to.left), uint32_t(to.bottom - to.top), 1};
          copy.dst = view.texture.handle;
          copy.dst_slice = eye;
          copy.dst_origin = {uint32_t(to.left), uint32_t(to.top), 0};
          blit.encodeCommands((const wmtcmd_blit_nop *)&copy);
        }
      if constexpr (Metal4) {
        blit.endSegment();
      } else {
        blit.updateFence(fence_);
        blit.endEncoding();
      }
    }

    // Skip presentation passes while the host window is occluded.
    if (occluded) {
      if (!dump_frames.empty()) {
        DumpFrame(backbuffer, *scope.inflight, id, number);
        scope.inflight->settles = true;
      }
      scope.inflight->semaphore = hLantecyWaitable;
      scope.inflight->presents = true;
      capture_.frame(device_->GetMTLDevice(), number + 1);
      return S_OK;
    }

    // MetalFX: the shown view, upscaled after all the work before it, and presented from `upscaled` once the scaler
    // is done (as the D3D11 swap chain does)
    WMT::Texture source = g->texture->view(shown).texture;
    if (scaler && upscaled) {
      auto begin = cmdbuf.blitCommandEncoder();
      WaitAll([&](WMT::Fence fence) { begin.waitForFence(fence); });
      begin.updateFence(scaler->fence());
      begin.endEncoding();
      cmdbuf.encodeSpatialScale(scaler->scaler(), source, upscaled, scaler->fence());
      source = upscaled;
    }

    unsigned present_encoders = 0;
    auto drawable = presenter->encodeCommands(
        MetalCommandBuffer(cmdbuf), source, state,
        [&](auto encoder) {
          WaitAll([&](WMT::Fence fence) { encoder.waitForFence(fence, WMTRenderStageFragment); });
          if (scaler && upscaled)
            encoder.waitForFence(scaler->fence(), WMTRenderStageFragment);
        },
        [&](auto encoder) { encoder.updateFence(fence_, WMTRenderStageFragment); }, inflight_cmdbuf_seq_.load(),
        diag::trace_encoders ? &present_encoders : nullptr
    );
    if (diag::trace_encoders && present_encoders) {
      scope.inflight->physical[WMTMetal4Render]++;
      scope.inflight->physical[WMTMetal4Blit] += present_encoders - 1;
    }

    if (!drawable)
      scope.inflight->completed = [presenter = Rc(presenter), after] { presenter->drawToWindow(after); };
    else if (after > 0)
      cmdbuf.presentDrawableAfterMinimumDuration(drawable, after);
    else
      cmdbuf.presentDrawable(drawable);
    // a swap chain makes a new scaler when its layer's size changes (FollowLayerSize): the one this frame upscales
    // with, and its texture, last until the GPU is done with them
    if (scaler && upscaled)
      scope.inflight->completed = [then = std::move(scope.inflight->completed), scaler = Rc(scaler),
                                   upscaled = WMT::Reference<WMT::Texture>(upscaled)] {
        if (then)
          then();
      };
    if (!dump_frames.empty()) {
      DumpFrame(backbuffer, *scope.inflight, id, number);
      scope.inflight->settles = true;
    }
    scope.inflight->semaphore = hLantecyWaitable;
    scope.inflight->presents = true;
    // the work after this present is frame number + 1
    capture_.frame(device_->GetMTLDevice(), number + 1);

    return S_OK;
  }
};

void
SettleCommandQueueFeedback(MTLD3D12Device *pDevice) {
  MTLD3D12CommandQueueImpl<true>::SettleAll(pDevice);
  MTLD3D12CommandQueueImpl<false>::SettleAll(pDevice);
}

void
FlushBatchedCommandQueues(MTLD3D12Device *pDevice) {
  MTLD3D12CommandQueueImpl<true>::FlushAll(pDevice);
  MTLD3D12CommandQueueImpl<false>::FlushAll(pDevice);
}

void
OutlastCommandQueues(MTLD3D12Device *pDevice, const std::shared_ptr<void> &kept) {
  MTLD3D12CommandQueueImpl<true>::OutlastAll(pDevice, kept);
  MTLD3D12CommandQueueImpl<false>::OutlastAll(pDevice, kept);
}

HRESULT
CreateCommandQueue(MTLD3D12Device *pDevice, const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppCommandQueue) {
  auto create = [&]<bool Metal4>() -> HRESULT {
    auto command_queue = Com(new MTLD3D12CommandQueueImpl<Metal4>(pDevice));
    HRESULT hr = command_queue->Initialize(pDesc);
    if (FAILED(hr))
      return hr;
    return command_queue->QueryInterface(riid, ppCommandQueue);
  };
  return pDevice->UsesMetal4() ? create.template operator()<true>() : create.template operator()<false>();
};

} // namespace mullion