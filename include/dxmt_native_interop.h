/*
 * Copyright 2026 Nick Kennedy
 *
 * This library is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation; either version 2.1 of the License, or (at
 * your option) any later version.
 */

#pragma once

#include <guiddef.h>

#ifdef __cplusplus
#include <d3d11.h>

/* Query an ID3D11Device for this optional interface. Import synchronously
 * resolves a live producer capability using dxmt_native_capability.h. These
 * names identify revocable broker ports, unlike legacy raw Metal metadata.
 * The producer keeps its broker
 * alive until this call completes; the returned resource owns the imported
 * Metal texture independently. No CPU staging or resource allocation occurs.
 * Only DEFAULT, single-mip/sample, non-cube Texture2D/Texture2DArray resources
 * with render-target and/or shader-resource bindings are supported initially.
 * Descriptors must exactly match the native texture. */
static const GUID DXMT_IID_NATIVE_DEVICE = {
    0xe95e65bc, 0xdde3, 0x41ba,
    {0xb9, 0x5e, 0xb3, 0x0d, 0x24, 0x80, 0xf4, 0x5b}};

/* Optional in-process interface. Object values are borrowed native Objective-C
 * pointers, valid only in this Wine process. Imports retain the exact object;
 * they never reopen a sharing handle, allocate replacement storage or copy.
 * The caller owns the input until import returns. GetMetalDevice is borrowed
 * for the lifetime of the D3D device. The old interface/IID is unchanged. */
static const GUID DXMT_IID_NATIVE_DEVICE2 = {
    0x5a6d2e1b, 0xb10a, 0x4ab7,
    {0x8a, 0xde, 0xd9, 0xa6, 0x4c, 0x41, 0x72, 0x83}};
struct ID3D11Fence;
struct IDXMTNativeDevice2 : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetMetalDevice(UINT64 *device) = 0;
  virtual HRESULT STDMETHODCALLTYPE ImportMetalTexture(UINT64 texture,
      const D3D11_TEXTURE2D_DESC *desc, ID3D11Texture2D **out) = 0;
  virtual HRESULT STDMETHODCALLTYPE ImportMetalSharedEvent(UINT64 event, ID3D11Fence **out) = 0;
};
/* Optional, in-process: publish an existing DEFAULT Texture2D for other
 * processes, as if it had been created with D3D11_RESOURCE_MISC_SHARED.
 * Returns the legacy (KMT) handle for ID3D11Device::OpenSharedResource; it
 * stays valid as long as this texture lives. Only textures whose Metal
 * storage is shareable (for example images imported with
 * ImportMetalTexture from newSharedTextureWithDescriptor:) can be
 * published; others return DXGI_ERROR_UNSUPPORTED. Repeated calls return
 * the same handle. No storage is copied. */
static const GUID DXMT_IID_NATIVE_DEVICE3 = {
    0x3c9b7f0e, 0x6a41, 0x4d2e,
    {0x9b, 0x77, 0x58, 0x12, 0xc4, 0x0e, 0xa1, 0x6d}};
struct IDXMTNativeDevice3 : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE CreateSharedTextureHandle(ID3D11Texture2D *texture, HANDLE *handle) = 0;
};
/* Optional, in-process: end a frame for an application that never calls
 * IDXGISwapChain::Present, such as an OpenXR application at xrEndFrame.
 * Does what Present does apart from presenting: commits the immediate
 * context's work, starts a new DXMT frame (per-frame statistics, frame
 * captures with DXMT_CAPTURE_FRAME) and applies the maximum frame latency,
 * which can block the caller until an earlier frame's GPU work completes.
 * Call it from the thread that owns the immediate context, at most once per
 * application frame, and not from an application that also presents. */
static const GUID DXMT_IID_NATIVE_DEVICE4 = {
    0x8e2f4c61, 0x0d7b, 0x4b39,
    {0xa1, 0x5c, 0x26, 0x93, 0xe7, 0x4f, 0x08, 0xd2}};
