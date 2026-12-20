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

#include "dxmt_context.hpp"
#include "dxmt_native_interop.h"
#include <mutex>
#include "util_env.hpp"
#include <string>
#include <cstdio>
#include <algorithm>
#include "Metal.hpp"
#include "dxmt_command_queue.hpp"
#include "dxmt_deptrack.hpp"
#include "dxmt_format.hpp"
#include "dxmt_occlusion_query.hpp"
#include "dxmt_presenter.hpp"
#include "wsi_platform.hpp"
#include <cstdint>
#include <cfloat>

namespace dxmt {

ArgumentEncodingContext::ArgumentEncodingContext(CommandQueue &queue, WMT::Device device, InternalCommandLibrary &lib) :
    device_(device),
    lib(lib),
    emulated_cmd(device, lib, *this),
    clear_rt_cmd(device, *this),
    blit_depth_stencil_cmd(device, lib, *this),
    rate_map_unwarp_cmd(device, lib, *this),
    clear_uav_cmd(device, *this),
    mv_scale_cmd(device, lib, *this),
    tile_barrier_cmd(device, lib, *this),
    timestamp_state_(device),
    queue_(queue) {
  dummy_sampler_info_.support_argument_buffers = true;
  dummy_sampler_info_.border_color = WMTSamplerBorderColorTransparentBlack;
  dummy_sampler_info_.compare_function = WMTCompareFunctionNever;
  dummy_sampler_info_.normalized_coords = true;
  dummy_sampler_info_.r_address_mode = WMTSamplerAddressModeClampToEdge;
  dummy_sampler_info_.s_address_mode = WMTSamplerAddressModeClampToEdge;
  dummy_sampler_info_.t_address_mode = WMTSamplerAddressModeClampToEdge;
  dummy_sampler_info_.min_filter = WMTSamplerMinMagFilterNearest;
  dummy_sampler_info_.mag_filter = WMTSamplerMinMagFilterNearest;
  dummy_sampler_info_.mip_filter = WMTSamplerMipFilterNotMipmapped;
  dummy_sampler_info_.lod_min_clamp = 0.0f;
  dummy_sampler_info_.lod_max_clamp = FLT_MAX;
  dummy_sampler_info_.max_anisotroy = 1;
  dummy_sampler_info_.lod_average = false;
  dummy_sampler_ = device.newSamplerState(dummy_sampler_info_);
  dummy_cbuffer_host_ = wsi::aligned_malloc(65536, DXMT_PAGE_SIZE);
  dummy_cbuffer_info_.length = 65536;
  dummy_cbuffer_info_.memory.set(dummy_cbuffer_host_);
  dummy_cbuffer_info_.options = WMTResourceOptionCPUCacheModeWriteCombined | WMTResourceStorageModeShared |
                                WMTResourceHazardTrackingModeUntracked;
  dummy_cbuffer_ = device.newBuffer(dummy_cbuffer_info_);
  std::memset(dummy_cbuffer_info_.memory.get(), 0, 65536);
  cpu_buffer_chunks_.emplace_back();
  barrier_event_ = device_.newEvent();
  for (unsigned i = 0; i < kParityLane; i++) {
    fence_pool_[i] = device.newFence();
  }
};

ArgumentEncodingContext::~ArgumentEncodingContext() {
  wsi::aligned_free(dummy_cbuffer_host_);
};

template void ArgumentEncodingContext::encodeVertexBuffers<PipelineKind::Ordinary>(uint32_t slot_mask, uint64_t argument_buffer_offset);
template void ArgumentEncodingContext::encodeVertexBuffers<PipelineKind::Tessellation>(uint32_t slot_mask, uint64_t argument_buffer_offset);
template void ArgumentEncodingContext::encodeVertexBuffers<PipelineKind::Geometry>(uint32_t slot_mask, uint64_t argument_buffer_offset);

template <PipelineKind kind>
void
ArgumentEncodingContext::encodeVertexBuffers(uint32_t slot_mask, uint64_t offset) {
  struct VERTEX_BUFFER_ENTRY {
    uint64_t buffer_handle;
    uint32_t stride;
    uint32_t length;
  };
  uint32_t max_slot = 32 - __builtin_clz(slot_mask);

  VERTEX_BUFFER_ENTRY *entries = getMappedArgumentBuffer<VERTEX_BUFFER_ENTRY>(offset);

  for (unsigned slot = 0, index = 0; slot < max_slot; slot++) {
    if (!(slot_mask & (1 << slot)))
      continue;
    auto &state = vbuf_[slot];
    auto &buffer = state.buffer;
    if (!buffer.ptr()) {
      entries[index].buffer_handle = 0;
      entries[index].stride = 0;
      entries[index++].length = 0;
      continue;
    }
    auto valid_length = buffer->length() > state.offset ? buffer->length() - state.offset : 0;
    auto [buffer_alloc, buffer_offset] =
        access<PipelineStage::Vertex>(buffer, state.offset, valid_length, ResourceAccess::Read);
    entries[index].buffer_handle = buffer_alloc->gpuAddress() + buffer_offset + state.offset;
    entries[index].stride = state.stride;
    entries[index++].length = valid_length;
    // FIXME: did we intended to use the whole buffer?
    makeResident<PipelineStage::Vertex, kind>(buffer.ptr());
  };
  {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_VERTEX_BUFFER;
    if constexpr (kind == PipelineKind::Geometry || kind == PipelineKind::Tessellation)
      cmd.type = WMTRenderCommandSetObjectBufferOffset;
    else
      cmd.type = WMTRenderCommandSetVertexBufferOffset;
  }
}
struct SO_BUFFER_ENTRY {
  uint64_t buffer_handle;
  uint64_t counter_handle;
};

template <>
void
ArgumentEncodingContext::encodeStreamOutputBuffers<PipelineKind::Ordinary>(uint64_t offset) {

  SO_BUFFER_ENTRY *entries = getMappedArgumentBuffer<SO_BUFFER_ENTRY>(offset);

  for (unsigned slot = 0; slot < kStreamOutputSlots; slot++) {
    auto &state = so_[slot];
    auto &buffer = state.buffer;
    if (!buffer.ptr()) {
      entries[slot].buffer_handle = 0;
      entries[slot].counter_handle = 0;
      continue;
    }
    auto [buffer_alloc, buffer_offset] = access<PipelineStage::Vertex>(buffer, state.offset, 0, ResourceAccess::Write);
    entries[slot].buffer_handle = buffer_alloc->gpuAddress() + buffer_offset + state.offset;
    entries[slot].counter_handle = 0; // TODO(stream-output): counter & buffer_filled_size
    makeResident<PipelineStage::Vertex, PipelineKind::Ordinary>(buffer.ptr(), false, true);
  };
  {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_STREAM_OUTPUT0;
    cmd.type = WMTRenderCommandSetVertexBufferOffset;
  }

  currentRenderEncoder()->use_emulated_so = 1;
}

template <>
void
ArgumentEncodingContext::encodeStreamOutputBuffers<PipelineKind::Tessellation>(uint64_t offset) {
  ERR("unimplemented stream output from tessellation pipeline");
}
template <>
void
ArgumentEncodingContext::encodeStreamOutputBuffers<PipelineKind::Geometry>(uint64_t offset) {
  ERR("unimplemented stream output from geometry pipeline");
}

template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Vertex, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Pixel, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Vertex, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Pixel, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Hull, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Domain, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Compute, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Vertex, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Geometry, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Pixel, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);

template <PipelineStage stage, PipelineKind kind>
void
ArgumentEncodingContext::encodeConstantBuffers(const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT * constant_buffers, uint64_t offset) {
  uint64_t *encoded_buffer = getMappedArgumentBuffer<uint64_t, stage == PipelineStage::Compute>(offset);

  for (unsigned i = 0; i < reflection->NumConstantBuffers; i++) {
    auto &arg = constant_buffers[i];
    auto slot = 14 * unsigned(stage) + arg.SM50BindingSlot;
    switch (arg.Type) {
    case SM50BindingType::ConstantBuffer: {
      auto &cbuf = cbuf_[slot];
      if (!cbuf.buffer.ptr()) {
        encoded_buffer[arg.StructurePtrOffset] = dummy_cbuffer_info_.gpu_address;
        makeResident<stage, kind>(dummy_cbuffer_, GetResidencyMask<kind>(stage, true, false));
        continue;
      }
      auto argbuf = cbuf.buffer;
      auto valid_length = argbuf->length() > cbuf.offset ? argbuf->length() - cbuf.offset : 0;
      auto [argbuf_alloc, argbuf_offset] = access<stage>(argbuf, cbuf.offset, valid_length, ResourceAccess::Read);
      encoded_buffer[arg.StructurePtrOffset] = argbuf_alloc->gpuAddress() + argbuf_offset + cbuf.offset;
      makeResident<stage, kind>(argbuf.ptr());
      break;
    }
    default:
      DXMT_UNREACHABLE
    }
  }

  if constexpr (stage == PipelineStage::Compute) {
    auto &cmd = encodeComputeCommand<wmtcmd_compute_setbufferoffset>();
    cmd.type = WMTComputeCommandSetBufferOffset;
    cmd.offset = getFinalArgumentBufferOffset<true>(offset);
    cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER;
  } else {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER;
    if constexpr (stage == PipelineStage::Vertex) {
      if constexpr (kind == PipelineKind::Geometry)
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
      else if constexpr (kind == PipelineKind::Tessellation) {
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
        cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER2;
      } else
        cmd.type = WMTRenderCommandSetVertexBufferOffset;
    } else if constexpr (stage == PipelineStage::Pixel) {
      cmd.type = WMTRenderCommandSetFragmentBufferOffset;
    } else if constexpr (stage == PipelineStage::Hull) {
      cmd.type = WMTRenderCommandSetObjectBufferOffset;
    } else if constexpr (stage == PipelineStage::Domain) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else if constexpr (stage == PipelineStage::Geometry) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else {
      assert(0 && "Not implemented or unreachable");
    }
  }
};

template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Vertex, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Pixel, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Vertex, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Pixel, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Hull, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Domain, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Compute, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Vertex, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Geometry, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Pixel, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);

static bool rateMapLayoutPass(const RenderEncoderData *data);

inline uint64_t
TextureMetadata(uint32_t array_length, float min_lod) {
  return ((uint64_t)array_length << 32) | (uint64_t)std::bit_cast<uint32_t>(min_lod);
}

