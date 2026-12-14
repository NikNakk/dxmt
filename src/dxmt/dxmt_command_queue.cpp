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

#include "dxmt_command_queue.hpp"
#include "Metal.hpp"
#include "dxmt_statistics.hpp"
#include "util_env.hpp"
#include "util_win32_compat.h"
#include <atomic>
#include <chrono>

#define ASYNC_ENCODING 1

namespace dxmt {

void *
CommandChunk::allocate_cpu_heap(size_t size, size_t alignment) {
  return queue->AllocateCommandData(size, alignment);
}

CommandQueue::CommandQueue(WMT::Device device) :
    encodeThread([this]() { this->EncodingThread(); }),
    finishThread([this]() { this->WaitForFinishThread(); }),
    device(device),
    commandQueue(device.newCommandQueue(kCommandChunkCount)),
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

  std::string count = env::getEnvVar("DXMT_CAPTURE_FRAME_COUNT");
  if (!count.empty()) {
    try {
      capture_state.setFramesPerCapture(std::stoull(count));
    } catch (const std::invalid_argument &) {
    }
  }
  std::string env = env::getEnvVar("DXMT_CAPTURE_FRAME");

  if (!env.empty()) {
    try {
      capture_state.scheduleNextFrameCapture(std::stoull(env));
    } catch (const std::invalid_argument &) {
    }
  }
}

CommandQueue::~CommandQueue() {
  TRACE("Destructing command queue");
  stopped.store(true);
  ready_for_encode++;
  ready_for_encode.notify_one();
  ready_for_commit++;
  ready_for_commit.notify_one();
  SharedEventListener_destroy(shared_event_listener);
  encodeThread.join();
  finishThread.join();
  for (unsigned i = 0; i < kCommandChunkCount; i++) {
    auto &chunk = chunks[i];
    chunk.reset();
  };
  event_listener_thread.join();
  TRACE("Destructed command queue");
}

void
CommandQueue::CommitCurrentChunk() {
  auto chunk_id = ready_for_encode.load(std::memory_order_relaxed);
  auto &chunk = chunks[chunk_id % kCommandChunkCount];
  chunk.chunk_id = chunk_id;
  chunk.chunk_event_id = GetNextEventSeqId();
  chunk.frame_ = frame_count;
  chunk.resource_initializer_event_id = initializer.flushToWait();
  auto& statistics = CurrentFrameStatistics();
  statistics.command_buffer_count++;
#if ASYNC_ENCODING
  ready_for_encode.fetch_add(1, std::memory_order_release);
  ready_for_encode.notify_one();

  auto t0 = clock::now();
  {
    OwnershipWaitDiagnostics::Scope timing(ownership_diagnostics.get(), OwnershipWaitDiagnostics::ChunkCapacity);
    chunk_ongoing.wait(kCommandChunkCount - 1, std::memory_order_acquire);
  }
  chunk_ongoing.fetch_add(1, std::memory_order_relaxed);
  auto t1 = clock::now();
  statistics.commit_interval += (t1 - t0);

#else
  CommitChunkInternal(chunk, ready_for_encode.fetch_add(1, std::memory_order_relaxed));
#endif

  cpu_command_allocator.free_blocks(cpu_coherent.signaledValue());
}

void
CommandQueue::CommitChunkInternal(CommandChunk &chunk, uint64_t seq) {

  auto pool = WMT::MakeAutoreleasePool();

  switch (capture_state.getNextAction(chunk.frame_)) {
  case CaptureState::NextAction::StartCapture: {
    WMTCaptureInfo info;
    auto capture_mgr = WMT::CaptureManager::sharedCaptureManager();
    info.capture_object = device;
    info.destination = WMTCaptureDestinationGPUTraceDocument;
    char filename[1024];
    std::time_t now;
    std::time(&now);
    std::strftime(filename, 1024, "_%H'%M'%S_%m-%d-%y.gputrace", std::localtime(&now));
    auto fileUrl = env::getUnixPath(env::getExeBaseName() + "_F." + std::to_string(chunk.frame_) + filename);
    WARN("A new capture will be saved to ", fileUrl);
    info.output_url.set(fileUrl.c_str());

    capture_mgr.startCapture(info);
    break;
  }
  case CaptureState::NextAction::StopCapture: {
    auto capture_mgr = WMT::CaptureManager::sharedCaptureManager();
    capture_mgr.stopCapture();
    break;
  }
  case CaptureState::NextAction::Nothing: {
    if (capture_state.shouldCaptureNextFrame()) {
      capture_state.scheduleNextFrameCapture(chunk.frame_ + 1);
    }
    break;
  }
  }

  auto cmdbuf = commandQueue.commandBuffer();
  chunk.attached_cmdbuf = cmdbuf;
  if (chunk.resource_initializer_event_id) {
    cmdbuf.encodeWaitForEvent(initializer.event(), chunk.resource_initializer_event_id);
  }
  chunk.encode(chunk.attached_cmdbuf, this->argument_encoding_ctx);
  cmdbuf.commit();

  ready_for_commit.fetch_add(1, std::memory_order_release);
  ready_for_commit.notify_one();
}

