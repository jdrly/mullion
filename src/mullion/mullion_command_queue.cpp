/*
 * Copyright 2026 Feifan He for CodeWeavers
 * Copyright 2026 Marc-Aurel Zent for CodeWeavers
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

#include "mullion_command_queue.hpp"
#include "mullion_d3d11_stats.hpp"
#include "util_cpu_fence.hpp"
#include "mullion_heartbeat.hpp"
#include "Metal.hpp"
#include "mullion_statistics.hpp"
#include "util_env.hpp"
#include "util_win32_compat.h"
#include <atomic>
#include "mullion_qos.hpp"

#define ASYNC_ENCODING 1

namespace mullion {

void *
CommandChunk::allocate_cpu_heap(size_t size, size_t alignment) {
  return queue->AllocateCommandData(size, alignment);
}

WMTSampleBufferAttachmentInfo
CommandQueue::ProfilePass(EncoderData *pass, diag::ProfileBuffer *&profiled) {
  auto &buffer = profile_->buffers[argument_encoding_ctx.currentSeqId() % kCommandChunkCount];
  buffer.presents += pass->type == EncoderType::Present;
  buffer.timestamps += pass->type == EncoderType::SampleTimestamp;
  const char *kind = pass->type == EncoderType::Render            ? "Render"
                     : pass->type == EncoderType::Compute         ? "Compute"
                     : pass->type == EncoderType::Blit            ? "Blit"
                     : pass->type == EncoderType::Clear           ? "Clear"
                     : pass->type == EncoderType::Resolve         ? "Resolve"
                     : pass->type == EncoderType::SpatialUpscale  ? "SpatialUpscale"
                     : pass->type == EncoderType::TemporalUpscale ? "TemporalUpscale"
                                                                  : nullptr;
  if (!kind)
    return {};
  auto seq = pass->id;
  std::string runs, targets;
  auto target = [&](const char *binding, unsigned slot, WMT::Texture texture, unsigned level, unsigned slice) {
    if (texture)
      targets +=
          diag::Line("target", profile_->id, argument_encoding_ctx.currentSeqId(), seq, binding, slot, texture.handle,
                     texture.width(), texture.height(), uint64_t(texture.pixelFormat()), level, slice);
  };
  auto run = [&](uint64_t pipeline) {
    if (!runs.empty())
      runs += '|';
    runs += str::format("Render:", pipeline, "*1*1*0");
  };
  if (pass->type == EncoderType::Render) {
    auto data = static_cast<RenderEncoderData *>(pass);
    for (unsigned i = 0; i < data->colors.size(); i++) {
      auto &color = data->colors[i];
      target("color", i, color.attachment.texture(), color.level, color.slice);
      target("resolve", i, color.resolve_attachment.texture(), color.resolve_level, color.resolve_slice);
    }
    target("depth", 0, data->depth.attachment.texture(), data->depth.level, data->depth.slice);
    target("stencil", 0, data->stencil.attachment.texture(), data->stencil.level, data->stencil.slice);
    auto &commands = argument_encoding_ctx.emulated_cmd;
    if (!data->draw_auto_marshal_tasks.empty())
      run(commands.draw_auto_arguments_marshal);
    if (!data->gs_arg_marshal_tasks.empty())
      run(commands.gs_draw_arguments_marshal);
    if (!data->ts_arg_marshal_tasks.empty())
      run(commands.ts_draw_arguments_marshal);
    auto drawn = diag::PipelineRuns(data->cmd_head, [](uint64_t pipeline) {
      return str::format("Render:", pipeline);
    });
    if (!runs.empty() && !drawn.empty())
      runs += '|';
    runs += drawn;
  } else if (pass->type == EncoderType::Compute) {
    runs = diag::PipelineRuns(static_cast<ComputeEncoderData *>(pass)->cmd_head, [](uint64_t pipeline) {
      return str::format("Compute:", pipeline);
    });
  } else if (pass->type == EncoderType::Clear) {
    auto data = static_cast<ClearEncoderData *>(pass);
    target(data->clear_dsv ? "depth-stencil" : "color", 0, data->attachment.texture(), 0, 0);
  } else if (pass->type == EncoderType::Resolve) {
    auto data = static_cast<ResolveEncoderData *>(pass);
    target("color", 0, data->src.texture(), 0, 0);
    target("resolve", 0, data->dst.texture(), 0, 0);
  } else if (pass->type == EncoderType::SpatialUpscale) {
    auto data = static_cast<SpatialUpscaleData *>(pass);
    target("input", 0, data->backbuffer, 0, 0);
    target("output", 0, data->upscaled, 0, 0);
  } else if (pass->type == EncoderType::TemporalUpscale) {
    auto data = static_cast<TemporalUpscaleData *>(pass);
    target("input", 0, data->input, 0, 0);
    target("output", 0, data->output, 0, 0);
    target("depth", 0, data->depth, 0, 0);
    target("motion", 0, data->motion_vector, 0, 0);
    target("exposure", 0, data->exposure, 0, 0);
  }
  const uint32_t count = pass->type == EncoderType::Render ? WMTRenderTimestampSamples : WMTTimestampSamplesPerStage;
  if (buffer.samples.empty() || count > timestamp_samples.limit - buffer.samples.back().used)
    buffer.samples.push_back({timestamp_samples.Take(device, false, bool(mtl4_))});
  auto &samples = buffer.samples.back();
  uint32_t first = ~0u;
  WMTSampleBufferAttachmentInfo attachment{};
  if (samples.buffer && count <= timestamp_samples.limit - samples.used) {
    first = samples.used;
    samples.used += count;
    attachment = {samples.buffer, first, first + count - 1};
  }
  buffer.passes.push_back(
      {seq, diag::Now(), kind, std::move(runs), std::move(targets), uint32_t(buffer.samples.size() - 1), first, count,
       pass->event_path ? pass->event_path : ""});
  profiled = &buffer;
  return attachment;
}

CommandQueue::CommandQueue(WMT::Device device) :
    encodeThread([this]() { this->EncodingThread(); }),
    finishThread([this]() { this->WaitForFinishThread(); }),
    device(device),
    present_split_(d3d11_stats::EnvSwitch("MULLION_PRESENT_SPLIT")),
    // commandBuffer blocks once this many are uncompleted, and a chunk that splits has two
    commandQueue(device.newCommandQueue(present_split_ ? 2 * kCommandChunkCount : kCommandChunkCount)),
    shared_event_listener(SharedEventListener_create()),
    event_listener_thread([this]() { SharedEventListener_start(this->shared_event_listener); }),
    staging_allocator({
        device, WMTResourceOptionCPUCacheModeWriteCombined | WMTResourceHazardTrackingModeUntracked |
                    WMTResourceStorageModeManaged, false
    }),
    copy_temp_allocator({device, WMTResourceHazardTrackingModeUntracked | WMTResourceStorageModePrivate}),
    argbuf_allocator({
        device,
        WMTResourceHazardTrackingModeUntracked | WMTResourceCPUCacheModeWriteCombined | WMTResourceStorageModeShared
    }),
    cpu_command_allocator({}),
    reftracker_storage_allocator({}),
    cmd_library(device),
    argument_encoding_ctx(*this, device, cmd_library),
    initializer(device),
    counter_pool(device) {
  for (unsigned i = 0; i < kCommandChunkCount; i++) {
    auto &chunk = chunks[i];
    chunk.queue = this;
    chunk.reset();
  };
  event = device.newSharedEvent();
  auto metal4 = gw2::Mtl4Switches::Read([](const char *name) { return env::getEnvVar(name); });
  if (metal4.metal4) {
    gw2::Mtl4Missing missing;
    mtl4_ = gw2::Mtl4Queue::Make(
        device, metal4, gw2::DeviceResidency::Get(), residency_, heartbeat::Submitted, missing
    );
    if (!mtl4_)
      WARN("Metal 4: ", gw2::MissingText(missing), "; D3D11 stays on Metal 3 (MULLION_METAL4=1)");
    else
      Logger::info("Metal 4: D3D11 records into a Metal 4 queue, " + mtl4_->mode().Text() + " (MULLION_METAL4=1)");
    // my DXMT fork's ADR 0025: a GPU hung with the fences of single stages
    if (mtl4_ && !argument_encoding_ctx.fencesAllRenderStages())
      WARN("Metal 4: MULLION_RENDER_FENCE_ALL_STAGES=1 is off, without which Metal 4 render passes hung an M2 in DXMT");
  }
  argument_encoding_ctx.useMetal4(mtl4_.get());
  // a Metal 4 queue has the set already: its encoders have no useResource
  if (!mtl4_ && d3d11_stats::EnvSwitch("MULLION_RESIDENCY_SET")) {
    if (residency_.Attach(gw2::DeviceResidency::Get(), device, commandQueue)) {
      Logger::info("Residency: the device's residency set holds what shaders name (MULLION_RESIDENCY_SET=1)");
    } else {
      WARN("Residency: Metal made no residency set, or it is another device's; every encoder names its resources");
    }
  }
  argument_encoding_ctx.useResidencySet(residency_.get());
  if (argument_encoding_ctx.compressesDependencies())
    Logger::info("Dependencies: fences follow checkpoints (MULLION_DEPENDENCY_COMPRESSION=1)");
  if (argument_encoding_ctx.fencesAllRenderStages())
    Logger::info("Dependencies: render fences cover all stages (MULLION_RENDER_FENCE_ALL_STAGES=1)");
}

CommandQueue::~CommandQueue() {
  Shutdown();
}

void
CommandQueue::Drain() {
  if (this_thread::isInModuleDetachment())
    return;
  drain_last_seq_ = CurrentSeqId() - 1;
  draining_.store(true, std::memory_order_release);
  ready_for_encode.fetch_add(1, std::memory_order_release);
  ready_for_encode.notify_one();
  encodeThread.join();
  // only committed work has completion callbacks; the blocked chunk and its tail are abandoned, and so not ongoing
  auto committed = ready_for_commit.load(std::memory_order_acquire) - 1;
  WaitCPUFence(committed);
  chunk_ongoing.fetch_sub(drain_last_seq_ - committed, std::memory_order_release);
}

void
CommandQueue::Shutdown() {
  if (stopped.load())
    return;
  // the process ends (DLL_PROCESS_DETACH), and Windows has ended every other thread, wherever it was: what one was to
  // signal never comes, and a lock it held stays held
  if (this_thread::isInModuleDetachment()) {
    stopped.store(true);
    for (auto thread : {&encodeThread, &finishThread, &event_listener_thread})
      if (thread->joinable())
        thread->detach();
    // what the chunks hold is left to the process, not to their destructors: those run after the allocators and pools
    // that it lives in and returns to are gone
    struct Abandoned {
      CommandList<ArgumentEncodingContext> commands;
      gw2::ChunkReadbacks readback;
      std::function<void()> completed;
      // the GPU may still run these, and their release would reset the allocators it reads
      gw2::Mtl4Chunk mtl4;
    };
    for (auto &chunk : chunks) {
      new Abandoned{std::move(chunk.list_enc), std::move(chunk.readback), std::move(chunk.completed),
                    std::move(chunk.mtl4)};
      chunk.list_enc.reset();
      chunk.completed = {};
    }
    (void)mtl4_.release();
    return;
  }
  // what was committed runs to its end, with its completions
  for (uint64_t ongoing; (ongoing = chunk_ongoing.load(std::memory_order_acquire));)
    chunk_ongoing.wait(ongoing, std::memory_order_acquire);
  if (stopped.exchange(true))
    return;
  TRACE("Destructing command queue");
  ready_for_encode++;
  ready_for_encode.notify_one();
  ready_for_commit++;
  ready_for_commit.notify_one();
  SharedEventListener_destroy(shared_event_listener);
  if (encodeThread.joinable())
    encodeThread.join();
  finishThread.join();
  if (d3d11_stats::Enabled())
    d3d11_stats::gpu.Forget(this);
  for (unsigned i = 0; i < kCommandChunkCount; i++) {
    auto &chunk = chunks[i];
    chunk.reset();
  };
  event_listener_thread.join();
  TRACE("Destructed command queue");
}

void
CommandQueue::CommitCurrentChunk() {
  auto began = profile_ ? diag::Now() : 0;
  auto chunk_id = ready_for_encode.load(std::memory_order_relaxed);
  auto &chunk = chunks[chunk_id % kCommandChunkCount];
  chunk.chunk_id = chunk_id;
  chunk.chunk_event_id = GetNextEventSeqId();
  chunk.frame_ = frame_count;
  chunk.resource_initializer_event_id = initializer.flushToWait();
  auto& statistics = CurrentFrameStatistics();
  statistics.command_buffer_count++;
  if (profile_) {
    profile_->buffers[chunk_id % kCommandChunkCount].submitted = began;
    if (chunk.signal_frame_latency_fence_ != ~0ull)
      diag::Frame(device, profile_->id, chunk_id);
  }
#if ASYNC_ENCODING
  ready_for_encode.fetch_add(1, std::memory_order_release);
  ready_for_encode.notify_one();

  auto t0 = clock::now();
  wait_while(chunk_ongoing, kCommandChunkCount - 1, std::memory_order_acquire);
  chunk_ongoing.fetch_add(1, std::memory_order_relaxed);
  auto t1 = clock::now();
  statistics.commit_interval += (t1 - t0);

#else
  CommitChunkInternal(chunk, ready_for_encode.fetch_add(1, std::memory_order_relaxed));
#endif

  cpu_command_allocator.free_blocks(cpu_coherent.signaledValue());
  if (profile_)
    diag::Write(diag::Line("span", "execute", chunk_id, GetCurrentThreadId(), began, diag::Now() - began));
}

void
CommandQueue::CommitChunkInternal(CommandChunk &chunk, uint64_t seq) {

  auto pool = WMT::MakeAutoreleasePool();

  capture_state.frame(device, chunk.frame_);

  uint64_t began = 0;
  auto encode = [&](auto target) {
    if (chunk.resource_initializer_event_id)
      target.encodeWaitForEvent(initializer.event(), chunk.resource_initializer_event_id);
    began = profile_ ? diag::Now() : 0;
    chunk.encode(target, this->argument_encoding_ctx, encoding_cancelled_);
  };
  if (mtl4_) {
    // commits what it encodes, the last of it as the chunk ends
    encode(gw2::Mtl4Encoding(*mtl4_, chunk.mtl4));
  } else {
    chunk.attached_cmdbuf = commandQueue.commandBuffer();
    encode(WMT::CommandBuffer(chunk.attached_cmdbuf));
  }
  if (encoding_cancelled_ || stopped.load(std::memory_order_acquire))
    return;
  if (profile_)
    diag::Write(diag::Line("span", "encode", seq, GetCurrentThreadId(), began, diag::Now() - began));
  if (profile_) {
    auto &buffer = profile_->buffers[seq % kCommandChunkCount];
    device.sampleTimestamps(buffer.cpu_begin, buffer.gpu_begin);
    buffer.committed = diag::Now();
  }
  if (mtl4_) {
    FLIGHT_HEAVY(Gpu, "context queue %p: chunk %llu has committed %llu Metal 4 and %llu Metal 3 command buffers", this,
                 seq, uint64_t(chunk.mtl4.buffers.size()), uint64_t(chunk.mtl4.handoffs.size()));
  } else {
    FLIGHT_HEAVY(Gpu, "context queue %p: chunk %llu of frame %llu commits as %#llx", this, seq, chunk.frame_,
                 chunk.attached_cmdbuf.handle);
    // not the one it began with, which a split has committed already
    Commit(chunk.attached_cmdbuf);
  }
  if (d3d11_stats::Enabled() && chunk.signal_frame_latency_fence_ != ~0ull)
    LogEncodeTotals();

  ready_for_commit.fetch_add(1, std::memory_order_release);
  ready_for_commit.notify_one();
}

void
CommandQueue::Commit(WMT::CommandBuffer cmdbuf) {
  if (residency_)
    residency_->Commit();
  cmdbuf.commit();
  heartbeat::Submitted();
}

void
CommandQueue::LogEncodeTotals() {
  logged_frames_++;
  auto now = std::chrono::steady_clock::now();
  if (now - logged_ < d3d11_stats::kWindow)
    return;
  auto encoded = argument_encoding_ctx.takeEncodeTotals();
  gw2::DeviceResidency::Totals set{};
  if (residency_)
    set = residency_->Take();
  Logger::info(gw2::ResidencyLine(encoded, logged_frames_, residency_ ? &set : nullptr, device.currentAllocatedSize()));
  Logger::info(gw2::DependencyLine(
      encoded, logged_frames_, argument_encoding_ctx.compressesDependencies(),
      argument_encoding_ctx.fencesAllRenderStages()
  ));
  logged_frames_ = 0;
  logged_ = now;
}

WMT::CommandBuffer
CommandQueue::SplitForPresent(uint64_t seq, WMT::CommandBuffer cmdbuf) {
  auto &chunk = chunks[seq % kCommandChunkCount];
  // a chunk has one present; a second one stays in the present's command buffer
  if (chunk.split_cmdbuf)
    return cmdbuf;
  auto present = commandQueue.commandBuffer();
  if (!present)
    return cmdbuf;
  FLIGHT_HEAVY(Gpu, "context queue %p: chunk %llu commits its work before the present as %#llx", this, seq,
               cmdbuf.handle);
  Commit(cmdbuf);
  chunk.split_cmdbuf = std::move(chunk.attached_cmdbuf);
  chunk.attached_cmdbuf = present;
  return present;
}

uint32_t
CommandQueue::EncodingThread() {
#if ASYNC_ENCODING
  env::setThreadName("mullion-encode-thread");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  qos::Render();
  uint64_t internal_seq = 1;
  while (!stopped.load()) {
    wait_while(ready_for_encode, internal_seq, std::memory_order_acquire);
    if (stopped.load() || (draining_.load(std::memory_order_acquire) && internal_seq > drain_last_seq_))
      break;
    // perform...
    auto &chunk = chunks[internal_seq % kCommandChunkCount];
    CommitChunkInternal(chunk, internal_seq);
    if (encoding_cancelled_)
      break;
    internal_seq++;
  }
  TRACE("encoder thread gracefully terminates");
#endif
  return 0;
}

uint32_t
CommandQueue::WaitForFinishThread() {
  env::setThreadName("mullion-finish-thread");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  qos::Render();
  uint64_t internal_seq = 1;
  while (!stopped.load()) {
    wait_while(ready_for_commit, internal_seq, std::memory_order_acquire);
    if (stopped.load())
      break;
    auto &chunk = chunks[internal_seq % kCommandChunkCount];
    if (mtl4_) {
      mtl4_->Wait(chunk.mtl4);
      if (chunk.readback.mtl4_timestamp && !chunk.mtl4.Failed())
        chunk.readback.mtl4_timestamp->Completed();
    } else {
      if (chunk.split_cmdbuf && (profile_ || chunk.split_cmdbuf.status() <= WMTCommandBufferStatusScheduled))
        chunk.split_cmdbuf.waitUntilCompleted();
      if (profile_ || chunk.attached_cmdbuf.status() <= WMTCommandBufferStatusScheduled)
        chunk.attached_cmdbuf.waitUntilCompleted();
    }
    auto completed = profile_ ? diag::Now() : 0;
    chunk.forEachCommandBuffer([&](auto &cmdbuf, bool last) {
      const auto status = cmdbuf.status();
      if (last)
        FLIGHT_HEAVY(Gpu, "context queue %p: chunk %llu completes, status %llu", this, internal_seq, uint64_t(status));
      if (status == WMTCommandBufferStatusError) {
        ERR("Device error at frame ", chunk.frame_, ": ", cmdbuf.error().description().getUTF8String());
        // the first: Metal fails the command buffers after a fault too
        static std::atomic_flag dumped;
        if (!dumped.test_and_set())
          WMTFlightDump("a command buffer error");
      }
      // Metal 4 has none
      if constexpr (requires { cmdbuf.logs(); })
        if (auto logs = cmdbuf.logs())
          for (auto &log : logs.elements())
            ERR("Frame ", chunk.frame_, ": ", log.description().getUTF8String());
    });

    gw2::GpuSpan gpu_span;
    if (profile_ || d3d11_stats::Enabled())
      chunk.forEachCommandBuffer([&](auto &cmdbuf, bool) {
        gpu_span.Add(cmdbuf.gpuStartTime(), cmdbuf.gpuEndTime());
      });

    if (profile_) {
      auto &buffer = profile_->buffers[internal_seq % kCommandChunkCount];
      uint64_t cpu_end, gpu_end;
      device.sampleTimestamps(cpu_end, gpu_end);
      std::vector<std::vector<uint64_t>> clocks;
      for (auto &samples : buffer.samples) {
        auto &clock = clocks.emplace_back(samples.used, ~uint64_t(0));
        if (samples.buffer)
          samples.buffer.resolveCounterRange(0, samples.used, clock.data(), clock.size() * sizeof(uint64_t));
        if (mtl4_)
          for (auto &time : clock)
            time = gw2::TimestampNanoseconds(time, mtl4_->timestampFrequency());
      }
      auto lines = diag::Line("cmdbuf", profile_->id, internal_seq, buffer.committed, completed,
                              gpu_span.start, gpu_span.end, buffer.submitted, buffer.passes.size(), buffer.presents,
                              buffer.timestamps);
      lines += diag::Line("calibration", profile_->id, internal_seq, buffer.cpu_begin, buffer.gpu_begin, cpu_end, gpu_end);
      for (auto &pass : buffer.passes) {
        auto line = diag::Line("pass", profile_->id, internal_seq, pass.id, pass.kind, pass.encoding, pass.runs);
        line.pop_back();
        for (uint32_t i = 0; i < pass.count; i++)
          line += str::format('\t', pass.first == ~0u ? ~uint64_t(0) : clocks[pass.buffer][pass.first + i]);
        lines += line + '\n' + pass.targets;
        if (!pass.event.empty())
          lines += diag::Line("event", profile_->id, internal_seq, pass.id, pass.event);
      }
      diag::Write(lines);
      chunk.readback.timestamp.reset();
      chunk.readback.mtl4_timestamp.reset();
      for (auto &samples : buffer.samples)
        if (samples.buffer)
          timestamp_samples.Return(std::move(samples.buffer));
      buffer = {};
    }

    uint64_t omitted = 0;
    for (auto word : chunk.readback.omitted)
      omitted = std::max(omitted, *word);
    if (omitted) {
      auto &bound = argument_encoding_ctx.indirect_geometry_bound;
      bound.store(std::max(bound.load(std::memory_order_relaxed), omitted), std::memory_order_relaxed);
      WARN("Omitted indirect mesh draw (GS) because of too many object threadgroups (", omitted,
           "); later indirect draws reserve parts for this many");
    }
    if (d3d11_stats::Enabled())
      chunk.forEachCommandBuffer([&](auto &cmdbuf, bool last) {
        uint64_t start = cmdbuf.gpuStartTime(), end = cmdbuf.gpuEndTime();
        // on Metal 4 a chunk has command buffers with nothing to run, which would count as times Metal doesn't have.
        // the times of a failed one are missing
        if (mtl4_ && !start && cmdbuf.status() == WMTCommandBufferStatusCompleted)
          start = gpu_span.start, end = gpu_span.end;
        d3d11_stats::gpu.Completed(this, last && chunk.signal_frame_latency_fence_ != ~0ull, start, end);
      });
    if (chunk.completed)
      chunk.completed();
    if (chunk.signal_frame_latency_fence_ != ~0ull)
      frame_latency_fence_.signal(chunk.signal_frame_latency_fence_);

    chunk.reset();
    cpu_coherent.signal(internal_seq);
    chunk_ongoing.fetch_sub(1, std::memory_order_release);
    chunk_ongoing.notify_one();

    staging_allocator.free_blocks(internal_seq);
    copy_temp_allocator.free_blocks(internal_seq);
    argbuf_allocator.free_blocks(internal_seq);

    internal_seq++;
  }
  TRACE("finishing thread gracefully terminates");
  return 0;
}

void CommandQueue::Retain(uint64_t seq, Allocation* allocation) {
  auto &chunk = chunks[seq % kCommandChunkCount];
  auto &tracker = chunk.ref_tracker;
  constexpr size_t block_size = decltype(reftracker_storage_allocator)::block_size;
  while (unlikely(!tracker.track(allocation))) {
    auto [temp_buffer, _] = reftracker_storage_allocator.allocate(seq, cpu_coherent.signaledValue(), block_size, 1);
    tracker.addStorage(temp_buffer.ptr, block_size);
  }
};

} // namespace mullion