template <PipelineStage stage, PipelineKind kind>
void
ArgumentEncodingContext::encodeShaderResources(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t offset
) {
  auto BindingCount = reflection->NumArguments;
  uint64_t *encoded_buffer = getMappedArgumentBuffer<uint64_t, stage == PipelineStage::Compute>(offset);

  auto &UAVBindingSet = stage == PipelineStage::Compute ? cs_uav_ : om_uav_;

  for (unsigned i = 0; i < BindingCount; i++) {
    auto &arg = arguments[i];
    switch (arg.Type) {
    case SM50BindingType::ConstantBuffer: {
      DXMT_UNREACHABLE
    }
    case SM50BindingType::Sampler: {
      auto slot = 16 * unsigned(stage) + arg.SM50BindingSlot;
      auto &sampler = sampler_[slot].sampler;
      if (!sampler) {
        encoded_buffer[arg.StructurePtrOffset] = dummy_sampler_info_.gpu_resource_id;
        encoded_buffer[arg.StructurePtrOffset + 1] = dummy_sampler_info_.gpu_resource_id;
        encoded_buffer[arg.StructurePtrOffset + 2] = (uint64_t)std::bit_cast<uint32_t>(0.0f);
        break;
      }
      encoded_buffer[arg.StructurePtrOffset] = sampler->sampler_state_handle;
      encoded_buffer[arg.StructurePtrOffset + 1] = sampler->sampler_state_cube_handle;
      encoded_buffer[arg.StructurePtrOffset + 2] = (uint64_t)std::bit_cast<uint32_t>(sampler->lod_bias);
      break;
    }
    case SM50BindingType::SRV: {
      if constexpr (stage == PipelineStage::Pixel) {
        static const bool resource_mask_enabled = env::getEnvVar("DXMT_RATE_MAP_RESOURCE_READ") == "1";
        if (resource_mask_enabled && arg.SM50BindingSlot < 128)
          currentRenderEncoder()->current_read_slots[arg.SM50BindingSlot / 32] &= ~(1u << (arg.SM50BindingSlot % 32));
      }
      auto slot = 128 * unsigned(stage) + arg.SM50BindingSlot;
      auto &srv = resview_[slot];

      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_BUFFER) {
        if (srv.buffer.ptr()) {
          auto [srv_alloc, offset] = access<stage>(srv.buffer, srv.slice.byteOffset, srv.slice.byteLength, ResourceAccess::Read);
          encoded_buffer[arg.StructurePtrOffset] = srv_alloc->gpuAddress() + offset + srv.slice.byteOffset;
          encoded_buffer[arg.StructurePtrOffset + 1] = srv.slice.byteLength;
          makeResident<stage, kind>(srv.buffer.ptr());
        } else {
          encoded_buffer[arg.StructurePtrOffset] = 0;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
        }
      } else if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE) {
        if (srv.buffer.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET);
          auto [view, offset] = access<stage>(srv.buffer, srv.viewId, ResourceAccess::Read);
          encoded_buffer[arg.StructurePtrOffset] = view.gpu_resource_id;
          encoded_buffer[arg.StructurePtrOffset + 1] =
              ((uint64_t)srv.slice.elementCount << 32) | (uint64_t)(srv.slice.firstElement + offset);
          makeResident<stage, kind>(srv.buffer.ptr(), srv.viewId);
        } else if (srv.texture.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP);
          auto viewIdChecked = srv.texture->checkViewUseArray(srv.viewId, arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY);
          auto &bound_view = access<stage>(srv.texture, viewIdChecked, ResourceAccess::Read);
          encoded_buffer[arg.StructurePtrOffset] = bound_view.gpuResourceID;
          if (tbdr_audit.active && stage == PipelineStage::Pixel && tbdrAuditDetailRow())
            tbdrAuditLog("srv encoder=%llu frame=%llu stage=%u slot=%u resource=%p allocation=%p native=%llx view=%u",
              (unsigned long long)currentRenderEncoder()->id, (unsigned long long)currentFrameId(),
              unsigned(stage), unsigned(arg.SM50BindingSlot), srv.texture.ptr(), bound_view.allocation,
              (unsigned long long)bound_view.texture.handle, unsigned(viewIdChecked));
          uint32_t array_length = srv.texture->arrayLength(viewIdChecked);
          if ((stage == PipelineStage::Pixel || stage == PipelineStage::Compute) && srv.texture->rate_map_layout) {
            // Two read layouts per pass: gaze foveation makes a new map as the gaze moves, so a
            // pass can read this frame's target and one rendered under an earlier map (a
            // temporal history). A third stays untranslated.
            auto &read = stage == PipelineStage::Compute ? static_cast<ComputeEncoderData *>(encoder_current)->rate_map_read
                                                         : currentRenderEncoder()->rate_map_read;
            auto &read2 = stage == PipelineStage::Compute ? static_cast<ComputeEncoderData *>(encoder_current)->rate_map_read2
                                                          : currentRenderEncoder()->rate_map_read2;
            if (!read)
              read = srv.texture->rate_map_layout;
            else if (!read2 && read.handle != srv.texture->rate_map_layout.handle)
              read2 = srv.texture->rate_map_layout;
            static const unsigned long warp_debug = std::strtoul(env::getEnvVar("DXMT_STAY_WARPED_DEBUG").c_str(), nullptr, 10);
            if (read.handle == srv.texture->rate_map_layout.handle && !(warp_debug & 2)) {
              array_length |= 0x80000000u;
              // Same layout as this mapped pass: own-pixel loads need no translation.
              if (stage == PipelineStage::Pixel && !(warp_debug & 5)) {
                auto render = currentRenderEncoder();
                if (!render->base_foveation_target && rateMapLayoutPass(render) &&
                    render->rate_map_positions.handle == srv.texture->rate_map_layout.handle)
                  array_length |= 0x40000000u;
              }
            }
            else if (read2.handle == srv.texture->rate_map_layout.handle && !(warp_debug & 2))
              array_length |= 0xa0000000u;
            else if (read.handle != srv.texture->rate_map_layout.handle && read2.handle != srv.texture->rate_map_layout.handle)
              WARN("Rate-map read: third layout in one pass left untranslated");
            if (sceneTraceEnabled())
              sceneTrace("rate_map_read encoder=%llu stage=%u slot=%u translated=%u", (unsigned long long)encoder_current->id,
                         unsigned(stage), unsigned(arg.SM50BindingSlot), unsigned(array_length >> 31));
          }
          if constexpr (stage == PipelineStage::Pixel) {
            static const bool resource_mask_enabled = env::getEnvVar("DXMT_RATE_MAP_RESOURCE_READ") == "1";
            if (resource_mask_enabled && arg.SM50BindingSlot < 128 && (array_length & 0x80000000u))
              currentRenderEncoder()->current_read_slots[arg.SM50BindingSlot / 32] |= 1u << (arg.SM50BindingSlot % 32);
          }
          encoded_buffer[arg.StructurePtrOffset + 1] = TextureMetadata(array_length, 0);
          if (layoutAuditFrame(currentFrameId()))
            layoutAudit("bind frame=%llu encoder=%llu stage=%u kind=srv slot=%u resource=%p layout=%u translated=%u", (unsigned long long)currentFrameId(),
                        (unsigned long long)(encoder_current ? encoder_current->id : 0), unsigned(stage), unsigned(arg.SM50BindingSlot), srv.texture.ptr(),
                        unsigned(bool(srv.texture->rate_map_layout)), unsigned(array_length >> 30));
          makeResident<stage, kind>(srv.texture.ptr(), viewIdChecked);
        } else {
          encoded_buffer[arg.StructurePtrOffset] = 0;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
        }
      }
      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER) {
        assert(0 && "srv can not have counter associated");
      }
      break;
    }
    case SM50BindingType::UAV: {
      auto &uav = UAVBindingSet[arg.SM50BindingSlot];
      bool read = (arg.Flags >> 10) & 1, write = (arg.Flags >> 10) & 2;
      int access_flags =  ((arg.Flags >> 10) & 3) | ResourceAccess::UAV;

      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_BUFFER) {
        if (uav.buffer.ptr()) {
          auto [uav_alloc, offset] = access<stage>(uav.buffer, uav.slice.byteOffset, uav.slice.byteLength, access_flags);
          encoded_buffer[arg.StructurePtrOffset] = uav_alloc->gpuAddress() + offset + uav.slice.byteOffset;
          encoded_buffer[arg.StructurePtrOffset + 1] = uav.slice.byteLength;
          makeResident<stage, kind>(uav.buffer.ptr(), read, write);
        } else {
          encoded_buffer[arg.StructurePtrOffset] = 0;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
        }
      } else if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE) {
        if (uav.buffer.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET);
          auto [view, offset] = access<stage>(uav.buffer, uav.viewId, access_flags);
          encoded_buffer[arg.StructurePtrOffset] = view.gpu_resource_id;
          encoded_buffer[arg.StructurePtrOffset + 1] =
              ((uint64_t)uav.slice.elementCount << 32) | (uint64_t)(uav.slice.firstElement + offset);
          makeResident<stage, kind>(uav.buffer.ptr(), uav.viewId, read, write);
        } else if (uav.texture.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP);
          auto viewIdChecked = uav.texture->checkViewUseArray(uav.viewId, arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY);
          encoded_buffer[arg.StructurePtrOffset] = access<stage>(uav.texture, viewIdChecked, access_flags).gpuResourceID;
          encoded_buffer[arg.StructurePtrOffset + 1] = TextureMetadata(uav.texture->arrayLength(viewIdChecked), 0);
          if (layoutAuditFrame(currentFrameId()))
            layoutAudit("bind frame=%llu encoder=%llu stage=%u kind=uav slot=%u resource=%p write=%u layout=%u", (unsigned long long)currentFrameId(),
                        (unsigned long long)(encoder_current ? encoder_current->id : 0), unsigned(stage), unsigned(arg.SM50BindingSlot), uav.texture.ptr(),
                        unsigned(write), unsigned(bool(uav.texture->rate_map_layout)));
          // A shader writes UAVs at logical coordinates (SV_Position is translated in a mapped
          // pass, and compute has no map), so what it writes is in ordinary layout. A layout
          // tag left from an earlier mapped render pass would send later reads through the
          // map: UE4 under gaze foveation writes a 5600x2856 lighting target from compute,
          // and its stale tag sampled the wrong eye.
          if (write && uav.texture->rate_map_layout)
            uav.texture->rate_map_layout = {};
          makeResident<stage, kind>(uav.texture.ptr(), viewIdChecked, read, write);
        } else {
          encoded_buffer[arg.StructurePtrOffset] = 0;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
        }
      }
      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER) {
        if (uav.counter) {
          auto [counter_alloc, offset] = access<stage>(uav.counter);
          encoded_buffer[arg.StructurePtrOffset + 2] = counter_alloc->gpuAddress() + offset;
          makeResident<stage, kind>(uav.counter.ptr());
        } else {
          /*
           * potentially cause gpu pagefault, even providing a dummy buffer doesn't improve since the returned
           * counter value is likely to be used as an index to another read/write operation.
           */
          encoded_buffer[arg.StructurePtrOffset + 2] = 0;
        }
      }
      break;
    }
    }
  }

  if constexpr (stage == PipelineStage::Compute) {
    auto &cmd = encodeComputeCommand<wmtcmd_compute_setbufferoffset>();
    cmd.type = WMTComputeCommandSetBufferOffset;
    cmd.offset = getFinalArgumentBufferOffset<true>(offset);
    cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE;
  } else {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE;
    if constexpr (stage == PipelineStage::Vertex) {
      if constexpr (kind == PipelineKind::Geometry)
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
      else if constexpr (kind == PipelineKind::Tessellation) {
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
        cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE2;
      } else
        cmd.type = WMTRenderCommandSetVertexBufferOffset;
    } else if constexpr (stage == PipelineStage::Pixel) {
      cmd.type = WMTRenderCommandSetFragmentBufferOffset;
    } else if constexpr (stage == PipelineStage::Hull) {
      cmd.type = WMTRenderCommandSetObjectBufferOffset;
    } else if constexpr (stage == PipelineStage::Domain) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else if constexpr (stage == PipelineStage::Geometry) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else {
      assert(0 && "Not implemented or unreachable");
    }
  }
}

CounterAllocation *
ArgumentEncodingContext::getCounterAllocation(Rc<Counter> const &counter) {
  return queue_.counter_pool.getCurrentAllocation(counter);
}

void
ArgumentEncodingContext::retainAllocation(Allocation* allocation) {
  if (allocation->checkRetained(seq_id_))
    return;
  queue_.Retain(seq_id_, allocation);
}

void
ArgumentEncodingContext::clearColor(Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, WMTClearColor color) {
  assert(!encoder_current);
  auto encoder_info = allocate<ClearEncoderData>();
  encoder_info->type = EncoderType::Clear;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->clear_dsv = 0;
  encoder_info->color = color;
  SanitizeRTVClearColor(texture->pixelFormat(viewId), encoder_info->color);
  encoder_info->array_length = arrayLength;
  encoder_info->width = texture->width(viewId);
  encoder_info->height = texture->height(viewId);
  encoder_current = encoder_info;

  encoder_info->attachment = access(texture, viewId, ResourceAccess::Write);
  // Uniform contents read the same in any layout. Tagging them with the current map spares
  // a relayout when a mapped pass draws over the clear.
  static const bool rate_map_read = env::getEnvVar("DXMT_RATE_MAP_READ") == "1";
  if (rate_map_read && texture->miplevelCount() == 1 && texture->arrayLength() == 1 && texture->sampleCount() == 1)
    texture->rate_map_layout = rate_map_positions;

  currentFrameStatistics().clear_pass_count++;

  endPass();
}

void
ArgumentEncodingContext::clearDepthStencil(
    Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, unsigned flag, float depth, uint8_t stencil
) {
  assert(!encoder_current);
  auto encoder_info = allocate<ClearEncoderData>();
  encoder_info->type = EncoderType::Clear;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->clear_dsv = flag & DepthStencilPlanarFlags(texture->pixelFormat());
  encoder_info->depth_stencil = {depth, stencil};
  encoder_info->array_length = arrayLength;
  encoder_info->width = texture->width(viewId);
  encoder_info->height = texture->height(viewId);
  encoder_current = encoder_info;

  encoder_info->attachment = access(texture, viewId, ResourceAccess::Write);

  currentFrameStatistics().clear_pass_count++;
  
  endPass();
}

void
ArgumentEncodingContext::resolveTexture(
    Rc<Texture> &&src, TextureViewKey src_view, Rc<Texture> &&dst, TextureViewKey dst_view
) {
  assert(!encoder_current);
  auto encoder_info = allocate<ResolveEncoderData>();
  encoder_info->type = EncoderType::Resolve;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_current = encoder_info;

  encoder_info->src = access(src, src_view, ResourceAccess::Read);
  encoder_info->dst = access(dst, dst_view, ResourceAccess::Write);
  // A resolve is texel-for-texel, so the destination inherits the source's layout.
  dst->rate_map_layout = src->rate_map_layout;

  endPass();
};

void
ArgumentEncodingContext::resolveDepthTexture(
    Rc<Texture> &&src, TextureViewKey src_view, Rc<Texture> &&dst, TextureViewKey dst_view
) {
  assert(!encoder_current);
  auto encoder_info = allocate<ResolveEncoderData>();
  encoder_info->type = EncoderType::Resolve;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->is_depth = true;
  encoder_current = encoder_info;

  encoder_info->src = access(src, src_view, ResourceAccess::Read);
  encoder_info->dst = access(dst, dst_view, ResourceAccess::Write);
  dst->rate_map_layout = src->rate_map_layout;

  endPass();
};

void
ArgumentEncodingContext::present(Rc<Texture> &texture, Rc<Presenter> &presenter, double after, DXMTPresentMetadata metadata) {
  assert(!encoder_current);
  auto encoder_info = allocate<PresentData>();
  encoder_info->type = EncoderType::Present;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->presenter = presenter;
  encoder_info->after = after;
  encoder_info->metadata = metadata;

  encoder_current = encoder_info;
  encoder_info->backbuffer = access(texture, texture->fullView, ResourceAccess::Read).texture;
  endPass();
}

void
ArgumentEncodingContext::upscale(Rc<Texture> &texture, Rc<Texture> &upscaled, Rc<SpatialScaler> &scaler) {
  assert(!encoder_current);
  auto encoder_info = allocate<SpatialUpscaleData>();
  encoder_info->type = EncoderType::SpatialUpscale;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->scaler = scaler;

  encoder_current = encoder_info;
  encoder_info->backbuffer = access(texture, texture->fullView, ResourceAccess::Read).texture;
  encoder_info->upscaled = access(upscaled, upscaled->fullView, ResourceAccess::Write).texture;
  endPass();
}

void
ArgumentEncodingContext::upscaleTemporal(
    Rc<Texture> &input, Rc<Texture> &output, Rc<Texture> &depth, Rc<Texture> &motion_vector, TextureViewKey mvViewId,
    Rc<Texture> &exposure, Rc<TemporalScaler> &scaler, const WMTFXTemporalScalerProps &props
) {
  assert(!encoder_current);
  auto encoder_info = allocate<TemporalUpscaleData>();
  encoder_info->type = EncoderType::TemporalUpscale;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->scaler = scaler;
  encoder_info->props = props;

  encoder_current = encoder_info;
  encoder_info->input = access(input, input->fullView, ResourceAccess::Read).texture;
  encoder_info->depth = access(depth, depth->fullView, ResourceAccess::Read).texture;
  encoder_info->motion_vector = access(motion_vector, mvViewId, ResourceAccess::Read).texture;
  encoder_info->output = access(output, output->fullView, ResourceAccess::Write).texture;
  if (exposure) {
    encoder_info->exposure = access(exposure, exposure->fullView, ResourceAccess::Read).texture;
  }
  sceneTrace("upscale encoder=%llu input=%llx depth=%llx motion=%llx output=%llx content_width=%u content_height=%u",
      (unsigned long long)encoder_info->id, (unsigned long long)encoder_info->input.handle,
      (unsigned long long)encoder_info->depth.handle, (unsigned long long)encoder_info->motion_vector.handle,
      (unsigned long long)encoder_info->output.handle, props.input_content_width, props.input_content_height);
  endPass();
}