void
RequestPixelFormatViewUpgrade(CommandQueue *queue, Texture *texture) {
  queue->requestPixelFormatViewUpgrade(texture);
}

void
ApplyPixelFormatViewUpgrades(CommandQueue *queue, ArgumentEncodingContext &enc) {
  queue->applyPixelFormatViewUpgrades(enc);
}

void
CommandQueue::applyPixelFormatViewUpgrades(ArgumentEncodingContext &enc) {
  std::vector<Rc<Texture>> pending;
  {
    std::lock_guard<dxmt::mutex> lock(pfv_upgrade_mutex_);
    if (pfv_upgrade_pending_.empty())
      return;
    pending.swap(pfv_upgrade_pending_);
  }
  for (auto &texture : pending) {
    if (!texture->addPixelFormatViewUsage())
      continue;
    if(tbdrAuditDetailRow())tbdrAuditLog("pfv_upgrade resource=%p width=%u height=%u samples=%u format=%u",texture.ptr(),texture->width(),texture->height(),texture->sampleCount(),unsigned(texture->pixelFormat()));
    auto old = texture->current();
    auto flags = old->flags();
    // the copy writes it, so it must be tracked like any other write
    flags.clr(TextureAllocationFlag::GpuReadonly);
    auto fresh = texture->allocate(flags);
    unsigned levels = texture->miplevelCount();
    unsigned slices = texture->textureType() == WMTTextureType3D ? 1 : texture->arrayLength();
    enc.startBlitPass();
    std::vector<WMT::Texture> sources;
    sources.reserve(levels * slices);
    for (unsigned slice = 0; slice < slices; slice++)
      for (unsigned level = 0; level < levels; level++)
        sources.push_back(enc.access(texture, level, slice, ResourceAccess::Read));
    auto _ = texture->rename(std::move(fresh));
    for (unsigned slice = 0; slice < slices; slice++) {
      for (unsigned level = 0; level < levels; level++) {
        auto dst = enc.access(texture, level, slice, ResourceAccess::Write);
        auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_texture>();
        cmd.type = WMTBlitCommandCopyFromTextureToTexture;
        cmd.src = sources[slice * levels + level];
        cmd.src_slice = slice;
        cmd.src_level = level;
        cmd.src_origin = {0, 0, 0};
        cmd.src_size = {
            std::max(texture->width() >> level, 1u), std::max(texture->height() >> level, 1u),
            std::max(texture->depth() >> level, 1u)
        };
        cmd.dst = dst;
        cmd.dst_slice = slice;
        cmd.dst_level = level;
        cmd.dst_origin = {0, 0, 0};
      }
    }
    enc.endPass();
    WARN("PixelFormatView added on demand: ", texture->width(), "x", texture->height(), " samples=",
         texture->sampleCount(), " format=", (uint32_t)texture->pixelFormat());
  }
}

uint32_t
CommandQueue::EncodingThread() {
#if ASYNC_ENCODING
  env::setThreadName("dxmt-encode-thread");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  uint64_t internal_seq = 1;
  while (!stopped.load()) {
    ready_for_encode.wait(internal_seq, std::memory_order_acquire);
    if (stopped.load())
      break;
    // perform...
    auto &chunk = chunks[internal_seq % kCommandChunkCount];
    CommitChunkInternal(chunk, internal_seq);
    internal_seq++;
  }
  TRACE("encoder thread gracefully terminates");
#endif
  return 0;
}

// DXMT_GPU_DIAGNOSTICS=1 (see also winemetal_unix.c): poll the frame's command buffer instead of
// blocking on it, and log the frame number if it is still unfinished 1, 2, 4, 8... seconds after
// this thread started waiting. The command buffer address matches the DXMT_GPU_WATCHDOG lines.
bool
CommandQueue::GpuDiagnosticsEnabled() {
  static const bool enabled = env::getEnvVar("DXMT_GPU_DIAGNOSTICS") == "1";
  return enabled;
}

