#pragma once

#include "com/com_guid.hpp"
#include "d3d11.h"

// my own interface of Mullion's Direct3D 11 device (ID3D11Device::QueryInterface), for a helper process that builds
// the pipelines of a game before it starts. an interface never changes once a build with it is out: what comes later
// gets a new one with its own IID, and every structure says its size

struct MULLION_PREWARM_CACHE_INFO {
  UINT Size; // sizeof(MULLION_PREWARM_CACHE_INFO), set by the caller
  UINT RecipeSchema;
  UINT AirconvVersion;
  UINT MetalVersion;
  UINT64 ShaderStoreVersion;
  // macOS paths in UTF-8, empty where there is none. two processes share pipelines only with the same Metal folder
  char MetalCachePath[1024];
  char ShaderStorePath[1024];
  char RecipeStorePath[1024];
};

struct MULLION_PREWARM_PROGRESS {
  UINT Size;           // sizeof(MULLION_PREWARM_PROGRESS), set by the caller
  UINT Recipes;        // those of this Mac's store and the seeds, each once
  UINT WantedShaders;  // the shaders they name
  UINT KnownShaders;   // of those, the ones the device has
  UINT Pending;        // queued or being built
  UINT Built;
  UINT Failed;
  UINT Skipped;        // never built here: a sampler emulation is unknown, or the device lacks a format
  UINT Unrecorded;     // pipelines this process drew with that have no recipe: geometry, tessellation, stream output
};

DEFINE_COM_INTERFACE("5d0c6b52-6a0f-4c0e-9d53-0f6b8f1b7a01", IMullionPrewarm)
    : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetCacheInfo(MULLION_PREWARM_CACHE_INFO *pInfo) = 0;
  // takes a MULLD11S seed (d3d11_pipeline_replay.hpp), whose bytes have this SHA-256, whole or not at all. it stays in
  // memory: a recipe of it is stored when the game draws with it
  virtual HRESULT STDMETHODCALLTYPE LoadSeed(const void *pSeed, UINT64 Size, const BYTE Sha256[32]) = 0;
  // S_FALSE for a shader no recipe names or the device already has. any thread may call it beside others
  virtual HRESULT STDMETHODCALLTYPE ProvideShader(const void *pBytecode, UINT64 Size) = 0;
  // queues every recipe whose shaders the device has and that wasn't queued yet, those used most first, behind
  // everything the device is asked for otherwise. S_FALSE when there was none
  virtual HRESULT STDMETHODCALLTYPE EnqueueReplay(UINT *pQueued) = 0;
  virtual HRESULT STDMETHODCALLTYPE PollProgress(MULLION_PREWARM_PROGRESS *pProgress) = 0;
  // leaves out what isn't started, which EnqueueReplay can queue again. what is started is finished: Pending says when
  virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;
  // returns once everything converted so far is stored, E_FAIL when a write since the last Flush failed. a caller that
  // notes the work as done waits for Pending to be 0 first
  virtual HRESULT STDMETHODCALLTYPE Flush() = 0;
};
