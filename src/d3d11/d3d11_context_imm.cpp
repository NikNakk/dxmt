#include "dxmt_native_interop.h"
#include <chrono>
#include <unordered_map>
#include "config/config.hpp"
#include "d3d11_context_state.hpp"
#include "d3d11_fence.hpp"
#include "d3d11_private.h"
#include "d3d11_query.hpp"
#include "dxmt_command_queue.hpp"
#include "d3d11_context_impl.cpp"
#include "dxmt_context.hpp"
#include "dxmt_staging.hpp"
#include "d3d11_replay_probe.hpp"
#include <unordered_set>

namespace dxmt {
struct ContextInternalState {
  using device_mutex_t = d3d11_device_mutex;
  CommandQueue &cmd_queue;
  bool has_dirty_op_since_last_event = false;
};


template<typename Object> Rc<Object> forward_rc(Rc<Object>& obj) {
  return std::move(obj);
}

using ImmediateContextBase = MTLD3D11DeviceContextImplBase<ContextInternalState>;

template <>
template <CommandWithContext<ArgumentEncodingContext> cmd>
void
ImmediateContextBase::EmitST(cmd &&fn) {
  CommandChunk *chk = ctx_state.cmd_queue.CurrentChunk();
  chk->emitcc(std::forward<cmd>(fn));
}

template <>
template <CommandWithContext<ArgumentEncodingContext> cmd>
void
ImmediateContextBase::EmitOP(cmd &&fn) {
  CommandChunk *chk = ctx_state.cmd_queue.CurrentChunk();
  chk->emitcc(std::forward<cmd>(fn));
  ctx_state.has_dirty_op_since_last_event = true;
}

template <>
template <typename T>
moveonly_list<T>
ImmediateContextBase::AllocateCommandData(size_t n) {
  CommandChunk *chk = ctx_state.cmd_queue.CurrentChunk();
  return moveonly_list<T>((T *)chk->allocate_cpu_heap(sizeof(T) * n, alignof(T)), n);
}

template <>
std::tuple<WMT::Buffer, uint64_t>
ImmediateContextBase::AllocateStagingBuffer(size_t size, size_t alignment) {
  return ctx_state.cmd_queue.AllocateStagingBuffer(size, alignment);
}

template <>
void
ImmediateContextBase::UseCopyDestination(Rc<StagingResource> &staging) {
  staging->useCopyDestination(ctx_state.cmd_queue.CurrentSeqId());
}

template <>
void
ImmediateContextBase::UseCopySource(Rc<StagingResource> &staging) {
  staging->useCopySource(ctx_state.cmd_queue.CurrentSeqId());
}

template <>
std::pair<BufferAllocation *, uint32_t>
ImmediateContextBase::GetDynamicBufferAllocation(Rc<DynamicBuffer> &dynamic) {
  return {dynamic->immediateName().ptr(), dynamic->immediateSuballocation()};
}

class MTLD3D11ImmediateContext : public ImmediateContextBase, public IDXMTNativeContext1, public IDXMTNativeContext2, public IDXMTReplayProbe, public IDXMTReplayPassProbe {
  const bool replay_enabled_=env::getEnvVar("DXMT_REPLAY_CAPTURE")=="1";
  bool replay_map_active_=false;
  Com<ReplayProbePacket> replay_packet_;
  std::unordered_set<ID3D11Asynchronous*> replay_queries_;

  struct AutoDepthTrackedDsv {
    ID3D11Resource *resource_key = nullptr;
    UINT subresource = 0;
    Com<ID3D11Texture2D> tex;
    UINT width = 0;
    UINT height = 0;
    UINT sample_count = 1;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT draw_count = 0;
    FLOAT clear_depth = 1.0f;
    uint64_t last_seq = 0;
  };
  struct AutoDepthSnapshot {
    Com<ID3D11Texture2D> tex;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    FLOAT clear_depth = 1.0f;
    bool valid = false;
  };
  static constexpr size_t kAutoDepthMaxTracked = 16;
  static constexpr UINT kAutoDepthMinDraws = 16;
  std::array<AutoDepthTrackedDsv, kAutoDepthMaxTracked> auto_depth_tracked_{};
  std::array<AutoDepthSnapshot, 2> auto_depth_snapshots_{};
  UINT auto_depth_next_slot_ = 0;
  uint64_t auto_depth_seq_ = 0;
  bool auto_depth_in_hook_ = false;
  bool auto_depth_msaa_logged_ = false;
  bool auto_depth_active_logged_ = false;