void
ArgumentEncodingContext::signalEvent(uint64_t value) {
  assert(!encoder_current);
  auto encoder_info = allocate<SignalEventData>();
  encoder_info->type = EncoderType::SignalEvent;
  encoder_info->id = ~0ull;
  encoder_info->event = queue_.event;
  encoder_info->value = value;

  encoder_current = encoder_info;
  endPass();
}

void
ArgumentEncodingContext::signalEvent(WMT::Reference<WMT::Event> &&event, uint64_t value) {
  assert(!encoder_current);
  auto encoder_info = allocate<SignalEventData>();
  encoder_info->type = EncoderType::SignalEvent;
  encoder_info->id = ~0ull;
  encoder_info->event = std::move(event);
  encoder_info->value = value;

  encoder_current = encoder_info;
  endPass();
}

void
ArgumentEncodingContext::waitEvent(WMT::Reference<WMT::Event> &&event, uint64_t value) {
  assert(!encoder_current);
  auto encoder_info = allocate<WaitForEventData>();
  encoder_info->type = EncoderType::WaitForEvent;
  encoder_info->id = ~0ull;
  encoder_info->event = std::move(event);
  encoder_info->value = value;

  encoder_current = encoder_info;
  endPass();
}

RenderEncoderData *
ArgumentEncodingContext::startRenderPass(
    uint8_t dsv_planar_flags, uint8_t dsv_readonly_flags, uint8_t render_target_count, uint64_t encoder_argbuf_size
) {
  assert(!encoder_current);
  auto encoder_info = allocate<RenderEncoderData>();
  encoder_info->type = EncoderType::Render;
  if (!stay_warped_ready) prepareStayWarped();
  if (rasterization_rate_map)
    encoder_info->rasterization_rate_map = rasterization_rate_map;
  encoder_info->rate_map_positions=rate_map_positions;
  encoder_info->rate_map_logical_size=rate_map_logical_size;
  encoder_info->encoder_id_vertex = nextEncoderId();
  encoder_info->fence_wait_vertex = {};
  encoder_info->fence_update_vertex = {encoder_info->encoder_id_vertex};
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->cmd_head.type = WMTRenderCommandNop;
  encoder_info->cmd_head.next.set(0);
  encoder_info->cmd_tail = (wmtcmd_base *)&encoder_info->cmd_head;
  encoder_info->dsv_planar_flags = dsv_planar_flags;
  encoder_info->dsv_readonly_flags = dsv_readonly_flags;
  encoder_info->render_target_count = render_target_count;
  auto [gpu_buffer_contents, gpu_buffer_, offset] = queue_.AllocateArgumentBuffer(seq_id_, encoder_argbuf_size);
  encoder_info->allocated_argbuf = gpu_buffer_;
  encoder_info->allocated_argbuf_offset = offset;
  encoder_info->allocated_argbuf_mapping = gpu_buffer_contents;
  encoder_current = encoder_info;

  currentFrameStatistics().render_pass_count++;

  vro_state_.beginEncoder();

  return encoder_info;
}

EncoderData *
ArgumentEncodingContext::startComputePass(uint64_t encoder_argbuf_size) {
  assert(!encoder_current);
  auto encoder_info = allocate<ComputeEncoderData>();
  encoder_info->type = EncoderType::Compute;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->cmd_head.type = WMTComputeCommandNop;
  encoder_info->cmd_head.next.set(0);
  encoder_info->cmd_tail = (wmtcmd_base *)&encoder_info->cmd_head;
  auto [gpu_buffer_contents, gpu_buffer_, offset] = queue_.AllocateArgumentBuffer(seq_id_, encoder_argbuf_size);
  encoder_info->allocated_argbuf = gpu_buffer_;
  encoder_info->allocated_argbuf_offset = offset;
  encoder_info->allocated_argbuf_mapping = gpu_buffer_contents;
  encoder_current = encoder_info;

  currentFrameStatistics().compute_pass_count++;

  return encoder_info;
}

EncoderData *
ArgumentEncodingContext::startBlitPass() {
  assert(!encoder_current);
  auto encoder_info = allocate<BlitEncoderData>();
  encoder_info->type = EncoderType::Blit;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->cmd_head.type = WMTBlitCommandNop;
  encoder_info->cmd_head.next.set(0);
  encoder_info->cmd_tail = (wmtcmd_base *)&encoder_info->cmd_head;
  encoder_current = encoder_info;

  currentFrameStatistics().blit_pass_count++;

  return encoder_info;
}

bool
ArgumentEncodingContext::prepareBaseFoveation(unsigned width, unsigned height) {
  if(base_foveation_hidden && width==base_foveation_size.width && height==base_foveation_size.height) return true;
  WMTBaseFoveation bundle={};
  MTLDevice_newBaseFoveation(device_.handle,width,height,base_foveation_pipeline.handle,&bundle);
  WMT::Reference<WMT::Object> map(bundle.map);
  WMT::Reference<WMT::Buffer> forward(bundle.forward);
  WMT::Reference<WMT::ComputePipelineState> pipeline(bundle.pipeline);
  WMTSize logical={};
  WMT::Reference<WMT::Buffer> inverse(map ? MTLDevice_rateMapInversePositions(device_.handle,map.handle,&logical) : 0);
  if(!map || !forward || !pipeline || !inverse) return false;
  // Full logical allocation in this first prototype; only the mapped physical region is shaded.
  WMTTextureInfo desc={};desc.width=width;desc.height=height;desc.depth=1;desc.array_length=1;
  desc.type=WMTTextureType2D;desc.pixel_format=WMTPixelFormatRGBA8Unorm;desc.mipmap_level_count=1;desc.sample_count=1;
  desc.usage=WMTTextureUsage(WMTTextureUsageRenderTarget|WMTTextureUsageShaderRead);
  desc.options=WMTResourceStorageModePrivate;
  Rc<Texture> hidden=new Texture(desc,device_);
  auto allocation=hidden->allocate(TextureAllocationFlag::GpuPrivate);
  if(!allocation || !allocation->texture()) return false;
  hidden->rename(std::move(allocation));
  base_foveation_map=std::move(map);base_foveation_forward=std::move(forward);
  base_foveation_inverse=std::move(inverse);base_foveation_pipeline=std::move(pipeline);
  base_foveation_hidden=std::move(hidden);base_foveation_size=logical;
  Logger::info(str::format("DXMT base foveation prepared logical=",width,"x",height,
      " physical=",bundle.physical_size.width,"x",bundle.physical_size.height));
  return true;
}

// DXMT_STAY_WARPED=WIDTHxHEIGHT: bind one fixed two-peak map for the whole session.
// Only passes of exactly that size that satisfy rateMapLayoutPass use it.
void
ArgumentEncodingContext::prepareStayWarped() {
  stay_warped_ready=true;
  auto size=env::getEnvVar("DXMT_STAY_WARPED");
  unsigned width=0,height=0,rate=50;
  if(size.empty() || std::sscanf(size.c_str(),"%ux%u",&width,&height)!=2 ||
      env::getEnvVar("DXMT_RATE_MAP_POSITION")!="1" || env::getEnvVar("DXMT_RATE_MAP_READ")!="1") return;
  if(auto value=env::getEnvVar("DXMT_STAY_WARPED_RATE");!value.empty()) rate=unsigned(std::strtod(value.c_str(),nullptr)*100+.5);
  WMT::Reference<WMT::Object> map(MTLDevice_newStereoRateMap(device_.handle,width,height,rate));
  WMTSize logical={};
  WMT::Reference<WMT::Buffer> positions(map ? MTLDevice_rateMapInversePositions(device_.handle,map.handle,&logical) : 0);
  if(!map || !positions || logical.width!=width || logical.height!=height) {
    Logger::warn("Stay-warped profile unavailable");return;
  }
  rasterization_rate_map=std::move(map);rate_map_positions=std::move(positions);rate_map_logical_size=logical;
  Logger::info(str::format("STAY_WARPED map ",width,"x",height," peripheral_rate=",rate,"%"));
}

// A render pass whose attachments end up in its rate map's physical layout.
// Depth/MSAA only under the explicit attachment diagnostic. depth_format is the depth
// texture's format when there is depth; stencil means stencil on that same texture.
static bool
rateMapLayoutPass(bool positions, bool excluded, unsigned targets, bool depth, bool stencil, WMTPixelFormat depth_format,
                  unsigned samples, unsigned layers, unsigned width, unsigned height, WMTSize logical) {
  static const bool attachment_probe=env::getEnvVar("DXMT_RATE_MAP_ATTACHMENT_PROBE")=="1";
  // The automatic stereo profile also maps multi-target and two-layer (one per eye)
  // passes and declines swapchain passes.
  static const bool stay_warped=!env::getEnvVar("DXMT_STAY_WARPED").empty();
  static const unsigned max_layers=[]{auto v=env::getEnvVar("DXMT_STAY_WARPED_LAYERS");return v.empty()?2u:unsigned(std::strtoul(v.c_str(),nullptr,10));}();
  const bool attachment_supported=(!depth && !stencil && samples==1) ||
      (attachment_probe && depth &&
       ((!stencil && depth_format==WMTPixelFormatDepth32Float) || (stencil && depth_format==WMTPixelFormatDepth32Float_Stencil8)) &&
       (samples==1 || samples==2 || samples==4 || (stay_warped && max_layers>1 && samples==8)));
  if(excluded) return false;
  return positions &&
      (targets==1 || (stay_warped && targets>1) || (attachment_probe && targets==0 && depth)) &&
      attachment_supported && layers<=(stay_warped ? max_layers : 1) && width==logical.width && height==logical.height;
}

static bool
rateMapLayoutPass(const RenderEncoderData *data) {
  const bool depth=bool(data->depth.attachment), stencil=bool(data->stencil.attachment);
  // Stencil maps only on the depth texture itself.
  if(stencil && data->stencil.attachment!=data->depth.attachment) return false;
  return rateMapLayoutPass(bool(data->rate_map_positions),data->rate_map_excluded,data->render_target_count,depth,stencil,
      depth?data->depth.attachment->allocation->descriptor->pixelFormat():WMTPixelFormatInvalid,
      data->tile_barrier_pso_key.raster_sample_count,data->render_target_array_length,
      data->render_target_width,data->render_target_height,data->rate_map_logical_size);
}

bool
ArgumentEncodingContext::willMapRenderPass(bool excluded, unsigned targets, bool depth, bool stencil, WMTPixelFormat depth_format,
                                           unsigned samples, unsigned layers, unsigned width, unsigned height) {
  if(!stay_warped_ready) prepareStayWarped();
  return rateMapLayoutPass(bool(rate_map_positions),excluded,targets,depth,stencil,depth_format,samples,layers,width,height,
                           rate_map_logical_size);
}

// Before a mapped pass loads a colour target holding another layout (ordinary, or an
// earlier gaze map's), rewrite it into the pass's layout, so that what the pass leaves
// undrawn or blends over is in the layout its tag will claim.
void
ArgumentEncodingContext::relayoutForMappedPass(const Rc<Texture> &target) {
  if(!rate_map_positions || target->rate_map_layout.handle==rate_map_positions.handle) return;
  const auto from=target->rate_map_layout.handle;
  bool done=rate_map_unwarp_cmd.relayout(target,rate_map_positions);
  if(layoutAuditFrame(currentFrameId()))
    layoutAudit("relayout frame=%llu resource=%p from=%p to=%p done=%u",(unsigned long long)currentFrameId(),target.ptr(),
                (void *)from,(void *)rate_map_positions.handle,unsigned(done));
}

// Stay-warped foveation: the busiest render-target sizes of the last completed frame,
// for DXMT_GUID_RATE_MAP_SCENE_SIZES on the device (d3d11_device.cpp).
namespace {
std::mutex scene_sizes_lock;
DXMT_RATE_MAP_SCENE_SIZES scene_sizes_published = {};
}
void
rateMapSceneSizes(DXMT_RATE_MAP_SCENE_SIZES *out) {
  std::lock_guard<std::mutex> lock(scene_sizes_lock);
  *out = scene_sizes_published;
}

void
ArgumentEncodingContext::countSceneSize(const RenderEncoderData *render) {
  static const bool enabled = !env::getEnvVar("DXMT_STAY_WARPED").empty();
  if (!enabled) return;
  if (frame_id_ != scene_sizes_frame_) {
    if (!scene_sizes_.empty()) {
      std::sort(scene_sizes_.begin(), scene_sizes_.end(), [](auto &a, auto &b) { return a.draws > b.draws; });
      DXMT_RATE_MAP_SCENE_SIZES out = {};
      out.frame = scene_sizes_frame_;
      for (unsigned i = 0; i < 4 && i < scene_sizes_.size(); ++i)
        out.sizes[i] = {scene_sizes_[i].width, scene_sizes_[i].height, scene_sizes_[i].draws, scene_sizes_[i].passes};
      std::lock_guard<std::mutex> lock(scene_sizes_lock);
      scene_sizes_published = out;
    }
    scene_sizes_.clear();
    scene_sizes_frame_ = frame_id_;
  }
  // The explicit depth/MSAA path can foveate multisampled scene targets too.
  // Omitting them here prevents the runtime-map provider from ever following
  // their size, even though the render pass itself supports the map.
  static const bool attachment_probe = env::getEnvVar("DXMT_RATE_MAP_ATTACHMENT_PROBE") == "1";
  if (render->render_target_count == 0 ||
      (render->tile_barrier_pso_key.raster_sample_count != 1 && !attachment_probe)) return;
  uint32_t draws = 0;
  for (auto cmd = reinterpret_cast<const wmtcmd_base *>(&render->cmd_head); cmd;
       cmd = reinterpret_cast<const wmtcmd_base *>(const_cast<WMTMemoryPointer &>(cmd->next).get()))
    if (cmd->type == WMTRenderCommandDraw || cmd->type == WMTRenderCommandDrawIndexed ||
        cmd->type == WMTRenderCommandDrawIndirect || cmd->type == WMTRenderCommandDrawIndexedIndirect)
      ++draws;
  if (!draws) return;
  for (auto &entry : scene_sizes_)
    if (entry.width == render->render_target_width && entry.height == render->render_target_height) {
      entry.draws += draws; ++entry.passes;
      return;
    }
  scene_sizes_.push_back({render->render_target_width, render->render_target_height, draws, 1});
}