void
CommandQueue::WaitWithWatchdog(CommandChunk &chunk) {
  auto start = std::chrono::steady_clock::now();
  double next_report = 1.0;
  bool reported = false;
  while (chunk.attached_cmdbuf.status() <= WMTCommandBufferStatusScheduled) {
    if (stopped.load()) {
      chunk.attached_cmdbuf.waitUntilCompleted();
      break;
    }
    Sleep(1);
    double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (waited >= next_report) {
      ERR("GPU watchdog: frame ", chunk.frame_, " (command buffer 0x", std::hex, chunk.attached_cmdbuf.handle,
          std::dec, ") unfinished after ", waited, " s, status ", unsigned(chunk.attached_cmdbuf.status()));
      while (next_report <= waited)
        next_report *= 2;
      reported = true;
    }
  }
  if (reported) {
    double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    ERR("GPU watchdog: frame ", chunk.frame_, " finished after ", waited, " s, status ",
        unsigned(chunk.attached_cmdbuf.status()));
  }
}

uint32_t
CommandQueue::WaitForFinishThread() {
  env::setThreadName("dxmt-finish-thread");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  uint64_t internal_seq = 1;
  while (!stopped.load()) {
    ready_for_commit.wait(internal_seq, std::memory_order_acquire);
    if (stopped.load())
      break;
    auto &chunk = chunks[internal_seq % kCommandChunkCount];
    if (chunk.attached_cmdbuf.status() <= WMTCommandBufferStatusScheduled) {
      if (GpuDiagnosticsEnabled())
        WaitWithWatchdog(chunk);
      else
        chunk.attached_cmdbuf.waitUntilCompleted();
    }
    if (chunk.attached_cmdbuf.status() == WMTCommandBufferStatusError) {
      ERR("Device error at frame ", chunk.frame_, ": ", chunk.attached_cmdbuf.error().description().getUTF8String());
    }
    if (auto logs = chunk.attached_cmdbuf.logs()) {
      for (auto &log : logs.elements()) {
        ERR("Frame ", chunk.frame_, ": ", log.description().getUTF8String());
      }
    }

    if(chunk.audit.active){
      auto &a=chunk.audit;
      tbdrAuditLog("cb queue=%p seq=%llu frame=%llu gpu_start_ns=%llu gpu_end_ns=%llu status=%u init_wait=%u render_before=%llu render_after=%llu clear_before=%llu clear_after=%llu resolve_before=%llu resolve_after=%llu compute=%llu blit=%llu temporal=%llu present=%llu mapped_render=%llu read_ordinary=%llu read_capable=%llu read_mask_draws=%llu read_mask_kept=%llu read_mask_pruned=%llu read_mask_mixed=%llu read_mask_fallback=%llu signals=%llu waits=%llu timestamps=%llu fence_waits=%llu load_proxy=%llu store_proxy=%llu resolve_proxy=%llu shaderwrite_proxy=%llu pfv_proxy=%llu unknown_formats=%llu reject_map=%llu reject_layout=%llu reject_argbuf=%llu reject_attachment=%llu reject_action=%llu reject_dependency=%llu blit_ops=%llu texture_copies=%llu buffer_copies=%llu prepare_ms=%.6f encode_ms=%.6f",
        this,(unsigned long long)chunk.chunk_id,(unsigned long long)chunk.frame_,
        (unsigned long long)chunk.attached_cmdbuf.gpuStartTime(),(unsigned long long)chunk.attached_cmdbuf.gpuEndTime(),
        unsigned(chunk.attached_cmdbuf.status()),unsigned(chunk.resource_initializer_event_id!=0),
        a.render_before,a.render_after,a.clear_before,a.clear_after,a.resolve_before,a.resolve_after,a.compute,a.blit,a.temporal,a.present,a.mapped_render,a.read_ordinary,a.read_capable,a.read_mask_draws,a.read_mask_kept,a.read_mask_pruned,a.read_mask_mixed,a.read_mask_fallback,
        a.signals,a.waits,a.timestamps,a.fence_waits,a.load_proxy,a.store_proxy,a.resolve_proxy,a.shaderwrite_proxy,a.pfv_proxy,a.unknown_formats,
        a.merge_map,a.merge_layout,a.merge_argbuf,a.merge_attachment,a.merge_action,a.merge_dependency,a.blit_ops,a.texture_copies,a.buffer_copies,a.prepare_ms,a.encode_ms);
    }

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

} // namespace dxmt