  bool AutoDepthInspectDsv(
      ID3D11DepthStencilView *pDSV, Com<ID3D11Texture2D> &out_tex,
      D3D11_TEXTURE2D_DESC &out_desc, UINT &out_subresource
  ) {
    if (!pDSV)
      return false;
    Com<ID3D11Resource> res;
    pDSV->GetResource(&res);
    if (!res)
      return false;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&out_tex))) || !out_tex)
      return false;
    out_tex->GetDesc(&out_desc);
    if (out_desc.Width < 512 || out_desc.Height < 512)
      return false;
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc = {};
    pDSV->GetDesc(&dsv_desc);
    UINT mip = 0, slice = 0;
    switch (dsv_desc.ViewDimension) {
    case D3D11_DSV_DIMENSION_TEXTURE2D:
      mip = dsv_desc.Texture2D.MipSlice;
      break;
    case D3D11_DSV_DIMENSION_TEXTURE2DARRAY:
      if (dsv_desc.Texture2DArray.ArraySize != 1)
        return false;
      mip = dsv_desc.Texture2DArray.MipSlice;
      slice = dsv_desc.Texture2DArray.FirstArraySlice;
      break;
    case D3D11_DSV_DIMENSION_TEXTURE2DMS:
      break;
    case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY:
      if (dsv_desc.Texture2DMSArray.ArraySize != 1)
        return false;
      slice = dsv_desc.Texture2DMSArray.FirstArraySlice;
      break;
    default:
      return false;
    }
    if (mip != 0) // The snapshot uses the full resource extent.
      return false;
    out_subresource = D3D11CalcSubresource(mip, slice, out_desc.MipLevels ? out_desc.MipLevels : 1);
    return true;
  }

  AutoDepthTrackedDsv *AutoDepthFindOrInsert(
      ID3D11Texture2D *tex, const D3D11_TEXTURE2D_DESC &desc, UINT subresource
  ) {
    ID3D11Resource *key = tex;
    AutoDepthTrackedDsv *oldest = &auto_depth_tracked_[0];
    for (auto &entry : auto_depth_tracked_) {
      if (entry.resource_key == key && entry.subresource == subresource) {
        entry.width = desc.Width;
        entry.height = desc.Height;
        entry.sample_count = desc.SampleDesc.Count ? desc.SampleDesc.Count : 1;
        entry.format = desc.Format;
        return &entry;
      }
      if (entry.resource_key == nullptr) {
        oldest = &entry;
        break;
      }
      if (entry.last_seq < oldest->last_seq) {
        oldest = &entry;
      }
    }
    oldest->resource_key = key;
    oldest->subresource = subresource;
    oldest->tex = tex;
    oldest->width = desc.Width;
    oldest->height = desc.Height;
    oldest->sample_count = desc.SampleDesc.Count ? desc.SampleDesc.Count : 1;
    oldest->format = desc.Format;
    oldest->draw_count = 0;
    oldest->clear_depth = 1.0f;
    oldest->last_seq = ++auto_depth_seq_;
    return oldest;
  }

  bool AutoDepthCopyIntoSlot(AutoDepthSnapshot &slot, const AutoDepthTrackedDsv &src) {
    if (!src.tex || src.sample_count == 0)
      return false;
    if (!slot.tex || slot.width != src.width || slot.height != src.height || slot.format != src.format) {
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = src.width;
      desc.Height = src.height;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = src.format;
      desc.SampleDesc = {1, 0};
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
      slot.tex = nullptr;
      if (FAILED(m_parent->CreateTexture2D(&desc, nullptr, &slot.tex)) || !slot.tex) {
        slot.valid = false;
        return false;
      }
      slot.width = src.width;
      slot.height = src.height;
      slot.format = src.format;
    }
    if (src.sample_count == 1) {
      CopySubresourceRegion(slot.tex.ptr(), 0, 0, 0, 0, src.tex.ptr(), src.subresource, nullptr);
    } else {
      // Hardware Metal multisample depth resolve (sample 0) into the 1x snapshot texture.
      auto *src_common = static_cast<D3D11ResourceCommon *>(static_cast<ID3D11Resource *>(src.tex.ptr()));
      auto *dst_common = static_cast<D3D11ResourceCommon *>(static_cast<ID3D11Resource *>(slot.tex.ptr()));
      if (!src_common || !dst_common || !src_common->texture() || !dst_common->texture()) {
        slot.valid = false;
        return false;
      }
      InvalidateCurrentPass();
      EmitOP([src_tex = src_common->texture(),
              dst_tex = dst_common->texture(),
              src_slice = src.subresource](ArgumentEncodingContext &enc) mutable {
        TextureViewDescriptor src_view_desc;
        src_view_desc.format = src_tex->pixelFormat();
        src_view_desc.type = src_tex->textureType();
        src_view_desc.arraySize = 1;
        src_view_desc.firstArraySlice = src_slice;
        src_view_desc.miplevelCount = 1;
        src_view_desc.firstMiplevel = 0;

        TextureViewDescriptor dst_view_desc;
        dst_view_desc.format = dst_tex->pixelFormat();
        dst_view_desc.type = WMTTextureType2D;
        dst_view_desc.arraySize = 1;
        dst_view_desc.firstArraySlice = 0;
        dst_view_desc.miplevelCount = 1;
        dst_view_desc.firstMiplevel = 0;

        auto src_view = src_tex->createView(src_view_desc);
        auto dst_view = dst_tex->createView(dst_view_desc);
        enc.resolveDepthTexture(std::move(src_tex), src_view, std::move(dst_tex), dst_view);
      });
      if (!auto_depth_msaa_logged_) {
        Logger::info(str::format(
            "DXMT_AUTO_DEPTH: resolving MSAA depth buffer (",
            src.width, "x", src.height, " samples=", src.sample_count, " format=", src.format, ")"));
        auto_depth_msaa_logged_ = true;
      }
    }
    slot.clear_depth = src.clear_depth;
    slot.valid = true;
    return true;
  }

  void AutoDepthOnPreDraw() override {
    if (auto_depth_in_hook_ || !state_.OutputMerger.DSV)
      return;
    auto_depth_in_hook_ = true;
    Com<ID3D11Texture2D> tex;
    D3D11_TEXTURE2D_DESC desc = {};
    UINT subresource = 0;
    if (AutoDepthInspectDsv(state_.OutputMerger.DSV.ptr(), tex, desc, subresource)) {
      if (auto *entry = AutoDepthFindOrInsert(tex.ptr(), desc, subresource)) {
        entry->draw_count++;
        entry->last_seq = ++auto_depth_seq_;
      }
    }
    auto_depth_in_hook_ = false;
  }

  void AutoDepthOnPreClearDepth(ID3D11DepthStencilView *pDSV, UINT ClearFlags, FLOAT Depth) override {
    if (auto_depth_in_hook_ || !pDSV || !(ClearFlags & D3D11_CLEAR_DEPTH))
      return;
    auto_depth_in_hook_ = true;
    Com<ID3D11Texture2D> tex;
    D3D11_TEXTURE2D_DESC desc = {};
    UINT subresource = 0;
    if (AutoDepthInspectDsv(pDSV, tex, desc, subresource)) {
      if (auto *entry = AutoDepthFindOrInsert(tex.ptr(), desc, subresource)) {
        if (entry->draw_count >= kAutoDepthMinDraws) {
          // A pending eye must survive later clears until the consumer asks for it.
          auto &pending = auto_depth_snapshots_[auto_depth_next_slot_];
          if (!pending.valid && AutoDepthCopyIntoSlot(pending, *entry))
            auto_depth_next_slot_ ^= 1;
        }
        entry->draw_count = 0;
        entry->clear_depth = Depth;
        entry->last_seq = ++auto_depth_seq_;
      }
    }
    auto_depth_in_hook_ = false;
  }