void
ArgumentEncodingContext::endPass() {
  assert(encoder_current);
  Rc<Texture> base_target;
  uint64_t base_view=0;
  if(encoder_current->type==EncoderType::Render && encoder_last->type==EncoderType::Clear) {
    auto render=static_cast<RenderEncoderData *>(encoder_current);
    auto clear=static_cast<ClearEncoderData *>(encoder_last);
    unsigned draws=0;bool supported=true;
    if(render->base_foveation_target && !render->rasterization_rate_map && !render->use_visibility_result &&
        !render->use_geometry && !render->use_tessellation && !render->use_emulated_so &&
        !clear->clear_dsv && clear->attachment==render->colors[0].attachment &&
        clear->width==render->render_target_width && clear->height==render->render_target_height && clear->array_length<=1) {
      for(auto cmd=reinterpret_cast<const wmtcmd_base *>(&render->cmd_head);cmd;
          cmd=reinterpret_cast<const wmtcmd_base *>(const_cast<WMTMemoryPointer &>(cmd->next).get())) {
        if(cmd->type==WMTRenderCommandDraw || cmd->type==WMTRenderCommandDrawIndexed) ++draws;
        else if(cmd->type==WMTRenderCommandDrawIndirect || cmd->type==WMTRenderCommandDrawIndexedIndirect ||
            cmd->type==WMTRenderCommandDrawMeshThreadgroups || cmd->type==WMTRenderCommandDrawMeshThreadgroupsIndirect ||
            cmd->type==WMTRenderCommandExecuteCommandsInBuffer || cmd->type==WMTRenderCommandDispatchThreadsPerTile)
          supported=false;
      }
      if(draws==1 && supported && prepareBaseFoveation(render->render_target_width,render->render_target_height)) {
        base_target=render->base_foveation_target;base_view=render->base_foveation_view;
        render->colors[0].attachment=access<PipelineStage::Pixel>(base_foveation_hidden,base_foveation_hidden->fullView,ResourceAccess::Write);
        render->colors[0].load_action=WMTLoadActionClear;render->colors[0].clear_color=clear->color;
        render->rasterization_rate_map=base_foveation_map;render->rate_map_positions=base_foveation_inverse;
        render->rate_map_logical_size=base_foveation_size;
      }
    }
  }
  if(encoder_current->type==EncoderType::Render && layoutAuditFrame(currentFrameId())) {
    auto render=static_cast<RenderEncoderData *>(encoder_current);
    layoutAudit("pass frame=%llu encoder=%llu width=%u height=%u colors=%u samples=%u depth=%u mapped=%u positions=%p read=%p read2=%p target0=%p target0_layout=%p after_clear=%u",(unsigned long long)currentFrameId(),
        (unsigned long long)render->id,render->render_target_width,render->render_target_height,unsigned(render->render_target_count),
        unsigned(render->tile_barrier_pso_key.raster_sample_count),unsigned(bool(render->depth.attachment)),unsigned(!base_target && rateMapLayoutPass(render)),
        (void *)render->rate_map_positions.handle,(void *)render->rate_map_read.handle,(void *)render->rate_map_read2.handle,
        render->rate_map_targets[0].ptr(),render->rate_map_targets[0]?(void *)render->rate_map_targets[0]->rate_map_layout.handle:nullptr,
        unsigned(encoder_last && encoder_last->type==EncoderType::Clear));
  }
  if(encoder_current->type==EncoderType::Render) {
    auto render=static_cast<RenderEncoderData *>(encoder_current);
    countSceneSize(render);
    {
      // Same conditions as the mapped-position pass at encode time. Automatic
      // base foveation restores ordinary layout itself.
      const bool mapped=!base_target && rateMapLayoutPass(render);
      for(auto &target:render->rate_map_targets) if(target) {
        target->rate_map_layout=mapped ? render->rate_map_positions : WMT::Reference<WMT::Buffer>();
        target=nullptr;
      }
    }
    if(render->rate_map_depth_target) {
      // Depth and stencil share the texture. A mapped pass leaves it in mapped
      // layout; an ordinary pass that can write either plane restores ordinary layout.
      if(!base_target && rateMapLayoutPass(render)) render->rate_map_depth_target->rate_map_layout=render->rate_map_positions;
      else if((render->dsv_readonly_flags&3)!=3) render->rate_map_depth_target->rate_map_layout={};
      render->rate_map_depth_target=nullptr;
    }
  }
  encoder_last->next = encoder_current;
  encoder_last = encoder_current;

  if (encoder_current->id != ~0ull) {
    if (encoder_current->type == EncoderType::Render) {
      vro_state_.endEncoder();
      auto render_encoder = static_cast<RenderEncoderData *>(encoder_current);

      if (render_encoder->depth.attachment && !(render_encoder->dsv_readonly_flags & 1))
        access<PipelineStage::Pixel>(
            render_encoder->depth.attachment->allocation->descriptor, render_encoder->depth.attachment->key,
            ResourceAccess::Write
        );
      if (render_encoder->stencil.attachment && !(render_encoder->dsv_readonly_flags & 2))
        access<PipelineStage::Pixel>(
            render_encoder->stencil.attachment->allocation->descriptor, render_encoder->stencil.attachment->key,
            ResourceAccess::Write
        );

      render_encoder->fence_wait_vertex =
          fence_locality_.collectAndSimplifyWaits(render_encoder->fence_wait_vertex, render_encoder->encoder_id_vertex);
      encoder_current->fence_wait =
          fence_locality_.collectAndSimplifyWaits(encoder_current->fence_wait, encoder_last->id, true);
    } else {
      encoder_current->fence_wait =
          fence_locality_.collectAndSimplifyWaits(encoder_current->fence_wait, encoder_last->id);
    }
  }

  encoder_current = nullptr;
  encoder_count_++;
  if(base_target) {
    auto compute=static_cast<ComputeEncoderData *>(startComputePass(0));
    compute->base_foveation_forward=base_foveation_forward;
    compute->base_foveation_pipeline=base_foveation_pipeline;
    auto &pso=encodeComputeCommand<wmtcmd_compute_setpso>();
    pso.type=WMTComputeCommandSetPSO;pso.pso=base_foveation_pipeline;pso.threadgroup_size={8,8,1};
    auto &src=access(base_foveation_hidden,base_foveation_hidden->fullView,ResourceAccess::Read);
    auto &dst=access(base_target,base_view,ResourceAccess::Write);
    auto &src_cmd=encodeComputeCommand<wmtcmd_compute_settexture>();
    src_cmd.type=WMTComputeCommandSetTexture;src_cmd.index=0;src_cmd.texture=src.texture;
    auto &dst_cmd=encodeComputeCommand<wmtcmd_compute_settexture>();
    dst_cmd.type=WMTComputeCommandSetTexture;dst_cmd.index=1;dst_cmd.texture=dst.texture;
    auto &buffer=encodeComputeCommand<wmtcmd_compute_setbuffer>();
    buffer.type=WMTComputeCommandSetBuffer;buffer.index=0;buffer.offset=0;buffer.buffer=base_foveation_forward;
    auto &dispatch=encodeComputeCommand<wmtcmd_compute_dispatch>();
    dispatch.type=WMTComputeCommandDispatchThreads;dispatch.size={base_foveation_size.width,base_foveation_size.height,1};
    endPass();
  }
}

std::pair<WMT::Buffer, size_t>
ArgumentEncodingContext::allocateTempBuffer(size_t size, size_t alignment) {
  return queue_.AllocateTempBuffer(seq_id_, size, alignment);
};

AllocatedTempBufferSlice
ArgumentEncodingContext::allocateTempBuffer1(size_t size, size_t alignment) {
  return queue_.AllocateTempBuffer1(seq_id_, size, alignment);
};

void
ArgumentEncodingContext::beginVisibilityResultQuery(Rc<VisibilityResultQuery> &&query) {
  query->begin(seq_id_, vro_state_.getNextReadOffset());
  active_visibility_query_count_++;
  pending_queries_.push_back(std::move(query));
}
void
ArgumentEncodingContext::endVisibilityResultQuery(Rc<VisibilityResultQuery> &&query) {
  query->end(seq_id_, vro_state_.getNextReadOffset());
  assert(active_visibility_query_count_);
  active_visibility_query_count_--;
}
void
ArgumentEncodingContext::bumpVisibilityResultOffset() {
  auto render_encoder = currentRenderEncoder();
  render_encoder->use_visibility_result = render_encoder->use_visibility_result || bool(active_visibility_query_count_);

  uint64_t offset;
  if (vro_state_.tryGetNextWriteOffset(active_visibility_query_count_, offset)) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setvisibilitymode>();
    cmd.type = WMTRenderCommandSetVisibilityMode;
    if (~offset == 0) {
      cmd.mode = WMTVisibilityResultModeDisabled;
      cmd.offset = 0;
    } else {
      cmd.mode = WMTVisibilityResultModeCounting;
      cmd.offset = offset << 3;
    }
  }
}

FrameStatistics&
ArgumentEncodingContext::currentFrameStatistics() {
  return queue_.statistics.at(frame_id_);
}

void
ArgumentEncodingContext::sampleTimestamp(Rc<TimestampQuery> &&query) {
  assert(!encoder_current);
  if (encoder_last && encoder_last->type == EncoderType::SampleTimestamp) {
    timestamp_state_.coalesceQuery(query.ptr());
    static_cast<SampleTimestampData *>(encoder_last)->queries.push_back(std::move(query));
    return;
  }
  auto encoder_info = allocate<SampleTimestampData>();
  encoder_info->type = EncoderType::SampleTimestamp;
  encoder_info->id = ~0ull;
  encoder_info->readback_index = timestamp_state_.addQuery(query.ptr());
  encoder_info->queries = {};
  encoder_info->queries.push_back(std::move(query));

  encoder_current = encoder_info;
  endPass();
}

void
ArgumentEncodingContext::resolveComputePassBarrier() {
  assert(encoder_current);
  assert(encoder_current->type == EncoderType::Compute);
  auto &barrier_state = encoder_current->barrier_state;
  if (barrier_state.barrierSet & ~intrapass_barrier_control_bits_) {
    auto &cmd = encodeComputeCommand<wmtcmd_compute_memory_barrier>();
    cmd.type = WMTComputeCommandMemoryBarrier;
    cmd.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
    barrier_state.barrierSet = 0;
  }
}

void
ArgumentEncodingContext::resolveRenderPassBarrier() {
  assert(encoder_current);
  assert(encoder_current->type == EncoderType::Render);
  auto &barrier_state = encoder_current->barrier_state;
  if (barrier_state.barrierPreRasterAfterFragmentSet & ~intrapass_barrier_control_bits_) {
    // TODO(barrier): encoder split
    WARN("A fragment-vertex barrier is omitted");
    barrier_state.barrierSet = 0;
    barrier_state.barrierPreRasterSet = 0;
    barrier_state.barrierFragmentAfterPreRasterSet = 0;
    barrier_state.barrierPreRasterAfterFragmentSet = 0;
    return;
  }
  // Individual barriers
  if (barrier_state.barrierSet & ~intrapass_barrier_control_bits_) {
    tile_barrier_cmd.dispatch();
    barrier_state.barrierSet = 0;
  }
  if (barrier_state.barrierPreRasterSet & ~intrapass_barrier_control_bits_) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_memory_barrier>();
    cmd.type = WMTRenderCommandMemoryBarrier;
    cmd.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
    cmd.stages_before = WMTRenderStagePreRaster;
    cmd.stages_after = WMTRenderStagePreRaster;
    barrier_state.barrierPreRasterSet = 0;
  }
  if (barrier_state.barrierFragmentAfterPreRasterSet & ~intrapass_barrier_control_bits_) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_memory_barrier>();
    cmd.type = WMTRenderCommandMemoryBarrier;
    cmd.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
    cmd.stages_before = WMTRenderStageFragment;
    cmd.stages_after = WMTRenderStagePreRaster;
    barrier_state.barrierFragmentAfterPreRasterSet = 0;
  }
}

void
ArgumentEncodingContext::$$setEncodingContext(uint64_t seq_id, uint64_t frame_id) {
  current_buffer_chunk_ = 0;
  cpu_buffer_ = cpu_buffer_chunks_[current_buffer_chunk_].ptr;
  cpu_buffer_offset_ = 0;
  seq_id_ = seq_id;
  frame_id_ = frame_id;
}

constexpr unsigned kEncoderOptimizerThreshold = 64;