struct IDXMTNativeDevice4 : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE EndFrame() = 0;
};
/* Experimental in-process, immediate-context-only rendering extension.
 * map is a borrowed MTLRasterizationRateMap on this device with one layer.
 * Retains it synchronously and snapshots it in command order for subsequent
 * draw passes; zero disables the map. Caller supplies compatible attachments,
 * logical viewports/scissors and handles reconstruction before ordinary texture
 * sampling. This does not foveate an unmodified renderer automatically.
 * Deferred command lists and layered rate maps are outside this first proof. */
static const GUID DXMT_IID_NATIVE_CONTEXT1 = {
    0x0a17f61b, 0x61e9, 0x488c,
    {0xa6, 0x7d, 0x53, 0xe1, 0xf4, 0x9c, 0x07, 0xb8}};
struct IDXMTNativeContext1 : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE SetRasterizationRateMap(UINT64 map) = 0;
};
/* Explicit per-resource binding. Immediate context only; DEFAULT, single-mip,
 * single-sample, non-array colour RTs. The caller uses a compatible single
 * colour render pass without depth. The binding does not apply to other RTs,
 * and follows the resource through view changes. Null map removes it. */
static const GUID DXMT_IID_NATIVE_CONTEXT2 = {
    0x43564649, 0xb3b8, 0x4ee3, {0x8a, 0xdd, 0x2c, 0x86, 0x77, 0x9b, 0x3a, 0x50}};
struct IDXMTNativeContext2 : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE SetRenderTargetRasterizationRateMap(ID3D11Texture2D *target, UINT64 map) = 0;
};
struct IDXMTNativeDevice : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE ImportSharedTexture(
      const char *bootstrap_name, const D3D11_TEXTURE2D_DESC *desc,
      ID3D11Texture2D **texture) = 0;
  /* The imported fence supports context Signal/Wait and GetCompletedValue.
   * CreateSharedHandle is unsupported: no Windows kernel handle is created. */
  virtual HRESULT STDMETHODCALLTYPE ImportSharedEvent(
      const char *bootstrap_name, ID3D11Fence **fence) = 0;
};
#endif

/*
 * Stable DXMT private-data keys for consumers that need to reopen D3D11
 * shared resources as their native macOS Metal objects.
 *
 * The payload for both keys is a NUL-terminated bootstrap registration name
 * stored in a fixed 54-byte buffer. Consumers must treat the name as opaque.
 *
 * These keys intentionally describe DXMT's native sharing mechanism rather
 * than any particular consumer (XR runtime, streamer, or compositor).
 */
#define DXMT_NATIVE_SHARE_NAME_SIZE 54

static const GUID DXMT_GUID_SHARED_TEXTURE_BOOTSTRAP_NAME = {
    0x6f5ee9b2, 0xe42a, 0x4f4d,
    {0x97, 0x82, 0x1c, 0x73, 0x0f, 0x54, 0x64, 0xb9}};

static const GUID DXMT_GUID_SHARED_FENCE_BOOTSTRAP_NAME = {
    0x8a1e78d5, 0x9762, 0x4f7a,
    {0xb0, 0xad, 0x1d, 0x62, 0xf6, 0xa4, 0x9d, 0x31}};

/*
 * Stay-warped foveation (DXMT_STAY_WARPED): the render-target sizes that took the most
 * draws in the last completed frame, busiest first, read with the D3D11 device's
 * GetPrivateData. A game that renders its scene below the output size (a screen
 * percentage) draws it at the first entry's size, which a foveation map must match to
 * be used. Entries with no draws are zero.
 */
struct DXMT_RATE_MAP_SCENE_SIZES {
  UINT64 frame;
  struct { UINT width, height, draws, passes; } sizes[4];
};

static const GUID DXMT_GUID_RATE_MAP_SCENE_SIZES = {
    0x6d777872, 0x7363, 0x4e65,
    {0x90, 0x02, 's', 'c', 'e', 'n', 'e', 0}};