public:
  MTLD3D11ImmediateContext(MTLD3D11Device *pDevice, CommandQueue &cmd_queue) :
      ImmediateContextBase(pDevice, ctx_state, pDevice->mutex),
      cmd_queue(cmd_queue),
      ctx_state({cmd_queue}),
      d3dmt_(static_cast<ID3D11DeviceContext *>(this), mutex) {
        auto_depth_enabled_ = (env::getEnvVar("DXMT_AUTO_DEPTH") == "1");
        if (auto_depth_enabled_) {
          Logger::info("DXMT_AUTO_DEPTH enabled on immediate context");
        }
        cmd_queue.ownership_diagnostics = mutex.ownership_diagnostics;
        ignore_map_flag_no_wait_ = Config::getInstance().getOption<bool>("d3d11.ignoreMapFlagNoWait", false);
      }

  ~MTLD3D11ImmediateContext() override {
    RejectReplayDraw();
    mutex.ownership_diagnostics->active.fetch_sub(ownership_windows_.size(), std::memory_order_relaxed);
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == DXMT_IID_REPLAY_PASS_PROBE) {
      *ppvObject = static_cast<IDXMTReplayPassProbe *>(this);
      AddRef();return S_OK;
    }
    if (riid == DXMT_IID_REPLAY_PROBE) {
      *ppvObject = static_cast<IDXMTReplayProbe *>(this);
      AddRef();
      return S_OK;
    }
    if (riid == DXMT_IID_NATIVE_CONTEXT2) {
      *ppvObject = static_cast<IDXMTNativeContext2 *>(this);
      AddRef();
      return S_OK;
    }
    if (riid == DXMT_IID_NATIVE_CONTEXT1) {
      *ppvObject = static_cast<IDXMTNativeContext1 *>(this);
      AddRef();
      return S_OK;
    }

    if (riid == __uuidof(ID3D11Multithread)) {
      *ppvObject = ref(&d3dmt_);
      return S_OK;
    }

    if (riid == __uuidof(ID3D11VideoContext)) {
      WARN("QueryInterface: ID3D11VideoContext requested, not implemented");
      return E_NOINTERFACE;
    }

    return ImmediateContextBase::QueryInterface(riid, ppvObject);
  }

  ULONG STDMETHODCALLTYPE
  AddRef() override {
    uint32_t refCount = this->refcount++;
    if (unlikely(!refCount))
      this->m_parent->AddRef();

    return refCount + 1;
  }

  ULONG STDMETHODCALLTYPE
  Release() override {
    uint32_t refCount = --this->refcount;
    D3D11_ASSERT(refCount != ~0u && "try to release a 0 reference object");
    if (unlikely(!refCount))
      this->m_parent->Release();

    return refCount;
  }

  HRESULT STDMETHODCALLTYPE CaptureNextDraw(UINT64 budget, IDXMTReplayPacket **out) override {
    if(!out)return E_POINTER;
    *out=nullptr;
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    if(!replay_enabled_)return DXGI_ERROR_UNSUPPORTED;
    if(replay_capture_pending_)return DXGI_ERROR_INVALID_CALL;
    if(!budget || budget>64*1024*1024)return E_INVALIDARG;
    replay_packet_=new ReplayProbePacket(budget);
    // Com adds a reference; balance the constructor's initial reference.
    replay_packet_->Release();
    *out=ref(static_cast<IDXMTReplayPacket*>(replay_packet_.ptr()));
    replay_capture_pending_=true;return S_OK;
  }

  HRESULT STDMETHODCALLTYPE BeginPassCapture(UINT64 budget,UINT max_draws,IDXMTReplayPacket **out) override {
    if(!out)return E_POINTER;
    *out=nullptr;
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    if(!replay_enabled_)return DXGI_ERROR_UNSUPPORTED;
    if(replay_capture_pending_)return DXGI_ERROR_INVALID_CALL;
    if(!budget || budget>64*1024*1024 || !max_draws || max_draws>16)return E_INVALIDARG;
    replay_packet_=new ReplayProbePacket(budget,max_draws,true);replay_packet_->Release();
    *out=ref(static_cast<IDXMTReplayPacket*>(replay_packet_.ptr()));replay_capture_pending_=true;return S_OK;
  }

  HRESULT STDMETHODCALLTYPE EndPassCapture() override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    if(!replay_capture_pending_ || !replay_packet_->isPass())return DXGI_ERROR_INVALID_CALL;
    auto result=replay_packet_->finish();replay_capture_pending_=false;replay_packet_=nullptr;return result;
  }

  void ReplayCaptureMutation(ID3D11Resource *resource=nullptr,bool input_update=false) override {
    if(!replay_packet_ || !replay_packet_->isPass())return;
    if(!input_update || replay_packet_->output(resource))RejectReplayDraw();
    else replay_packet_->invalidate(resource);
  }

  void RejectReplayDraw() override {
    replay_capture_pending_=false;
    if(replay_packet_)replay_packet_->fail();
    replay_packet_=nullptr;
  }

  void CaptureReplayDraw(UINT count, UINT start, bool indexed, INT base) override {
    replay_capture_pending_=false;
    auto vs=GetManagedShader<PipelineStage::Vertex>();auto ps=GetManagedShader<PipelineStage::Pixel>();
    // Each supported draw snapshots VS/PS state; no unrecorded GPU side effects.
    if(!vs || vs->reflection().UAVSlotMask || (ps && ps->reflection().UAVSlotMask) ||
       (indexed && !replay_packet_->isPass()) ||
       GetManagedShader<PipelineStage::Geometry>() || GetManagedShader<PipelineStage::Hull>() ||
       GetManagedShader<PipelineStage::Domain>() || state_.OutputMerger.NumRTVs!=1 ||
       state_.OutputMerger.UAVs.any_bound() || state_.StreamOutput.Targets.any_bound() ||
       state_.predicate || !replay_queries_.empty() || replay_map_active_ ||
       env::getEnvVar("DXMT_BASE_FOVEATION")=="1") replay_packet_->fail();
    else replay_packet_->capture(m_parent,static_cast<ID3D11DeviceContext1*>(this),count,start,indexed,base);
    if(replay_packet_->pending())replay_capture_pending_=true;
    else replay_packet_=nullptr;
  }

  HRESULT STDMETHODCALLTYPE SetRasterizationRateMap(UINT64 map) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    if(replay_capture_pending_)ReplayCaptureMutation();
    if(map) replay_map_active_=true;
    WMT::Reference<WMT::Object> retained;
    if (map) {
      auto handle = MTLDevice_retainRasterizationRateMap(m_parent->GetMTLDevice().handle, map);
      if (!handle) return E_INVALIDARG;
      retained = WMT::Reference<WMT::Object>(handle);
    }
    WMT::Reference<WMT::Buffer> positions;
    WMTSize logical={};
    if(map && env::getEnvVar("DXMT_RATE_MAP_POSITION")=="1") {
      auto buffer=MTLDevice_rateMapInversePositions(m_parent->GetMTLDevice().handle,map,&logical);
      if(!buffer) return E_INVALIDARG;
      positions=WMT::Reference<WMT::Buffer>(buffer);
    }
    InvalidateCurrentPass(true);
    EmitST([map = std::move(retained),positions=std::move(positions),logical,caller=(unsigned long)GetCurrentThreadId()](ArgumentEncodingContext &enc) mutable {
      if (layoutAuditFrame(enc.currentFrameId()))
        layoutAudit("map frame=%llu map=%p positions=%p logical=%ux%u thread=%lu", (unsigned long long)enc.currentFrameId(),
                    (void *)map.handle, (void *)positions.handle, unsigned(logical.width), unsigned(logical.height),
                    caller);
      enc.rasterization_rate_map = std::move(map);
      enc.rate_map_positions=std::move(positions);enc.rate_map_logical_size=logical;
    });
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetRenderTargetRasterizationRateMap(ID3D11Texture2D *target, UINT64 map) override {
    if(map) replay_map_active_=true;
    if (!target) return E_INVALIDARG;
    if(map && env::getEnvVar("DXMT_RATE_MAP_POSITION")=="1") return E_NOTIMPL;
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    if(replay_capture_pending_)ReplayCaptureMutation();
    ID3D11Device *owner = nullptr;
    target->GetDevice(&owner);
    bool own = owner == static_cast<ID3D11Device *>(m_parent);
    if (owner) owner->Release();
    if (!own) return E_INVALIDARG;
    D3D11_TEXTURE2D_DESC desc;
    target->GetDesc(&desc);
    if (desc.Usage != D3D11_USAGE_DEFAULT || desc.ArraySize != 1 || desc.MipLevels != 1 ||
        desc.SampleDesc.Count != 1 || !(desc.BindFlags & D3D11_BIND_RENDER_TARGET)) return E_INVALIDARG;
    auto texture = GetTexture(target);
    if (!texture) return E_INVALIDARG;
    WMT::Reference<WMT::Object> retained;
    if (map) {
      auto handle = MTLDevice_retainRasterizationRateMapForSize(m_parent->GetMTLDevice().handle, map, desc.Width, desc.Height);
      if (!handle) return E_INVALIDARG;
      retained = WMT::Reference<WMT::Object>(handle);
    }
    InvalidateCurrentPass(true);
    EmitST([texture = std::move(texture), map = std::move(retained)](ArgumentEncodingContext &enc) mutable {
      texture->rasterization_rate_map = std::move(map);
    });
    return S_OK;
  }

  void *
  MapDynamicBuffer(Rc<DynamicBuffer> &dynamic, uint64_t current_seq_id, uint64_t coherent_seq_id) {
    if (auto next_sub = dynamic->nextSuballocation()) {
      EmitST([allocation = dynamic->immediateName(), next_sub](ArgumentEncodingContext &enc) mutable {
        allocation->useSuballocation(next_sub);
      });
    } else {
      dynamic->updateImmediateName(current_seq_id, dynamic->allocate(coherent_seq_id), 0, false);
      EmitST([allocation = dynamic->immediateName(),
              buffer = Rc(dynamic->buffer)](ArgumentEncodingContext &enc) mutable {
        allocation->useSuballocation(0);
        auto _ = buffer->rename(forward_rc(allocation));
      });
    }

    return dynamic->immediateMappedMemory();
  }

  HRESULT
  STDMETHODCALLTYPE
  Map(ID3D11Resource *pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags,
      D3D11_MAPPED_SUBRESOURCE *pMappedResource) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    if(replay_capture_pending_ && MapType!=D3D11_MAP_READ)ReplayCaptureMutation(pResource,true);

    if (unlikely(!pResource))
      return E_INVALIDARG;
    UINT buffer_length = 0, &row_pitch = buffer_length;
    UINT bind_flag = 0, &depth_pitch = bind_flag;
    auto current_seq_id = cmd_queue.CurrentSeqId();
    auto coherent_seq_id = cmd_queue.CoherentSeqId();
    if (auto dynamic = GetDynamicBuffer(pResource, &buffer_length, &bind_flag)) {
      if (!pMappedResource)
        return E_INVALIDARG;
      switch (MapType) {
      case D3D11_MAP_READ:
      case D3D11_MAP_WRITE:
      case D3D11_MAP_READ_WRITE:
        return E_INVALIDARG;
      case D3D11_MAP_WRITE_DISCARD: {
        if (bind_flag & D3D11_BIND_VERTEX_BUFFER) {
          state_.InputAssembler.VertexBuffers.set_dirty();
        }
        if (bind_flag & D3D11_BIND_CONSTANT_BUFFER) {
          for (auto &stage : state_.ShaderStages) {
            stage.ConstantBuffers.set_dirty();
          }
        }
        if (bind_flag & D3D11_BIND_SHADER_RESOURCE) {
          for (auto &stage : state_.ShaderStages) {
            stage.SRVs.set_dirty();
          }
        }

        pMappedResource->pData = MapDynamicBuffer(dynamic, current_seq_id, coherent_seq_id);
        pMappedResource->RowPitch = buffer_length;
        pMappedResource->DepthPitch = buffer_length;
        break;
      }
      case D3D11_MAP_WRITE_NO_OVERWRITE: {
        pMappedResource->pData = dynamic->immediateMappedMemory();
        pMappedResource->RowPitch = buffer_length;
        pMappedResource->DepthPitch = buffer_length;
        break;
      }
      }
      return S_OK;
    }
    if (auto dynamic = GetDynamicTexture(pResource, Subresource, &row_pitch, &depth_pitch)) {
      if (!pMappedResource)
        return E_INVALIDARG;
      switch (MapType) {
      case D3D11_MAP_READ:
      case D3D11_MAP_WRITE:
      case D3D11_MAP_READ_WRITE:
      case D3D11_MAP_WRITE_NO_OVERWRITE:
        return E_INVALIDARG;
      case D3D11_MAP_WRITE_DISCARD: {
        for (auto &stage : state_.ShaderStages) {
          stage.SRVs.set_dirty();
        }

        pMappedResource->pData = MapDynamicBuffer(dynamic, current_seq_id, coherent_seq_id);
        pMappedResource->RowPitch = row_pitch;
        pMappedResource->DepthPitch = depth_pitch;
        break;
      }
      }
      return S_OK;
    }
    if (auto dynamic = GetDynamicLinearTexture(pResource, &row_pitch, &depth_pitch)) {
      if (!pMappedResource)
        return E_INVALIDARG;
      switch (MapType) {
      case D3D11_MAP_READ:
      case D3D11_MAP_WRITE:
      case D3D11_MAP_READ_WRITE:
        return E_INVALIDARG;
      case D3D11_MAP_WRITE_DISCARD: {
        for (auto &stage : state_.ShaderStages) {
          stage.SRVs.set_dirty();
        }

        dynamic->updateImmediateName(current_seq_id, dynamic->allocate(coherent_seq_id), false);
        EmitST([allocation = dynamic->immediateName(),
              texture = Rc(dynamic->texture)](ArgumentEncodingContext &enc) mutable {
          auto _ = texture->rename(forward_rc(allocation));
        });

        pMappedResource->pData = dynamic->mappedMemory();
        pMappedResource->RowPitch = row_pitch;
        pMappedResource->DepthPitch = depth_pitch;
        break;
      }
      case D3D11_MAP_WRITE_NO_OVERWRITE: {
        pMappedResource->pData = dynamic->mappedMemory();
        pMappedResource->RowPitch = row_pitch;
        pMappedResource->DepthPitch = depth_pitch;
        break;
      }
      }
      return S_OK;
    }
    if (auto staging = GetStagingResource(pResource, Subresource)) {
      if (!pMappedResource)
        return E_INVALIDARG;

      if (MapType > 3 || MapType == 0)
        return E_INVALIDARG;

      if (ignore_map_flag_no_wait_)
        MapFlags &= ~D3D11_MAP_FLAG_DO_NOT_WAIT;

      while (true) {
        auto result = staging->tryMap(coherent_seq_id, MapType & D3D11_MAP_READ, MapType & D3D11_MAP_WRITE);
        if (result == StagingMapResult::Mapped)
          return E_FAIL;
        if (result == StagingMapResult::Renamable) {
          // when write to a buffer that is gpu-readonly
          auto next_name = staging->allocate(coherent_seq_id);
          // can't guarantee a full overwrite
          std::memcpy(staging->mappedMemory(next_name), staging->mappedImmediateMemory(), staging->length);
          staging->updateImmediateName(current_seq_id, next_name);
          EmitST([staging, next_name](ArgumentEncodingContext &enc) mutable { 
            auto _ = staging->buffer()->rename(staging->allocation(next_name));
          });
          result = StagingMapResult::Mappable;
        }
        if (result == StagingMapResult::Mappable) {
          TRACE("staging map ready");
          pMappedResource->pData = staging->mappedImmediateMemory();
          pMappedResource->RowPitch = staging->bytesPerRow;
          pMappedResource->DepthPitch = staging->bytesPerImage;
          return S_OK;
        }
        if (MapFlags & D3D11_MAP_FLAG_DO_NOT_WAIT) {
          return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        // even it's in a while loop
        // only the first flush will have effect
        // and the following calls are essentially no-op
        Flush();
        TRACE("staging map block");
        auto& statistics = cmd_queue.CurrentFrameStatistics();
        auto t0 = clock::now();
        cmd_queue.WaitCPUFence(coherent_seq_id + uint64_t(result));
        auto t1 = clock::now();
        statistics.sync_count++;
        statistics.sync_interval += (t1 - t0);
        current_seq_id = cmd_queue.CurrentSeqId();
        coherent_seq_id = cmd_queue.CoherentSeqId();
      };
    };
    if (pMappedResource == nullptr) {
      UNIMPLEMENTED("map-on-default: map");
    }
    return E_INVALIDARG;
  }

  void
  STDMETHODCALLTYPE
  Unmap(ID3D11Resource *pResource, UINT Subresource) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);

    if (unlikely(!pResource))
      return;
    UINT row_pitch = 0;
    UINT depth_pitch = 0;
    if (auto staging = GetStagingResource(pResource, Subresource)) {
      staging->unmap();
    };
    if (auto dynamic = GetDynamicTexture(pResource, Subresource, &row_pitch, &depth_pitch)) {
      BlitObject texture(device, pResource);
      UpdateTexture(TextureUpdateCommand(texture, Subresource, nullptr),
                    dynamic->buffer, row_pitch, depth_pitch);
    }
  }

  void
  STDMETHODCALLTYPE
  Begin(ID3D11Asynchronous *pAsync) override {
    if (unlikely(!pAsync))
      return;

    std::lock_guard<d3d11_device_mutex> lock(mutex);

    // in theory pAsync could be any of them: { Query, Predicate, Counter }.
    // However `Predicate` and `Counter` are not supported at all
    D3D11_QUERY_DESC desc;
    ((ID3D11Query *)pAsync)->GetDesc(&desc);
    if(replay_enabled_ && desc.Query!=D3D11_QUERY_TIMESTAMP_DISJOINT) {
      if(replay_capture_pending_)ReplayCaptureMutation();
      replay_queries_.insert(pAsync);
    }
    switch (desc.Query) {
    case D3D11_QUERY_TIMESTAMP_DISJOINT:
    case D3D11_QUERY_TIMESTAMP:
    case D3D11_QUERY_EVENT:
      break;
    case D3D11_QUERY_OCCLUSION:
    case D3D11_QUERY_OCCLUSION_PREDICATE: {
      if (auto query = static_cast<MTLD3D11OcclusionQuery *>(pAsync)->Begin())
        EmitST([query = Rc(query)](ArgumentEncodingContext &enc) mutable {
          enc.beginVisibilityResultQuery(std::move(query));
        });
      break;
    }
    case D3D11_QUERY_PIPELINE_STATISTICS: {
      // ignore
      break;
    }
    default:
      ERR("Unknown query type ", desc.Query);
      break;
    }
  }

  // See Begin()
  void
  STDMETHODCALLTYPE
  End(ID3D11Asynchronous *pAsync) override {
    if (unlikely(!pAsync))
      return;

    std::lock_guard<d3d11_device_mutex> lock(mutex);

    if(replay_enabled_)replay_queries_.erase(pAsync);
    D3D11_QUERY_DESC desc;
    ((ID3D11Query *)pAsync)->GetDesc(&desc);
    switch (desc.Query) {
    case D3D11_QUERY_TIMESTAMP_DISJOINT:
    case D3D11_QUERY_EVENT: {
      if (ctx_state.has_dirty_op_since_last_event) {
        auto event_id = cmd_queue.GetNextEventSeqId();
        static_cast<MTLD3D11EventQuery *>(pAsync)->Issue(event_id);
        InvalidateCurrentPass(true);
        EmitOP([event_id](ArgumentEncodingContext &enc) mutable {
          enc.signalEvent(event_id);
        });
        promote_flush = true;
        ctx_state.has_dirty_op_since_last_event = false;
      } else {
        static_cast<MTLD3D11EventQuery *>(pAsync)->Issue(cmd_queue.GetCurrentEventSeqId());
      }
      break;
    }
    case D3D11_QUERY_TIMESTAMP: {
      if (auto query = static_cast<MTLD3D11TimestampQuery *>(pAsync)->End()) {
        InvalidateCurrentPass(true);
        EmitOP([query = Rc(query)](ArgumentEncodingContext &enc) mutable {
          enc.sampleTimestamp(std::move(query));
        });
        promote_flush = true;
      }
      break;
    }
    case D3D11_QUERY_OCCLUSION:
    case D3D11_QUERY_OCCLUSION_PREDICATE: {
      if (auto query = static_cast<MTLD3D11OcclusionQuery *>(pAsync)->End())
        EmitST([query = Rc(query)](ArgumentEncodingContext &enc) mutable {
          enc.endVisibilityResultQuery(std::move(query));
        });
      promote_flush = true;
      break;
    }
    case D3D11_QUERY_PIPELINE_STATISTICS: {
      // ignore
      break;
    }
    default:
      ERR("Unknown query type ", desc.Query);
      break;
    }
  }

  HRESULT
  STDMETHODCALLTYPE
  GetData(ID3D11Asynchronous *pAsync, void *pData, UINT DataSize, UINT GetDataFlags) override {
    if (!pAsync || (DataSize && !pData))
      return E_INVALIDARG;

    // Allow dataSize to be zero
    if (DataSize && DataSize != pAsync->GetDataSize())
      return E_INVALIDARG;

    HRESULT hr = S_FALSE;

    D3D11_QUERY_DESC desc;
    ((ID3D11Query *)pAsync)->GetDesc(&desc);
    switch (desc.Query) {
    case D3D11_QUERY_EVENT:
    case D3D11_QUERY_TIMESTAMP_DISJOINT: {
      switch (static_cast<MTLD3D11EventQuery *>(pAsync)->CheckEventState(cmd_queue.SignaledEventSeqId())) {
      case EventState::Pending:
        break;
      case EventState::Stall:
        GetDataFlags &= ~D3D11_ASYNC_GETDATA_DONOTFLUSH;
        break;
      case EventState::Signaled:
        hr = S_OK;
        break;
      case EventState::Invalid:
        return DXGI_ERROR_INVALID_CALL;
      }
      break;
    }
    default:
      break;
    }
    switch (desc.Query) {
    case D3D11_QUERY_EVENT: {
      if (pData)
        *static_cast<BOOL *>(pData) = (hr == S_OK);
      break;
    }
    case D3D11_QUERY_OCCLUSION: {
      uint64_t null_data;
      uint64_t *data_ptr = pData ? (uint64_t *)pData : &null_data;
      hr = static_cast<MTLD3D11OcclusionQuery *>(pAsync)->GetData(data_ptr);
      break;
    }
    case D3D11_QUERY_OCCLUSION_PREDICATE: {
      BOOL null_data;
      BOOL *data_ptr = pData ? (BOOL *)pData : &null_data;
      hr = static_cast<MTLD3D11OcclusionQuery *>(pAsync)->GetData(data_ptr);
      break;
    }
    case D3D11_QUERY_TIMESTAMP: {
      uint64_t null_data;
      uint64_t *data_ptr = pData ? (uint64_t *)pData : &null_data;
      hr = static_cast<MTLD3D11TimestampQuery *>(pAsync)->GetData(data_ptr);
      break;
    }
    case D3D11_QUERY_TIMESTAMP_DISJOINT: {
      if (pData) {
        (*static_cast<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT *>(pData)) = {1'000'000'000, FALSE};
      }
      break;
    }
    case D3D11_QUERY_PIPELINE_STATISTICS: {
      if (pData) {
        (*static_cast<D3D11_QUERY_DATA_PIPELINE_STATISTICS *>(pData)) = {};
      }
      return S_OK;
    }
    default:
      ERR("Unknown query type ", desc.Query);
      return E_FAIL;
    }
    if (hr == S_FALSE && (GetDataFlags & D3D11_ASYNC_GETDATA_DONOTFLUSH) == 0) {
      cmd_queue.CurrentFrameStatistics().event_stall++;
      Flush();
    }
    return hr;
  }

  void
  STDMETHODCALLTYPE
  Flush() override {
    Flush1(D3D11_CONTEXT_TYPE_ALL, NULL);
  }

  void
  STDMETHODCALLTYPE
  Flush1(D3D11_CONTEXT_TYPE Type, HANDLE hEvent) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    OwnershipWaitDiagnostics::Scope timing(mutex.ownership_diagnostics.get(), OwnershipWaitDiagnostics::Flush);

    if (ctx_state.has_dirty_op_since_last_event || promote_flush) {
      InvalidateCurrentPass(true);
      Commit();
    }
    if (hEvent) {
      auto shared_event_listener = cmd_queue.GetSharedEventListener();
      MTLSharedEvent_setWin32EventAtValue(
          cmd_queue.event, shared_event_listener, hEvent, cmd_queue.GetCurrentEventSeqId()
      );
    }
  }

  void PrepareFlush() override {
    InvalidateCurrentPass(true);
  }

  void
  STDMETHODCALLTYPE
  ExecuteCommandList(ID3D11CommandList *pCommandList, BOOL RestoreContextState) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    if(replay_capture_pending_)ReplayCaptureMutation();

    ResetEncodingContextState();

    Com<MTLD3D11CommandList, false> cmdlist = static_cast<MTLD3D11CommandList *>(pCommandList);
    auto seq_id = ctx_state.cmd_queue.CurrentSeqId();

    promote_flush = cmdlist->promote_flush;
    work_since_commit_ += cmdlist->work;

    auto query_list = AllocateCommandData<Rc<VisibilityResultQuery>>(cmdlist->visibility_query_count);
    for (const auto &[query, index] : cmdlist->issued_visibility_query) {
      query_list[index] = new VisibilityResultQuery();
      query->DoDeferredQuery(query_list[index].ptr());
    }

    for (const auto &query : cmdlist->issued_event_query) {
      End(query.ptr());
    }

    // Each execution samples into new query objects; the replayed list samples them in place.
    auto timestamp_list = AllocateCommandData<Rc<TimestampQuery>>(cmdlist->issued_timestamp_query.size());
    for (size_t i = 0; i < cmdlist->issued_timestamp_query.size(); i++) {
      timestamp_list[i] = cmdlist->issued_timestamp_query[i]->End();
    }
    if (!cmdlist->issued_timestamp_query.empty())
      promote_flush = true;

    for (const auto &staging : cmdlist->read_staging_resources) {
      staging->useCopySource(seq_id);
    }

    for (const auto &staging : cmdlist->written_staging_resources) {
      staging->useCopyDestination(seq_id);
    }

    for (const auto &used_dynamic : cmdlist->used_dynamic_buffers) {
      if (!used_dynamic.latest)
        continue;
      used_dynamic.buffer->updateImmediateName(seq_id, Rc(used_dynamic.allocation), used_dynamic.suballocation, true);
    }

    for (const auto &used_dynamic : cmdlist->used_dynamic_lineartextures) {
      if (!used_dynamic.latest)
        continue;
      used_dynamic.texture->updateImmediateName(seq_id, Rc(used_dynamic.allocation), true);
    }

    EmitOP([cmdlist = std::move(cmdlist), query_list = std::move(query_list),
            timestamp_list = std::move(timestamp_list)](ArgumentEncodingContext &enc) {
      // Finished command list should clean up the encoding context
      enc.pushDeferredVisibilityQueries(query_list.data());
      enc.pushDeferredTimestampQueries(timestamp_list.data());
      cmdlist->Execute(enc);
      enc.popDeferredTimestampQueries();
      enc.popDeferredVisibilityQueries();
    });

    // A large list (most of a frame, for engines that record on worker threads) is committed
    // at once, so its encoding and GPU work start before the rest of the frame is recorded.
    if (auto_commit_threshold_ && work_since_commit_ >= auto_commit_threshold_) {
      InvalidateCurrentPass(true);
      Commit();
    }

    if (RestoreContextState)
      RestoreEncodingContextState();
    else
      ResetD3D11ContextState();
  }

  HRESULT
  STDMETHODCALLTYPE
  FinishCommandList(BOOL RestoreDeferredContextState, ID3D11CommandList **ppCommandList) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);

    return DXGI_ERROR_INVALID_CALL;
  }

  D3D11_DEVICE_CONTEXT_TYPE
  STDMETHODCALLTYPE
  GetType() override {
    return D3D11_DEVICE_CONTEXT_IMMEDIATE;
  }

  // Diagnostic: DXMT_DEBUG_DUMP_PATH=Z:\\file.ppm writes the last rendered imported
  // (swapchain) image on Present number DXMT_DEBUG_DUMP_FRAME. Blocks that one frame.
  virtual void
  DebugDumpExternalTarget() override {
    static const auto path=env::getEnvVar("DXMT_DEBUG_DUMP_PATH");
    if(path.empty()) return;
    static const unsigned long frame=[]{auto v=env::getEnvVar("DXMT_DEBUG_DUMP_FRAME");return v.empty()?1200ul:std::strtoul(v.c_str(),nullptr,10);}();
    static unsigned long presents=0;
    if(++presents!=frame || !debug_dump_target_) return;
    Com<ID3D11Texture2D> source;
    if(FAILED(debug_dump_target_->QueryInterface(__uuidof(ID3D11Texture2D),reinterpret_cast<void **>(&source)))) return;
    D3D11_TEXTURE2D_DESC desc={};source->GetDesc(&desc);
    const bool bgra=desc.Format==DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if(!bgra && desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) return;
    static const unsigned dump_slice=unsigned(std::strtoul(env::getEnvVar("DXMT_DEBUG_DUMP_SLICE").c_str(),nullptr,10));
    const unsigned dump_subresource=dump_slice<desc.ArraySize ? dump_slice*desc.MipLevels : 0;
    desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=0;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;desc.MiscFlags=0;desc.MipLevels=desc.ArraySize=1;
    Com<ID3D11Texture2D> staging;
    if(FAILED(m_parent->CreateTexture2D(&desc,nullptr,&staging))) return;
    CopySubresourceRegion(staging.ptr(),0,0,0,0,source.ptr(),dump_subresource,nullptr);
    D3D11_MAPPED_SUBRESOURCE mapped={};
    if(FAILED(Map(staging.ptr(),0,D3D11_MAP_READ,0,&mapped))) return;
    if(auto file=std::fopen(path.c_str(),"wb")) {
      std::fprintf(file,"P6\n%u %u\n255\n",desc.Width,desc.Height);
      for(unsigned y=0;y<desc.Height;++y) {
        auto row=static_cast<const unsigned char *>(mapped.pData)+size_t(y)*mapped.RowPitch;
        for(unsigned x=0;x<desc.Width;++x) {
          unsigned char rgb[3]={row[4*x+(bgra?2:0)],row[4*x+1],row[4*x+(bgra?0:2)]};
          std::fwrite(rgb,1,3,file);
        }
      }
      std::fclose(file);
      Logger::info(str::format("DEBUG_DUMP wrote ",desc.Width,"x",desc.Height," present=",presents));
    }
    Unmap(staging.ptr(),0);
  }

  virtual void
  WaitUntilGPUIdle() override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    uint64_t seq = cmd_queue.CurrentSeqId();
    if(!InvalidateCurrentPass())
      Commit();
    cmd_queue.WaitCPUFence(seq);
  };

  HRESULT
  GetAutoDepthForEye(
      UINT Eye, UINT ExpectedWidth, UINT ExpectedHeight,
      ID3D11Texture2D **ppTexture, FLOAT *pClearDepth
  ) override {
    if (ppTexture)
      *ppTexture = nullptr;
    if (pClearDepth)
      *pClearDepth = 1.0f;
    if (!auto_depth_enabled_ || !ppTexture)
      return S_FALSE;

    std::lock_guard<d3d11_device_mutex> lock(mutex);
    auto dims_match = [&](UINT w, UINT h) -> bool {
      if (ExpectedWidth == 0 || ExpectedHeight == 0)
        return w >= 512 && h >= 512;
      int dw = static_cast<int>(w) - static_cast<int>(ExpectedWidth);
      int dh = static_cast<int>(h) - static_cast<int>(ExpectedHeight);
      return (dw >= -2 && dw <= 2) && (dh >= -2 && dh <= 2);
    };

    // Both eyes may have rendered into one DSV before the first Submit.
    // Consume the saved left eye before copying the still-active right eye.
    // Never borrow the other eye's slot on a miss.
    if (Eye > 1)
      return S_FALSE;
    auto &pending = auto_depth_snapshots_[Eye];
    if (pending.valid) {
      pending.valid = false;
      if (pending.tex && dims_match(pending.width, pending.height)) {
        *ppTexture = pending.tex.ref();
        if (pClearDepth)
          *pClearDepth = pending.clear_depth;
        return S_OK;
      }
    }

    // With immediate per-eye submission there may be no intervening clear.
    auto_depth_next_slot_ = Eye ^ 1;
    // 1. Prefer an active (un-cleared) eye-sized depth buffer with enough 3D draws.
    AutoDepthTrackedDsv *best = nullptr;
    for (auto &entry : auto_depth_tracked_) {
      if (!entry.tex || entry.draw_count < kAutoDepthMinDraws)
        continue;
      if (!dims_match(entry.width, entry.height))
        continue;
      if (!best || entry.draw_count > best->draw_count ||
          (entry.draw_count == best->draw_count && entry.last_seq > best->last_seq)) {
        best = &entry;
      }
    }
    if (best) {
      UINT slot_idx = Eye;
      auto_depth_in_hook_ = true;
      bool copied = AutoDepthCopyIntoSlot(auto_depth_snapshots_[slot_idx], *best);
      auto_depth_in_hook_ = false;
      best->draw_count = 0;
      if (copied && auto_depth_snapshots_[slot_idx].tex) {
        auto &snap = auto_depth_snapshots_[slot_idx];
        snap.valid = false;
        *ppTexture = snap.tex.ref();
        if (pClearDepth)
          *pClearDepth = snap.clear_depth;
        if (!auto_depth_active_logged_) {
          Logger::info(str::format(
              "DXMT_AUTO_DEPTH: capturing active eye depth ",
              snap.width, "x", snap.height, " format=", snap.format,
              " clear_depth=", snap.clear_depth));
          auto_depth_active_logged_ = true;
        }
        return S_OK;
      }
    }

    return S_FALSE;
  }

  void
  Commit() override {
    promote_flush = false;
    work_since_commit_ = 0;
    D3D11_ASSERT(cmdbuf_state == CommandBufferState::Idle);
    ctx_state.cmd_queue.CommitCurrentChunk();
    ctx_state.has_dirty_op_since_last_event = false;
  };

  HRESULT STDMETHODCALLTYPE Signal(ID3D11Fence *pFence, UINT64 Value) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    auto fence = static_cast<MTLD3D11Fence *>(pFence);

    InvalidateCurrentPass();
    EmitOP([event = fence->event, Value](ArgumentEncodingContext &enc) mutable {
      enc.signalEvent(std::move(event), Value);
    });
    Flush();

    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Wait(ID3D11Fence *pFence, UINT64 Value) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    auto fence = static_cast<MTLD3D11Fence *>(pFence);

    Flush();
    EmitOP([event = fence->event, Value](ArgumentEncodingContext &enc) mutable {
      enc.waitEvent(std::move(event), Value);
    });

    return S_OK;
  }

  UINT
  STDMETHODCALLTYPE
  GetContextFlags() override {
    return 0;
  }

  void
  STDMETHODCALLTYPE
  SwapDeviceContextState(ID3DDeviceContextState *pState, ID3DDeviceContextState **ppPreviousState) override {
    InitReturnPtr(ppPreviousState);

    if (!pState)
      return;

    std::lock_guard<d3d11_device_mutex> lock(mutex);

    ResetEncodingContextState();

    if (!state_object_)
      state_object_ = new MTLD3D11DeviceContextState(device);
    
    state_object_->state = std::move(state_);

    if (ppPreviousState)
      *ppPreviousState = state_object_.ref();

    state_object_ = static_cast<MTLD3D11DeviceContextState *>(pState);
    state_ = std::move(state_object_->state);
    
    RestoreEncodingContextState();
  }

  HRESULT
  AcquireSync(ID3D11Resource *pResource, UINT64 Key, DWORD dwMilliseconds) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    auto resource = GetResourceCommon(pResource);
    if (!resource->keyedMutex()) {
      DEBUG("share: AcquireSync on a resource without a keyed mutex: ", pResource);
      return DXGI_ERROR_INVALID_CALL;
    }
    HRESULT hr = resource->keyedMutex()->acquire(
        [&](uint64_t fence) {
          InvalidateCurrentPass(true);
          EmitOP([event = resource->keyedMutex()->sharedEvent(), fence](ArgumentEncodingContext &enc) mutable {
            enc.waitEvent(std::move(event), fence);
          });
          Flush();
        },
        Key, dwMilliseconds
    );
    if (hr == S_OK) {
      auto handle = resource->keyedMutex()->globalHandle();
      auto &diagnostics = *mutex.ownership_diagnostics;
      auto [entry, inserted] = ownership_windows_.try_emplace(handle,
          OwnershipWindow{diagnostics.snapshot(), std::chrono::steady_clock::now(), GetTickCount64()});
      if (inserted) diagnostics.active.fetch_add(1, std::memory_order_relaxed);
    }
    LogKeyedMutexCall("AcquireSync", resource->keyedMutex()->globalHandle(), Key, hr);
    return hr;
  }
  HRESULT
  ReleaseSync(ID3D11Resource *pResource, UINT64 Key) override {
    auto entered = std::chrono::steady_clock::now();
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    auto locked = std::chrono::steady_clock::now();
    auto signalled = locked;
    bool signalQueued = false;
    auto resource = GetResourceCommon(pResource);
    if (!resource->keyedMutex()) {
      DEBUG("share: ReleaseSync on a resource without a keyed mutex: ", pResource);
      return DXGI_ERROR_INVALID_CALL;
    }
    // Snapshot before the signal Flush so these categories describe app ownership,
    // including contention entering ReleaseSync, separately from release enqueue.
    auto &diagnostics = *mutex.ownership_diagnostics;
    auto waits_before_release = diagnostics.snapshot();
    auto release_entered_tick = GetTickCount64();
    auto release_fence = resource->keyedMutex()->nextReleaseFence();
    auto window = ownership_windows_.find(resource->keyedMutex()->globalHandle());
    HRESULT hr = resource->keyedMutex()->release(
        [&](uint64_t fence) {
          InvalidateCurrentPass(true);
          EmitOP([event = resource->keyedMutex()->sharedEvent(), fence](ArgumentEncodingContext &enc) mutable {
            enc.signalEvent(std::move(event), fence);
          });
          Flush();
          signalled = std::chrono::steady_clock::now();
          signalQueued = true;
        },
        Key
    );
    auto finished = std::chrono::steady_clock::now();
    auto milliseconds = [](auto duration) { return std::chrono::duration<double, std::milli>(duration).count(); };
    if (milliseconds(finished - entered) >= 10.0 || hr != S_OK) {
      static std::atomic<uint64_t> slowOrFailed = {0};
      uint64_t count = slowOrFailed.fetch_add(1, std::memory_order_relaxed) + 1;
      if (count <= 5 || count % 128 == 0) {
        WARN("ReleaseSync timing: handle=", resource->keyedMutex()->globalHandle(), " key=", Key,
             " hr=", hr, " lock_ms=", milliseconds(locked - entered),
             " enqueue_ms=", milliseconds(signalled - locked), " owner_ms=", milliseconds(finished - signalled),
             " signal_queued=", signalQueued, " count=", count);
      }
    }
    if (hr == S_OK && window != ownership_windows_.end()) {
      auto owned_ms = milliseconds(locked - window->second.ready);
      if (owned_ms >= 10.0) {
        uint64_t count = ++owned_wait_samples_;
        if (count <= 8 || count % 128 == 0) {
          auto delta_ms = [&](unsigned kind) {
            return double(waits_before_release.ns[kind] - window->second.waits.ns[kind]) / 1e6;
          };
          auto calls = [&](unsigned kind) {
            return waits_before_release.calls[kind] - window->second.waits.calls[kind];
          };
          WARN("KeyedMutex owned waits: pid=", GetCurrentProcessId(), " caller=", GetCurrentThreadId(),
               " handle=", resource->keyedMutex()->globalHandle(), " acquired_tick_ms=", window->second.tick,
               " release_entered_tick_ms=", release_entered_tick, " release_fence=", release_fence,
               " app_owned_ms=", owned_ms,
               " context_lock_ms=", delta_ms(OwnershipWaitDiagnostics::ContextLock),
               " flush_ms=", delta_ms(OwnershipWaitDiagnostics::Flush),
               " chunk_capacity_ms=", delta_ms(OwnershipWaitDiagnostics::ChunkCapacity),
               " cpu_fence_ms=", delta_ms(OwnershipWaitDiagnostics::CPUFence),
               " frame_latency_ms=", delta_ms(OwnershipWaitDiagnostics::FrameLatency),
               " swapchain_latency_ms=", delta_ms(OwnershipWaitDiagnostics::SwapchainLatency),
               " present_ms=", delta_ms(OwnershipWaitDiagnostics::Present),
               " lock_calls=", calls(OwnershipWaitDiagnostics::ContextLock),
               " flush_calls=", calls(OwnershipWaitDiagnostics::Flush),
               " capacity_calls=", calls(OwnershipWaitDiagnostics::ChunkCapacity),
               " cpu_fence_calls=", calls(OwnershipWaitDiagnostics::CPUFence),
               " frame_latency_calls=", calls(OwnershipWaitDiagnostics::FrameLatency),
               " swapchain_latency_calls=", calls(OwnershipWaitDiagnostics::SwapchainLatency),
               " present_calls=", calls(OwnershipWaitDiagnostics::Present), " count=", count);
        }
      }
      ownership_windows_.erase(window);
      diagnostics.active.fetch_sub(1, std::memory_order_relaxed);
    }
    LogKeyedMutexCall("ReleaseSync", resource->keyedMutex()->globalHandle(), Key, hr);
    return hr;
  }