namespace {

// DXMT_ENCODER_LABELS=1: name each render and compute encoder by what it does, so a Metal
// System Trace can tell passes apart (the default labels are positional).
bool
encoderLabelsEnabled() {
  static const bool enabled = env::getEnvVar("DXMT_ENCODER_LABELS") == "1";
  return enabled;
}

char
loadCode(WMTLoadAction a) {
  return a == WMTLoadActionClear ? 'C' : a == WMTLoadActionLoad ? 'L' : 'x';
}

const char *
storeCode(WMTStoreAction a) {
  switch (a) {
  case WMTStoreActionStore:
    return "S";
  case WMTStoreActionMultisampleResolve:
    return "R";
  case WMTStoreActionStoreAndMultisampleResolve:
    return "SR";
  default:
    return "x";
  }
}

template <typename Head>
void
countCommands(const Head *head, uint16_t first, uint16_t last, unsigned &matched, unsigned &total) {
  for (auto cmd = reinterpret_cast<const wmtcmd_base *>(head); cmd;
       cmd = reinterpret_cast<const wmtcmd_base *>(const_cast<WMTMemoryPointer &>(cmd->next).get())) {
    total++;
    if (cmd->type >= first && cmd->type <= last)
      matched++;
  }
}

// "R 1400x1428x2 s2 c0=115:L/S c1=70:C/x d=260:L/S draws=12": size x array length, raster
// sample count, then per attachment the Metal pixel format and load/store actions
// (L load, C clear, x don't care; S store, R resolve, SR store and resolve).
std::string
renderLabel(RenderEncoderData *data) {
  char buf[512];
  int n = snprintf(
      buf, sizeof(buf), "R %ux%ux%u s%u", data->render_target_width, data->render_target_height,
      (unsigned)data->render_target_array_length, (unsigned)data->tile_barrier_pso_key.raster_sample_count
  );
  auto attachment = [&](const char *name, WMT::Texture tex, WMTLoadAction load, WMTStoreAction store) {
    if (!tex || n >= (int)sizeof(buf))
      return;
    n += snprintf(
        buf + n, sizeof(buf) - n, " %s=%u:%c/%s", name, (unsigned)tex.pixelFormat(), loadCode(load), storeCode(store)
    );
    if (n < (int)sizeof(buf) && (tex.width() != data->render_target_width || tex.height() != data->render_target_height))
      n += snprintf(buf + n, sizeof(buf) - n, "@%llux%llu", (unsigned long long)tex.width(),
                    (unsigned long long)tex.height());
  };
  for (unsigned i = 0; i < std::size(data->colors); i++) {
    auto &c = data->colors[i];
    if (!c.attachment)
      continue;
    char name[4] = {'c', char('0' + i), 0, 0};
    attachment(name, c.attachment.texture(), c.load_action, c.store_action);
  }
  if (data->depth.attachment)
    attachment("d", data->depth.attachment.texture(), data->depth.load_action, data->depth.store_action);
  if (data->stencil.attachment && !data->depth.attachment)
    attachment("st", data->stencil.attachment.texture(), data->stencil.load_action, data->stencil.store_action);
  else if (data->stencil.attachment && n < (int)sizeof(buf))
    n += snprintf(buf + n, sizeof(buf) - n, " st=%c/%s", loadCode(data->stencil.load_action),
                  storeCode(data->stencil.store_action));
  // Draw kinds: d direct, i indexed, x indirect, g geometry-shader emulation, t tessellation
  // emulation; kv thousands of vertices (index count x instances) for direct and indexed draws.
  unsigned direct = 0, indexed = 0, indirect = 0, geometry = 0, tess = 0, mesh = 0, max_instances = 0;
  uint64_t vertices = 0;
  for (auto cmd = reinterpret_cast<const wmtcmd_base *>(&data->cmd_head); cmd;
       cmd = reinterpret_cast<const wmtcmd_base *>(const_cast<WMTMemoryPointer &>(cmd->next).get())) {
    switch (cmd->type) {
    case WMTRenderCommandDraw: {
      auto d = reinterpret_cast<const wmtcmd_render_draw *>(cmd);
      direct++;
      vertices += d->vertex_count * d->instance_count;
      max_instances = std::max(max_instances, d->instance_count);
      break;
    }
    case WMTRenderCommandDrawIndexed: {
      auto d = reinterpret_cast<const wmtcmd_render_draw_indexed *>(cmd);
      indexed++;
      vertices += d->index_count * d->instance_count;
      max_instances = std::max(max_instances, d->instance_count);
      break;
    }
    case WMTRenderCommandDrawIndirect:
    case WMTRenderCommandDrawIndexedIndirect:
      indirect++;
      break;
    case WMTRenderCommandDrawMeshThreadgroups:
    case WMTRenderCommandDrawMeshThreadgroupsIndirect:
      mesh++;
      break;
    case WMTRenderCommandDXMTGeometryDraw:
    case WMTRenderCommandDXMTGeometryDrawIndexed:
    case WMTRenderCommandDXMTGeometryDrawIndirect:
    case WMTRenderCommandDXMTGeometryDrawIndexedIndirect:
      geometry++;
      break;
    case WMTRenderCommandDXMTTessellationMeshDraw:
    case WMTRenderCommandDXMTTessellationMeshDrawIndexed:
    case WMTRenderCommandDXMTTessellationMeshDrawIndirect:
    case WMTRenderCommandDXMTTessellationMeshDrawIndexedIndirect:
      tess++;
      break;
    default:
      break;
    }
  }
  if (n < (int)sizeof(buf))
    n += snprintf(buf + n, sizeof(buf) - n, " draws=%u d%u i%u x%u g%u t%u m%u kv=%llu inst<=%u",
                  direct + indexed + indirect + geometry + tess + mesh, direct, indexed, indirect, geometry, tess,
                  mesh, (unsigned long long)(vertices / 1000), max_instances);
  if (n < (int)sizeof(buf) && (data->use_geometry || data->use_tessellation || data->gs_arg_marshal_tasks.size() ||
                               data->ts_arg_marshal_tasks.size()))
    snprintf(buf + n, sizeof(buf) - n, " emu%s%s", data->use_geometry ? "-gs" : "", data->use_tessellation ? "-ts" : "");
  return buf;
}

std::string
computeLabel(ComputeEncoderData *data) {
  unsigned dispatches = 0, total = 0;
  countCommands(&data->cmd_head, WMTComputeCommandDispatch, WMTComputeCommandDispatchIndirect, dispatches, total);
  for (auto cmd = reinterpret_cast<const wmtcmd_base *>(&data->cmd_head); cmd;
       cmd = reinterpret_cast<const wmtcmd_base *>(const_cast<WMTMemoryPointer &>(cmd->next).get()))
    if (cmd->type == WMTComputeCommandDispatchThreads)
      dispatches++;
  return "C dispatches=" + std::to_string(dispatches);
}

} // namespace

// Uncompressed attachment-work proxy only, not measured DRAM traffic. Combined
// depth/stencil views are recorded once by the caller. No native property query.
static void auditAttachment(TBDRAuditStats &a,const char *role,TextureViewRef view,WMTLoadAction load,
    WMTStoreAction store,TextureViewRef resolved,uint32_t width,uint32_t height,uint32_t layers,
    uint64_t seq,uint64_t frame,uint64_t encoder){
  if(!a.active || !view)return;
  auto texture=view->allocation->descriptor;auto format=texture->pixelFormat(view->key);
  width=std::min(width?width:texture->width(view->key),texture->width(view->key));
  height=std::min(height?height:texture->height(view->key),texture->height(view->key));
  layers=std::max(layers,1u);auto samples=texture->sampleCount();auto bytes=MTLGetTexelSize(format);
  // Nominal packed D3D depth/stencil payload; not Metal physical allocation size.
  if(format==WMTPixelFormatDepth32Float_Stencil8)bytes=8;
  uint64_t footprint=uint64_t(width)*height*layers*samples*bytes;
  if(!bytes)++a.unknown_formats;
  if(load==WMTLoadActionLoad)a.load_proxy+=footprint;
  if(store==WMTStoreActionStore || store==WMTStoreActionStoreAndMultisampleResolve)a.store_proxy+=footprint;
  if(resolved)a.resolve_proxy+=uint64_t(width)*height*layers*bytes;
  auto usage=view->allocation->usage;
  if(usage&WMTTextureUsageShaderWrite)a.shaderwrite_proxy+=footprint;
  if(usage&WMTTextureUsagePixelFormatView)a.pfv_proxy+=footprint;
  if(tbdrAuditDetailRow())tbdrAuditLog("attachment seq=%llu frame=%llu encoder=%llu role=%s resource=%p allocation=%p native=%llx view=%llx width=%u height=%u layers=%u samples=%u format=%u usage=%u private=%u managed=%u load=%u store=%u resolve=%llx footprint=%llu",
      (unsigned long long)seq,(unsigned long long)frame,(unsigned long long)encoder,role,texture,view->allocation,
      (unsigned long long)view.texture().handle,(unsigned long long)uint64_t(view->key),width,height,layers,samples,unsigned(format),unsigned(usage),
      unsigned(view->allocation->flags().test(TextureAllocationFlag::GpuPrivate)),unsigned(view->allocation->flags().test(TextureAllocationFlag::GpuManaged)),
      unsigned(load),unsigned(store),(unsigned long long)resolved.texture().handle,(unsigned long long)footprint);
}

QueryReadbacks
ArgumentEncodingContext::flushCommands(WMT::CommandBuffer cmdbuf, uint64_t seqId, uint64_t event_seq_id) {
  assert(!encoder_current);

  unsigned encoder_count = encoder_count_;
  unsigned encoder_index = 0;
  EncoderData **encoders =
      reinterpret_cast<EncoderData **>(allocate_cpu_heap(sizeof(EncoderData *) * encoder_count, alignof(EncoderData *))
      );

  {
    EncoderData *current = encoder_head.next;
    while (current) {
      encoders[encoder_index++] = current;
      current = current->next;
    }
    assert(encoder_index == encoder_count);
  }

  if(tbdr_audit.active)for(unsigned i=0;i<encoder_count;++i){
    tbdr_audit.render_before+=encoders[i]->type==EncoderType::Render;
    tbdr_audit.clear_before+=encoders[i]->type==EncoderType::Clear;
    tbdr_audit.resolve_before+=encoders[i]->type==EncoderType::Resolve;
  }
  if (encoder_count > 1) {
    unsigned j, i;
    for (j = encoder_count - 2; j != ~0u; j--) {
      // TODO(fences): we don't actively move encoders other than clear and render
      if (encoders[j]->type != EncoderType::Clear && encoders[j]->type != EncoderType::Render)
        continue;
      for (i = j + 1; i < encoder_count; i++) {
        if (encoders[i]->type == EncoderType::Null)
          continue;
        if (checkEncoderRelation(encoders[j], encoders[i]) == DXMT_ENCODER_LIST_OP_SYNCHRONIZE)
          break;
      }
    }
  }

  if(tbdr_audit.active)for(unsigned i=0;i<encoder_count;++i){
    switch(encoders[i]->type){
    case EncoderType::Render:++tbdr_audit.render_after;break;
    case EncoderType::Clear:++tbdr_audit.clear_after;break;
    case EncoderType::Resolve:++tbdr_audit.resolve_after;break;
    case EncoderType::Compute:++tbdr_audit.compute;break;
    case EncoderType::Blit:++tbdr_audit.blit;break;
    case EncoderType::TemporalUpscale:++tbdr_audit.temporal;break;
    case EncoderType::Present:++tbdr_audit.present;break;
    case EncoderType::SignalEvent:++tbdr_audit.signals;break;
    case EncoderType::WaitForEvent:++tbdr_audit.waits;break;
    case EncoderType::SampleTimestamp:++tbdr_audit.timestamps;break;
    default:break;
    }
  }
  QueryReadbacks readbacks{};

  if (auto count = vro_state_.reset()) {
    readbacks.visibility = std::make_unique<VisibilityResultReadback>(
        device_, seqId, count, pending_queries_
    );
  }
  std::erase_if(pending_queries_, [=](auto &query) -> bool { return query->queryEndAt() == seqId; });

  readbacks.timestamp = timestamp_state_.flush(cmdbuf);

  while (encoder_index) {
    auto current = encoders[encoder_count - encoder_index];
    switch (current->type) {
    case EncoderType::Render: {
      auto data = static_cast<RenderEncoderData *>(current);
      WMTRenderPassInfo render_pass_info;
      WMT::InitializeRenderPassInfo(render_pass_info);
      render_pass_info.rasterization_rate_map = data->rasterization_rate_map.handle;
      {
        for (unsigned i = 0; i < std::size(render_pass_info.colors); i++) {
          auto &color_data = data->colors[i];
          if (!color_data.attachment)
            continue;
          auto &color_info = render_pass_info.colors[i];
          color_info.texture = color_data.attachment.texture();
          color_info.load_action = color_data.load_action;
          color_info.store_action = color_data.store_action;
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
        render_pass_info.render_target_array_length = data->render_target_array_length;
        render_pass_info.render_target_width = data->render_target_width;
        render_pass_info.render_target_height = data->render_target_height;
      }
      if (data->use_visibility_result) {
        assert(readbacks.visibility);
        render_pass_info.visibility_buffer = readbacks.visibility->visibility_result_heap;
      }
      auto gpu_buffer_ = data->allocated_argbuf;
      if (sceneTraceEnabled()) {
      sceneTrace("render encoder=%llu command_buffer=%llu width=%u height=%u layers=%u colors=%u samples=%u depth=%llx stencil=%llx map=%llx pso=%llx label=%s",
          (unsigned long long)data->id, (unsigned long long)seqId, data->render_target_width, data->render_target_height,
          unsigned(data->render_target_array_length), unsigned(data->render_target_count),
          unsigned(data->tile_barrier_pso_key.raster_sample_count), (unsigned long long)render_pass_info.depth.texture,
          (unsigned long long)render_pass_info.stencil.texture, (unsigned long long)render_pass_info.rasterization_rate_map,
          (unsigned long long)data->last_pso.handle, renderLabel(data).c_str());
      for (unsigned i=0;i<8;++i) if (data->colors[i].attachment)
        sceneTrace("attachment encoder=%llu slot=%u native=%llx resolve=%llx format=%u level=%u slice=%u load=%u store=%u",
            (unsigned long long)data->id, i, (unsigned long long)render_pass_info.colors[i].texture,
            (unsigned long long)render_pass_info.colors[i].resolve_texture,
            unsigned(data->tile_barrier_pso_key.color_formats[i]), unsigned(data->colors[i].level),
            unsigned(data->colors[i].slice), unsigned(data->colors[i].load_action), unsigned(data->colors[i].store_action));
      }
      static const bool position_mode=env::getEnvVar("DXMT_RATE_MAP_POSITION")=="1";
      const bool mapped_position=position_mode && rateMapLayoutPass(data);
      if(position_mode && !mapped_position) render_pass_info.rasterization_rate_map=0;
      if(tbdr_audit.active){
        tbdr_audit.mapped_render+=render_pass_info.rasterization_rate_map!=0;
        for(unsigned i=0;i<data->render_target_count;++i){auto &v=data->colors[i];
          auditAttachment(tbdr_audit,"color",v.attachment,v.load_action,v.store_action,v.resolve_attachment,
            data->render_target_width,data->render_target_height,data->render_target_array_length,seqId,currentFrameId(),data->id);
        }
        auto &d=data->depth;auto &st=data->stencil;
        if(d.attachment && d.attachment==st.attachment){
          auto load=(d.load_action==WMTLoadActionLoad || st.load_action==WMTLoadActionLoad)?WMTLoadActionLoad:d.load_action;
          auto store=(d.store_action==WMTStoreActionStore || st.store_action==WMTStoreActionStore)?WMTStoreActionStore:WMTStoreActionDontCare;
          auditAttachment(tbdr_audit,"depth_stencil",d.attachment,load,store,{},data->render_target_width,data->render_target_height,data->render_target_array_length,seqId,currentFrameId(),data->id);
        }else{
          auditAttachment(tbdr_audit,"depth",d.attachment,d.load_action,d.store_action,{},data->render_target_width,data->render_target_height,data->render_target_array_length,seqId,currentFrameId(),data->id);
          auditAttachment(tbdr_audit,"stencil",st.attachment,st.load_action,st.store_action,{},data->render_target_width,data->render_target_height,data->render_target_array_length,seqId,currentFrameId(),data->id);
        }
        if(tbdrAuditDetailRow())tbdrAuditLog("render seq=%llu frame=%llu encoder=%llu label=%s",(unsigned long long)seqId,(unsigned long long)currentFrameId(),(unsigned long long)data->id,renderLabel(data).c_str());
      }
      // Whole-pass selection is conservative: one mapped read keeps every translated
      // shader in the pass. This also handles SRV changes after the first PSO bind.
      if (!data->no_read_pipelines.empty()) {
        for (auto cmd = reinterpret_cast<wmtcmd_base *>(&data->cmd_head); cmd;
             cmd = reinterpret_cast<wmtcmd_base *>(cmd->next.get())) {
          if (cmd->type != WMTRenderCommandSetPSO) continue;
          auto set = reinterpret_cast<wmtcmd_render_setpso *>(cmd);
          for (const auto &pair : data->no_read_pipelines) {
            if (set->pso != pair.first.handle) continue;
            if (!data->rate_map_read) {
              set->pso = pair.second;
              if (tbdr_audit.active) ++tbdr_audit.read_ordinary;
            } else if (tbdr_audit.active) {
              ++tbdr_audit.read_capable;
            }
            break;
          }
        }
      }
      if (tbdr_audit.active) {
        const auto &s = data->resource_read_stats;
        tbdr_audit.read_mask_draws += s.draws;
        tbdr_audit.read_mask_kept += s.kept;
        tbdr_audit.read_mask_pruned += s.pruned;
        tbdr_audit.read_mask_mixed += s.mixed;
        tbdr_audit.read_mask_fallback += s.fallback;
      }
      auto encoder = cmdbuf.renderCommandEncoder(render_pass_info);
      if (encoderLabelsEnabled())
        encoder.setLabel(WMT::String::string(renderLabel(data).c_str(), WMTUTF8StringEncoding));
      data->fence_wait.forEach(
          data->fence_wait_vertex, // if a fence is waited pre-raster, no need to wait again at fragment
          [&](auto id) { if(tbdr_audit.active)++tbdr_audit.fence_waits; encoder.waitForFence(fence_pool_[id], WMTRenderStagePreRaster); },
          [&](auto id) { if(tbdr_audit.active)++tbdr_audit.fence_waits; encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); }
      );
      encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_VERTEX_BUFFER);
      encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER);
      encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE);
      if (data->use_emulated_so)
        encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_STREAM_OUTPUT0);
      // Cost breakdown only (valid at rate 1.0): bit 0 skips position translation, bit 1 read translation.
      static const unsigned long warp_debug=std::strtoul(env::getEnvVar("DXMT_STAY_WARPED_DEBUG").c_str(),nullptr,10);
      if(position_mode) encoder.setFragmentBuffer(mapped_position && !(warp_debug&1) ? WMT::Buffer(data->rate_map_positions) : WMT::Buffer(dummy_cbuffer_),0,SM50_BINDING_INDEX_RATE_MAP_POSITION);
      if(position_mode) encoder.setFragmentBuffer(data->rate_map_read ? WMT::Buffer(data->rate_map_read) : WMT::Buffer(dummy_cbuffer_),0,SM50_BINDING_INDEX_RATE_MAP_READ);
      if(position_mode) encoder.setFragmentBuffer(data->rate_map_read2 ? WMT::Buffer(data->rate_map_read2) : WMT::Buffer(dummy_cbuffer_),0,SM50_BINDING_INDEX_RATE_MAP_READ2);
      encoder.setFragmentBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER);
      encoder.setFragmentBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE);
      if (data->use_geometry || data->use_tessellation) {
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_VERTEX_BUFFER);
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
        if (data->use_tessellation) {
          encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER2);
          encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE2);
        }
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER);
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE);
        encoder.setMeshBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER);
        encoder.setMeshBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE);
      }
      if (data->gs_arg_marshal_tasks.size()) {
        auto task_count = data->gs_arg_marshal_tasks.size();
        struct GS_MARSHAL_TASK {
          uint64_t draw_args;
          uint64_t dispatch_args_out;
          uint64_t max_object_threadgroups;
          uint32_t vertex_count_per_warp;
          uint32_t end_of_command;
        };
        auto [mapped_task_data, task_data_buffer, task_data_buffer_offset] =
            queue_.AllocateArgumentBuffer(seq_id_, sizeof(GS_MARSHAL_TASK) * task_count);
        auto tasks_data = (GS_MARSHAL_TASK *)mapped_task_data;
        for (unsigned i = 0; i<task_count; i++) {
          auto & task = data->gs_arg_marshal_tasks[i];
          tasks_data[i].draw_args = task.draw_arguments_va;
          tasks_data[i].dispatch_args_out = task.dispatch_arguments_va;
          tasks_data[i].max_object_threadgroups = task.max_object_threadgroups;
          tasks_data[i].vertex_count_per_warp = task.vertex_count_per_warp;
          tasks_data[i].end_of_command = 0;
          encoder.useResource(task.draw_arguments, WMTResourceUsageRead, WMTRenderStageVertex);
          encoder.useResource(task.dispatch_arguments_buffer, WMTResourceUsageWrite, WMTRenderStageVertex);
        }
        tasks_data[task_count - 1].end_of_command = 1;
        emulated_cmd.MarshalGSDispatchArguments(encoder, task_data_buffer, task_data_buffer_offset);
      }
      if (data->ts_arg_marshal_tasks.size()) {
        auto task_count = data->ts_arg_marshal_tasks.size();
        struct TS_MARSHAL_TASK {
          uint64_t draw_args;
          uint64_t dispatch_args_out;
          uint64_t max_object_threadgroups;
          uint16_t control_point_count;
          uint16_t patch_per_group;
          uint32_t end_of_command;
        };
        auto [mapped_task_data, task_data_buffer, task_data_buffer_offset] =
            queue_.AllocateArgumentBuffer(seq_id_, sizeof(TS_MARSHAL_TASK) * task_count);
        auto tasks_data = (TS_MARSHAL_TASK *)mapped_task_data;
        for (unsigned i = 0; i<task_count; i++) {
          auto & task = data->ts_arg_marshal_tasks[i];
          tasks_data[i].draw_args = task.draw_arguments_va;
          tasks_data[i].dispatch_args_out = task.dispatch_arguments_va;
          tasks_data[i].max_object_threadgroups = task.max_object_threadgroups;
          tasks_data[i].control_point_count = task.control_point_count;
          tasks_data[i].patch_per_group = task.patch_per_group;
          tasks_data[i].end_of_command = 0;
          encoder.useResource(task.draw_arguments, WMTResourceUsageRead, WMTRenderStageVertex);
          encoder.useResource(task.dispatch_arguments_buffer, WMTResourceUsageWrite, WMTRenderStageVertex);
        }
        tasks_data[task_count - 1].end_of_command = 1;
        emulated_cmd.MarshalTSDispatchArguments(encoder, task_data_buffer, task_data_buffer_offset);
      }
      if (data->gs_arg_marshal_tasks.size() > 0 || data->ts_arg_marshal_tasks.size() > 0) {
        encoder.memoryBarrier(
            WMTBarrierScopeBuffers, WMTRenderStageVertex,
            WMTRenderStageVertex | WMTRenderStageMesh | WMTRenderStageObject
        );
      }
      encoder.encodeCommands(&data->cmd_head);
      data->fence_update_vertex.forEach(
          data->fence_update, // if a fence is updated at fragment, no need to update again pre-raster
          [&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); },
          [&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStagePreRaster); }
      );
      encoder.endEncoding();
      data->~RenderEncoderData();
      break;
    }
    case EncoderType::Compute: {
      auto data = static_cast<ComputeEncoderData *>(current);
      auto encoder = cmdbuf.computeCommandEncoder(true);
      if(data->base_foveation_forward) {
        encoder.setLabel(WMT::String::string("BaseFoveationUnwarp",WMTUTF8StringEncoding));
        if(sceneTraceEnabled()) sceneTrace("base_foveation_unwarp encoder=%llu",(unsigned long long)data->id);
      } else if (encoderLabelsEnabled())
        encoder.setLabel(WMT::String::string(computeLabel(data).c_str(), WMTUTF8StringEncoding));
      data->fence_wait.forEach([&](auto id) { if(tbdr_audit.active)++tbdr_audit.fence_waits; encoder.waitForFence(fence_pool_[id]); });
      struct wmtcmd_compute_setbuffer setcmd;
      setcmd.type = WMTComputeCommandSetBuffer;
      setcmd.next.set(nullptr);
      setcmd.buffer = data->allocated_argbuf;
      setcmd.offset = 0;
      setcmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER;
      encoder.encodeCommands((const wmtcmd_compute_nop *)&setcmd);
      setcmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE;
      encoder.encodeCommands((const wmtcmd_compute_nop *)&setcmd);
      static const bool compute_read_mode=env::getEnvVar("DXMT_RATE_MAP_POSITION")=="1";
      if(compute_read_mode) {
        setcmd.buffer = data->rate_map_read ? WMT::Buffer(data->rate_map_read) : WMT::Buffer(dummy_cbuffer_);
        setcmd.index = SM50_BINDING_INDEX_RATE_MAP_READ;
        encoder.encodeCommands((const wmtcmd_compute_nop *)&setcmd);
        setcmd.buffer = data->rate_map_read2 ? WMT::Buffer(data->rate_map_read2) : WMT::Buffer(dummy_cbuffer_);
        setcmd.index = SM50_BINDING_INDEX_RATE_MAP_READ2;
        encoder.encodeCommands((const wmtcmd_compute_nop *)&setcmd);
      }
      encoder.encodeCommands(&data->cmd_head);
      data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
      encoder.endEncoding();
      data->~ComputeEncoderData();
      break;
    }
    case EncoderType::Blit: {
      auto data = static_cast<BlitEncoderData *>(current);
      auto encoder = cmdbuf.blitCommandEncoder();
      data->fence_wait.forEach([&](auto id) { if(tbdr_audit.active)++tbdr_audit.fence_waits; encoder.waitForFence(fence_pool_[id]); });
      if(tbdr_audit.active)for(auto cmd=reinterpret_cast<const wmtcmd_base *>(&data->cmd_head);cmd;
          cmd=reinterpret_cast<const wmtcmd_base *>(const_cast<WMTMemoryPointer &>(cmd->next).get())){
        ++tbdr_audit.blit_ops;
        tbdr_audit.texture_copies+=cmd->type==WMTBlitCommandCopyFromTextureToTexture || cmd->type==WMTBlitCommandCopyTexture;
        tbdr_audit.buffer_copies+=cmd->type==WMTBlitCommandCopyFromBufferToBuffer || cmd->type==WMTBlitCommandCopyFromBufferToTexture || cmd->type==WMTBlitCommandCopyFromTextureToBuffer;
      }
      encoder.encodeCommands(&data->cmd_head);
      data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
      encoder.endEncoding();
      data->~BlitEncoderData();
      break;
    }
    case EncoderType::Present: {
      auto data = static_cast<PresentData *>(current);
      auto t0 = clock::now();
      auto drawable = data->presenter->encodeCommands(
          cmdbuf, data->backbuffer, data->metadata,
          [&](WMT::RenderCommandEncoder encoder) {
            data->fence_wait.forEach([&](auto id) { if(tbdr_audit.active)++tbdr_audit.fence_waits; encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); });
          },
          [&](WMT::RenderCommandEncoder encoder) {
            data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); });
          }
      );
      auto t1 = clock::now();
      currentFrameStatistics().drawable_blocking_interval += (t1 - t0);
      if (data->after > 0)
        cmdbuf.presentDrawableAfterMinimumDuration(drawable, data->after);
      else
        cmdbuf.presentDrawable(drawable);
      data->~PresentData();
      break;
    }
    case EncoderType::Clear: {
      auto data = static_cast<ClearEncoderData *>(current);
      {
        WMTRenderPassInfo info;
        WMT::InitializeRenderPassInfo(info);
        if (data->clear_dsv) {
          if (data->clear_dsv & 1) {
            info.depth.clear_depth = data->depth_stencil.first;
            info.depth.texture = data->attachment.texture();
            info.depth.load_action = WMTLoadActionClear;
            info.depth.store_action = WMTStoreActionStore;
          }
          if (data->clear_dsv & 2) {
            info.stencil.clear_stencil = data->depth_stencil.second;
            info.stencil.texture = data->attachment.texture();
            info.stencil.load_action = WMTLoadActionClear;
            info.stencil.store_action = WMTStoreActionStore;
          }
          info.render_target_width = data->width;
          info.render_target_height = data->height;
        } else {
          info.colors[0].clear_color = data->color;
          info.colors[0].texture = data->attachment.texture();
          info.colors[0].load_action = WMTLoadActionClear;
          info.colors[0].store_action = WMTStoreActionStore;
        }
        auditAttachment(tbdr_audit,data->clear_dsv?"clear_depth_stencil":"clear_color",data->attachment,WMTLoadActionClear,WMTStoreActionStore,{},data->width,data->height,data->array_length,seqId,currentFrameId(),data->id);
        info.render_target_array_length = data->array_length;
        auto encoder = cmdbuf.renderCommandEncoder(info);
        if (encoderLabelsEnabled()) {
          auto tex = data->attachment.texture();
          char label[96];
          snprintf(label, sizeof(label), "ClearPass %s %llux%llux%u fmt=%u", data->clear_dsv ? "depth" : "color",
                   (unsigned long long)tex.width(), (unsigned long long)tex.height(), data->array_length,
                   (unsigned)tex.pixelFormat());
          encoder.setLabel(WMT::String::string(label, WMTUTF8StringEncoding));
        } else {
          encoder.setLabel(WMT::String::string("ClearPass", WMTUTF8StringEncoding));
        }
        data->fence_wait.forEach([&](auto id) { if(tbdr_audit.active)++tbdr_audit.fence_waits; encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); });
        data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); });
        encoder.endEncoding();
      }
      data->~ClearEncoderData();
      break;
    }
    case EncoderType::Resolve: {
      auto data = static_cast<ResolveEncoderData *>(current);
      {
        WMTRenderPassInfo info;
        WMT::InitializeRenderPassInfo(info);
        if (data->is_depth) {
          info.depth.texture = data->src.texture();
          info.depth.load_action = WMTLoadActionLoad;
          info.depth.store_action = WMTStoreActionStoreAndMultisampleResolve;
          info.depth.resolve_texture = data->dst.texture();
        } else {
          info.colors[0].texture = data->src.texture();
          info.colors[0].load_action = WMTLoadActionLoad;
          info.colors[0].store_action = WMTStoreActionStoreAndMultisampleResolve;
          info.colors[0].resolve_texture = data->dst.texture();
          auditAttachment(tbdr_audit,"resolve_source",data->src,WMTLoadActionLoad,WMTStoreActionStoreAndMultisampleResolve,data->dst,0,0,1,seqId,currentFrameId(),data->id);
        }

        auto encoder = cmdbuf.renderCommandEncoder(info);
        encoder.setLabel(WMT::String::string(data->is_depth ? "ResolveDepthPass" : "ResolvePass", WMTUTF8StringEncoding));
        data->fence_wait.forEach([&](auto id) { if(tbdr_audit.active)++tbdr_audit.fence_waits; encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); });
        data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); });
        encoder.endEncoding();
      }
      data->~ResolveEncoderData();
      break;
    }
    case EncoderType::SpatialUpscale: {
      auto data = static_cast<SpatialUpscaleData *>(current);

      auto begin_scaler = cmdbuf.blitCommandEncoder();
      begin_scaler.setLabel(WMT::String::string("BeginScaler", WMTUTF8StringEncoding));
      data->fence_wait.forEach([&](auto id) { begin_scaler.waitForFence(fence_pool_[id]); });
      begin_scaler.updateFence(data->scaler->fence());
      begin_scaler.endEncoding();

      cmdbuf.encodeSpatialScale(data->scaler->scaler(), data->backbuffer, data->upscaled, data->scaler->fence());

      auto end_scaler = cmdbuf.blitCommandEncoder();
      end_scaler.waitForFence(data->scaler->fence());
      end_scaler.setLabel(WMT::String::string("EndScaler", WMTUTF8StringEncoding));
      data->fence_update.forEach([&](auto id) { end_scaler.updateFence(fence_pool_[id]); });
      end_scaler.endEncoding();

      data->~SpatialUpscaleData();
      break;
    }
    case EncoderType::SignalEvent: {
      auto data = static_cast<SignalEventData *>(current);
      cmdbuf.encodeSignalEvent(data->event, data->value);
      data->~SignalEventData();
      break;
    }
    case EncoderType::WaitForEvent: {
      auto data = static_cast<WaitForEventData *>(current);
      cmdbuf.encodeWaitForEvent(data->event, data->value);
      data->~WaitForEventData();
      break;
    }
    case EncoderType::TemporalUpscale: {
      auto data = static_cast<TemporalUpscaleData *>(current);

      auto begin_scaler = cmdbuf.blitCommandEncoder();
      begin_scaler.setLabel(WMT::String::string("BeginScaler", WMTUTF8StringEncoding));
      data->fence_wait.forEach([&](auto id) { begin_scaler.waitForFence(fence_pool_[id]); });
      begin_scaler.updateFence(data->scaler->fence());
      begin_scaler.endEncoding();

      cmdbuf.encodeTemporalScale(
          data->scaler->scaler(), data->input, data->output, data->depth, data->motion_vector, data->exposure,
          data->scaler->fence(), data->props
      );

      auto end_scaler = cmdbuf.blitCommandEncoder();
      end_scaler.waitForFence(data->scaler->fence());
      end_scaler.setLabel(WMT::String::string("EndScaler", WMTUTF8StringEncoding));
      data->fence_update.forEach([&](auto id) { end_scaler.updateFence(fence_pool_[id]); });
      end_scaler.endEncoding();
      data->~TemporalUpscaleData();
      break;
    }
    case EncoderType::SampleTimestamp: {
      auto data = static_cast<SampleTimestampData *>(current);
      if (auto readback = readbacks.timestamp.get(); readback->sampleBuffer()) {

        /**
        Since Metal driver may change the execution order of encoders, implement a "barrier" to prevent that
        FIXME: Not an elegant implementation, should get rid of it when fence-based synchronization is done
        */
        barrierOnQueue(cmdbuf);
        /**
        The barrier only orders this command buffer. Work in earlier command buffers can still be running, and the
        sampling blit touches none of its resources, so also wait for the previous command buffer's end signal.
        */
        if (last_flushed_event_seq_id_)
          cmdbuf.encodeWaitForEvent(queue_.event, last_flushed_event_seq_id_);

        WMTSampleBufferAttachmentInfo sample_buffer_info{};
        sample_buffer_info.sample_buffer = readback->sampleBuffer();
        sample_buffer_info.start_of_encoder_sample_index = data->readback_index;
        sample_buffer_info.end_of_encoder_sample_index = ~0ull; /* MTLCounterDontSample */
        auto encoder = cmdbuf.blitCommandEncoderWithSampleBuffers(&sample_buffer_info, 1);
        encoder.setLabel(WMT::String::string("SampleTimestamp", WMTUTF8StringEncoding));
        {
          /**
          `sampleBufferAttachments` does not work when the blit encoder is empty, just do something
          FIXME: potential perf overhead? 
          */
          struct wmtcmd_blit_fillbuffer fill;
          fill.next.set(nullptr);
          fill.type = WMTBlitCommandFillBuffer;
          fill.buffer = dummy_cbuffer_;
          fill.offset = 0;
          fill.length = 4;
          fill.value = 0;
          MTLBlitCommandEncoder_encodeCommands(encoder, (const struct wmtcmd_base *)&fill);
        }
        encoder.endEncoding();

      } else {
        // Use timestamp from command buffer's `gpuEndTime`
      }
      data->~SampleTimestampData();
      break;
    }
    default:
      break;
    }
    encoder_index--;
  }
  encoder_head.next = nullptr;
  encoder_last = &encoder_head;
  encoder_count_ = 0;

  cmdbuf.encodeSignalEvent(queue_.event, event_seq_id);
  last_flushed_event_seq_id_ = event_seq_id;

  for (size_t i = cpu_buffer_chunks_.size() - 1; i > current_buffer_chunk_; i--) {
    if (++cpu_buffer_chunks_[i].underused_times > kEncodingContextCPUHeapLifetime) {
      cpu_buffer_chunks_.pop_back();
    }
  }

  return readbacks;
}