private:
  /* Debug log of keyed mutex use: the first calls, then every 1000th, and
   * every failure. */
  void
  LogKeyedMutexCall(const char *call, D3DKMT_HANDLE handle, UINT64 key, HRESULT hr) {
    uint64_t count = keyed_mutex_calls_++;
    if (hr != S_OK || count < 64 || count % 1000 == 0)
      DEBUG("share: ", call, " mutex 0x", str::format(std::hex, handle), " key ", key, " -> 0x",
            str::format(std::hex, (uint32_t)hr), " (call ", count, ")");
  }
  struct OwnershipWindow {
    OwnershipWaitDiagnostics::Snapshot waits;
    std::chrono::steady_clock::time_point ready;
    uint64_t tick;
  };
  // Uses the same context serialization contract as command submission.
  std::unordered_map<D3DKMT_HANDLE, OwnershipWindow> ownership_windows_;
  uint64_t owned_wait_samples_ = 0;
  std::atomic<uint64_t> keyed_mutex_calls_ = 0;
  std::vector<Com<MTLD3D11OcclusionQuery>> pending_occlusion_queries;
  CommandQueue &cmd_queue;
  ContextInternalState ctx_state;
  std::atomic<uint32_t> refcount = 0;
  D3D11Multithread d3dmt_;
  bool ignore_map_flag_no_wait_;
  Com<MTLD3D11DeviceContextState, false> state_object_;
};

std::unique_ptr<MTLD3D11DeviceContextBase>
InitializeImmediateContext(MTLD3D11Device *pDevice, CommandQueue &cmd_queue) {
  return std::make_unique<MTLD3D11ImmediateContext>(pDevice, cmd_queue);
}

}; // namespace dxmt