DXMT_ENCODER_LIST_OP
ArgumentEncodingContext::checkEncoderRelation(EncoderData *former, EncoderData *latter) {

  if (former->type == EncoderType::Null)
    return DXMT_ENCODER_LIST_OP_SWAP;
  if (latter->type == EncoderType::Null)
    return DXMT_ENCODER_LIST_OP_SWAP;
  if (former->type == EncoderType::SignalEvent)
    return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
  if (latter->type == EncoderType::SignalEvent)
    return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
  if (former->type == EncoderType::WaitForEvent)
    return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
  if (latter->type == EncoderType::WaitForEvent)
    return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
  if (former->type == EncoderType::SampleTimestamp)
    return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
  if (latter->type == EncoderType::SampleTimestamp)
    return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;

  while (former->type != latter->type) {
    if (former->type == EncoderType::Clear && latter->type == EncoderType::Render) {
      auto render = reinterpret_cast<RenderEncoderData *>(latter);
      auto clear = reinterpret_cast<ClearEncoderData *>(former);

      if (render->render_target_array_length != clear->array_length)
        break;

      if (clear->clear_dsv) {
        if (auto depth_attachment = isClearDepthSignatureMatched(clear, render)) {
          if (depth_attachment->load_action == WMTLoadActionLoad) {
            depth_attachment->clear_depth = clear->depth_stencil.first;
            depth_attachment->load_action = WMTLoadActionClear;
          }
          clear->clear_dsv &= ~1;
        }
        if (auto stencil_attachment = isClearStencilSignatureMatched(clear, render)) {
          if (stencil_attachment->load_action == WMTLoadActionLoad) {
            stencil_attachment->clear_stencil = clear->depth_stencil.second;
            stencil_attachment->load_action = WMTLoadActionClear;
          }
          clear->clear_dsv &= ~2;
        }
        if (clear->clear_dsv == 0) {
          render->fence_update.merge(clear->fence_update);
          render->fence_wait.merge(clear->fence_wait);
          render->fence_wait.subtract(clear->fence_update);
          currentFrameStatistics().clear_pass_optimized++;
          clear->~ClearEncoderData();
          clear->next = nullptr;
          clear->type = EncoderType::Null;
          return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
        }
      } else {
        if (auto attachment = isClearColorSignatureMatched(clear, render)) {
          if (attachment->load_action == WMTLoadActionLoad) {
            attachment->load_action = WMTLoadActionClear;
            attachment->clear_color = clear->color;
          }
          render->fence_update.merge(clear->fence_update);
          render->fence_wait.merge(clear->fence_wait);
          render->fence_wait.subtract(clear->fence_update);
          currentFrameStatistics().clear_pass_optimized++;
          clear->~ClearEncoderData();
          clear->next = nullptr;
          clear->type = EncoderType::Null;
          return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
        }
      }
      break;
    }
    if (latter->type == EncoderType::Clear && former->type == EncoderType::Render) {
      auto render = reinterpret_cast<RenderEncoderData *>(former);
      auto clear = reinterpret_cast<ClearEncoderData *>(latter);

      // DontCare can be used because it's going to be cleared anyway
      // just keep in mind DontCare != DontStore
      if (clear->clear_dsv & 1 && render->depth.attachment == clear->attachment)
        render->depth.store_action = WMTStoreActionDontCare;
      if (clear->clear_dsv & 2 && render->stencil.attachment == clear->attachment)
        render->stencil.store_action = WMTStoreActionDontCare;
    }
    if (former->type == EncoderType::Render && latter->type == EncoderType::Resolve) {
      auto render = reinterpret_cast<RenderEncoderData *>(former);
      auto resolve = reinterpret_cast<ResolveEncoderData *>(latter);
      auto result = isResolveSignatureMatched(render, resolve);
      if (result.src) {
        result.src->store_action = WMTStoreActionStoreAndMultisampleResolve;
        result.src->resolve_attachment = result.dst;
        render->fence_update.merge(resolve->fence_update);
        render->fence_wait.merge(resolve->fence_wait);
        render->fence_wait.subtract(resolve->fence_update);

        currentFrameStatistics().resolve_pass_optimized++;
        resolve->~ResolveEncoderData();
        resolve->next = nullptr;
        resolve->type = EncoderType::Null;
        return DXMT_ENCODER_LIST_OP_SWAP; // carry on (RENDER -> RESOLVE -> RESOLVE -> ...)
      }
    }
    return hasDataDependency(latter, former) ? DXMT_ENCODER_LIST_OP_SYNCHRONIZE : DXMT_ENCODER_LIST_OP_SWAP;
  }

  if (former->type == EncoderType::Render) {
    auto r1 = reinterpret_cast<RenderEncoderData *>(latter);
    auto r0 = reinterpret_cast<RenderEncoderData *>(former);

    bool signature=isEncoderSignatureMatched(r0,r1);
    bool dependency=signature && r1->fence_wait_vertex.intersectedWith(r0->fence_update);
    if(tbdr_audit.active && dependency)++tbdr_audit.merge_dependency;
    if(signature && !dependency) {
      for (unsigned i = 0; i < r0->render_target_count; i++) {
        auto &a0 = r0->colors[i];
        auto &a1 = r1->colors[i];
        a1.load_action = a0.load_action;
        a1.clear_color = a0.clear_color;
      }

      r1->depth.load_action = r0->depth.load_action;
      r1->depth.clear_depth = r0->depth.clear_depth;
      r1->depth.store_action = r0->depth.store_action;
      r1->stencil.load_action = r0->stencil.load_action;
      r1->stencil.clear_stencil = r0->stencil.clear_stencil;
      r1->stencil.store_action = r0->stencil.store_action;

      if ((void *)r0->cmd_tail != &r0->cmd_head) {
        r0->cmd_tail->next.set(r1->cmd_head.next.get());
        r1->cmd_head.next.set(r0->cmd_head.next.get());
        r0->cmd_head.next.set(nullptr);
        r0->cmd_tail = (wmtcmd_base *)&r0->cmd_head;
      }
      r1->resource_read_stats.draws += r0->resource_read_stats.draws;
      r1->resource_read_stats.kept += r0->resource_read_stats.kept;
      r1->resource_read_stats.pruned += r0->resource_read_stats.pruned;
      r1->resource_read_stats.mixed += r0->resource_read_stats.mixed;
      r1->resource_read_stats.fallback += r0->resource_read_stats.fallback;
      r1->no_read_pipelines.insert(r1->no_read_pipelines.end(),
                                  r0->no_read_pipelines.begin(), r0->no_read_pipelines.end());
      r1->use_tessellation = r0->use_tessellation || r1->use_tessellation;
      r1->use_geometry = r0->use_geometry || r1->use_geometry;
      r1->use_emulated_so = r0->use_emulated_so || r1->use_emulated_so;
      std::move(
        r1->gs_arg_marshal_tasks.begin(),
        r1->gs_arg_marshal_tasks.end(),
        std::back_inserter(r0->gs_arg_marshal_tasks)
      );
      std::move(
        r1->ts_arg_marshal_tasks.begin(),
        r1->ts_arg_marshal_tasks.end(),
        std::back_inserter(r0->ts_arg_marshal_tasks)
      );
      r1->gs_arg_marshal_tasks = std::move(r0->gs_arg_marshal_tasks);
      r1->ts_arg_marshal_tasks = std::move(r0->ts_arg_marshal_tasks);
      r1->use_visibility_result = r0->use_visibility_result || r1->use_visibility_result;

      r1->fence_update.merge(r0->fence_update);
      r1->fence_wait.merge(r0->fence_wait);
      r1->fence_wait.subtract(r0->fence_update);
      r1->fence_update_vertex.merge(r0->fence_update_vertex);
      r1->fence_wait_vertex.merge(r0->fence_wait_vertex);
      r1->fence_wait_vertex.subtract(r0->fence_update_vertex);

      // just in case
      r1->fence_wait.subtract(r0->fence_update_vertex);
      /* 
      r1->fence_wait_vertex.subtract(r0->fence_update);
      does not make sense
      */

      currentFrameStatistics().render_pass_optimized++;
      r0->~RenderEncoderData();
      r0->next = nullptr;
      r0->type = EncoderType::Null;

      return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
    }
  }

  return hasDataDependency(latter, former) ? DXMT_ENCODER_LIST_OP_SYNCHRONIZE : DXMT_ENCODER_LIST_OP_SWAP;
}

bool
ArgumentEncodingContext::hasDataDependency(EncoderData *latter, EncoderData *former) {
  if (former->type == EncoderType::Render) {
    auto r0 = reinterpret_cast<RenderEncoderData *>(former);
    FenceSet fence_wait_r0 = r0->fence_wait.unionOf(r0->fence_wait_vertex);
    FenceSet fence_update_r0 = r0->fence_update_vertex.unionOf(r0->fence_update);
    if (latter->type == EncoderType::Render) {
      auto r1 = reinterpret_cast<RenderEncoderData *>(latter);
      FenceSet fence_wait_r1 = r1->fence_wait.unionOf(r1->fence_wait_vertex);
      FenceSet fence_update_r1 = r1->fence_update_vertex.unionOf(r1->fence_update);
      return fence_update_r0.intersectedWith(fence_wait_r1) || fence_update_r1.intersectedWith(fence_wait_r0);
    }
    return fence_update_r0.intersectedWith(latter->fence_wait) || latter->fence_update.intersectedWith(fence_wait_r0);
  }
  if (latter->type == EncoderType::Render) {
    auto r1 = reinterpret_cast<RenderEncoderData *>(latter);
    FenceSet fence_wait = r1->fence_wait.unionOf(r1->fence_wait_vertex);
    FenceSet fence_update = r1->fence_update_vertex.unionOf(r1->fence_update);
    return former->fence_update.intersectedWith(fence_wait) || fence_update.intersectedWith(former->fence_wait);
  }
  return former->fence_update.intersectedWith(latter->fence_wait) ||
         latter->fence_update.intersectedWith(former->fence_wait);
}

bool
ArgumentEncodingContext::isEncoderSignatureMatched(RenderEncoderData *r0, RenderEncoderData *r1) {
  auto reject=[&](uint64_t &reason){if(tbdr_audit.active)++reason;return false;};
  // Different maps change physical pixel layout and must never merge.
  if (r0->rasterization_rate_map.handle != r1->rasterization_rate_map.handle)
    return reject(tbdr_audit.merge_map);
  if(r0->rate_map_positions.handle!=r1->rate_map_positions.handle) return reject(tbdr_audit.merge_map);
  if(r0->rate_map_read.handle!=r1->rate_map_read.handle||r0->rate_map_read2.handle!=r1->rate_map_read2.handle) return reject(tbdr_audit.merge_map);
  // FIXME: it can be different?
  if (r0->render_target_count != r1->render_target_count)
    return reject(tbdr_audit.merge_layout);
  if (r0->dsv_planar_flags != r1->dsv_planar_flags)
    return reject(tbdr_audit.merge_layout);
  if (r0->dsv_readonly_flags != r1->dsv_readonly_flags)
    return reject(tbdr_audit.merge_layout);
  if (r0->render_target_array_length != r1->render_target_array_length)
    return reject(tbdr_audit.merge_layout);
  /**
  In case two encoder has different argument buffer
  It can be further optimized by inserting extra setBuffer() calls
  but let's just simplify it, as it's a rather rare case.
  */
  if (r0->allocated_argbuf != r1->allocated_argbuf)
    return reject(tbdr_audit.merge_argbuf);
  if (r0->dsv_planar_flags & 1) {
    if (r0->depth.attachment != r1->depth.attachment)
      return reject(tbdr_audit.merge_attachment);
    if (r0->dsv_readonly_flags & 1) {
      if (r1->depth.load_action == WMTLoadActionClear)
        return reject(tbdr_audit.merge_action);
    } else {
      if (r0->depth.store_action != WMTStoreActionStore)
        return reject(tbdr_audit.merge_action);
      if (r1->depth.load_action != WMTLoadActionLoad)
        return reject(tbdr_audit.merge_action);
    }
  }
  if (r0->dsv_planar_flags & 2) {
    if (r0->stencil.attachment != r1->stencil.attachment)
      return reject(tbdr_audit.merge_attachment);
    if (r0->dsv_readonly_flags & 2) {
      if (r1->stencil.load_action == WMTLoadActionClear)
        return reject(tbdr_audit.merge_action);
    } else {
      if (r0->stencil.store_action != WMTStoreActionStore)
        return reject(tbdr_audit.merge_action);
      if (r1->stencil.load_action != WMTLoadActionLoad)
        return reject(tbdr_audit.merge_action);
    }
  }
  for (unsigned i = 0; i < r0->render_target_count; i++) {
    auto &a0 = r0->colors[i];
    auto &a1 = r1->colors[i];
    if (a0.attachment != a1.attachment)
      return reject(tbdr_audit.merge_attachment);
    if (a0.depth_plane != a1.depth_plane)
      return reject(tbdr_audit.merge_layout);
    if (!a0.attachment)
      continue;
    if (a0.store_action != WMTStoreActionStore)
      return reject(tbdr_audit.merge_action);
    if (a1.load_action != WMTLoadActionLoad)
      return reject(tbdr_audit.merge_action);
  }
  return true;
}

RenderEncoderColorAttachmentData *
ArgumentEncodingContext::isClearColorSignatureMatched(ClearEncoderData *clear, RenderEncoderData *render) {
  for (unsigned i = 0; i < render->render_target_count; i++) {
    auto &attachment = render->colors[i];
    if (attachment.attachment == clear->attachment) {
      return &attachment;
    }
  }
  return nullptr;
}

RenderEncoderDepthAttachmentData *
ArgumentEncodingContext::isClearDepthSignatureMatched(ClearEncoderData *clear, RenderEncoderData *render) {
  if ((clear->clear_dsv & 1) == 0)
    return nullptr;
  if (render->depth.attachment != clear->attachment)
    return nullptr;
  return &render->depth;
}

RenderEncoderStencilAttachmentData *
ArgumentEncodingContext::isClearStencilSignatureMatched(ClearEncoderData *clear, RenderEncoderData *render) {
  if ((clear->clear_dsv & 2) == 0)
    return nullptr;
  if (render->stencil.attachment != clear->attachment)
    return nullptr;
  return &render->stencil;
}

ArgumentEncodingContext::ResolveSignatureMatchResult
ArgumentEncodingContext::isResolveSignatureMatched(RenderEncoderData *render, ResolveEncoderData *resolve) {
  ResolveSignatureMatchResult ret{};
  for (unsigned i = 0; i < render->render_target_count; i++) {
    auto &color = render->colors[i];
    if (!color.attachment)
      continue;
    if (color.store_action != WMTStoreActionStore)
      continue;
    if (color.resolve_attachment)
      continue;
    if (color.attachment->allocation != resolve->src->allocation)
      continue;
    if (color.attachment->key == resolve->src->key) {
      ret.src = &color;
      ret.dst = resolve->dst;
      break;
    };
    auto &descriptor_src = resolve->src->allocation->descriptor;
    auto &descriptor_dst = resolve->dst->allocation->descriptor;
    auto color_format = descriptor_src->pixelFormat(color.attachment->key);
    // never create a reinterpreting view of a texture still waiting for PixelFormatView usage
    if (descriptor_src->needsPixelFormatViewUpgrade(color_format) ||
        descriptor_dst->needsPixelFormatViewUpgrade(color_format))
      continue;
    auto view_src_in_color_format = descriptor_src->checkViewUseFormat(resolve->src->key, color_format);
    if (color.attachment->key == view_src_in_color_format) {
      auto view_dst_in_color_format = descriptor_dst->checkViewUseFormat(resolve->dst->key, color_format);
      ret.src = &color;
      ret.dst = descriptor_dst->view(view_dst_in_color_format, resolve->dst->allocation);
      break;
    }
  }
  return ret;
}

template <>
WMT::Reference<WMT::ComputePipelineState>
SimpleCommandContext<ArgumentEncodingContext>::getComputePipeline(std::string name) {
  auto lib = ctx.lib.getLibrary();
  auto func = lib.newFunction(name.c_str());
  if (!func)
    return {};
  WMT::Reference<WMT::Error> err;
  auto pso = ctx.device_.newComputePipelineState(func, err);
  if (err) {
    ERR("Failed to create compute PSO: ", err.description().getUTF8String());
  }
  return pso;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::startComputePass() {
  ctx.startComputePass(0);
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::endPass() {
  ctx.endPass();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputePSO(WMT::ComputePipelineState pso, WMTSize tgsize) {
  auto &setpso = ctx.encodeComputeCommand<wmtcmd_compute_setpso>();
  setpso.type = WMTComputeCommandSetPSO;
  setpso.pso = pso;
  setpso.threadgroup_size = tgsize;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::dispatch(WMTSize size) {
  auto &dispatch = ctx.encodeComputeCommand<wmtcmd_compute_dispatch>();
  dispatch.type = WMTComputeCommandDispatchThreads;
  dispatch.size = size;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeTexture(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, int flags
) {
  auto &dst_ = ctx.access(texture, viewId, flags);
  auto &settex = ctx.encodeComputeCommand<wmtcmd_compute_settexture>();
  settex.type = WMTComputeCommandSetTexture;
  settex.texture = dst_.texture;
  settex.index = index;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeTexelBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint64_t viewId, int flags
) {
  auto [dst_, dst_sub_offset] = ctx.access(buffer, viewId, flags);
  auto &settexbuf = ctx.encodeComputeCommand<wmtcmd_compute_settexture>();
  settexbuf.type = WMTComputeCommandSetTexture;
  settexbuf.texture = dst_.texture;
  settexbuf.index = index;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint32_t offset, uint32_t length, int flags
) {
  auto [dst_, dst_sub_offset] = ctx.access(buffer, offset, length, flags);
  auto &setbuf = ctx.encodeComputeCommand<wmtcmd_compute_setbuffer>();
  setbuf.type = WMTComputeCommandSetBuffer;
  setbuf.buffer = dst_->buffer();
  setbuf.index = index;
  setbuf.offset = 0; // the `offset` and `length` parameter of this function are just for (potential) hazard tracking,
                     // which we don't need here
}

template <>
void *
SimpleCommandContext<ArgumentEncodingContext>::setComputeBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.encodeComputeCommand<wmtcmd_compute_setbytes>();
  setmeta.type = WMTComputeCommandSetBytes;
  void *temp = ctx.allocate_cpu_heap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

template <>
WMT::Library
SimpleCommandContext<ArgumentEncodingContext>::getDefaultLibrary() {
  return ctx.lib.getLibrary();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::startRenderPass() {
  auto render = ctx.startRenderPass(0, 0, 0, 0);
  render->render_target_width = 16384;
  render->render_target_height = 16384;
  render->render_target_array_length = 0;
  render->default_raster_sample_count = 1;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setColorAttachment(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, uint32_t depth_plane
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);

  encoder->colors[index].attachment = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write);
  encoder->colors[index].depth_plane = depth_plane;
  encoder->colors[index].load_action = WMTLoadActionLoad;
  encoder->colors[index].store_action = WMTStoreActionStore;
  encoder->render_target_count = std::max<uint32_t>(encoder->render_target_count, index + 1);
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->textureType() == WMTTextureType3D
                                            ? (texture->depth(viewId) - depth_plane)
                                            : texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setDepthStencilAttachment(
    const Rc<Texture> &texture, uint64_t viewId, uint32_t dsv_flag
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
  if (dsv_flag & 1) {
    encoder->depth.attachment = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write);
    encoder->depth.load_action = WMTLoadActionLoad;
    encoder->depth.store_action = WMTStoreActionStore;
  }
  if (dsv_flag & 2) {
    encoder->stencil.attachment = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write);
    encoder->stencil.load_action = WMTLoadActionLoad;
    encoder->stencil.store_action = WMTStoreActionStore;
  }
  encoder->dsv_planar_flags = dsv_flag;
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setRenderPSO(WMT::RenderPipelineState pso) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setpso>();
  cmd.type = WMTRenderCommandSetPSO;
  cmd.pso = pso;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setViewport(WMTViewport viewport) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setviewport>();
  cmd.type = WMTRenderCommandSetViewport;
  cmd.viewport = viewport;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setDepthStencilState(WMT::DepthStencilState dsso) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setdepthstencilstate>();
  cmd.type = WMTRenderCommandSetDepthStencilState;
  cmd.depth_stencil_state = dsso;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setScissorRect(WMTScissorRect rect) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setscissorrect>();
  cmd.type = WMTRenderCommandSetScissorRect;
  cmd.scissor_rect = rect;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setStencilReference(uint8_t stencil_ref) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setstencilref>();
  cmd.type = WMTRenderCommandSetStencilRef;
  cmd.stencil_ref = stencil_ref;
}

template <>
void *
SimpleCommandContext<ArgumentEncodingContext>::setFragmentBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.encodeRenderCommand<wmtcmd_render_setbytes>();
  setmeta.type = WMTRenderCommandSetFragmentBytes;
  void *temp = ctx.allocate_cpu_heap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::draw(
    WMTPrimitiveType primitive, uint32_t vertex_start, uint32_t vertex_count, int32_t base_instance,
    uint32_t instance_count
) {
  auto &draw = ctx.encodeRenderCommand<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = primitive;
  draw.vertex_start = vertex_start;
  draw.vertex_count = vertex_count;
  draw.base_instance = base_instance;
  draw.instance_count = instance_count;
}

} // namespace dxmt