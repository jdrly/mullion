#pragma once

#include "com/com_guid.hpp"
#include "com/com_pointer.hpp"
#include "d3d11_3.h"
#include "d3d11_multithread.hpp"
#include "dxgi_interfaces.h"
#include "mullion_device.hpp"
#include "mullion_format.hpp"
#include "mullion_texture.hpp"
#include "thread.hpp"
#include <atomic>
#include <utility>
#include <vector>

struct MTL_GRAPHICS_PIPELINE_DESC;
struct MTL_COMPUTE_PIPELINE_DESC;
struct IMTLD3D11RasterizerState;

DEFINE_COM_INTERFACE("3a3f085a-d0fe-4324-b0ae-fe04de18571c",
                     IMTLD3D11DeviceContext)
    : public ID3D11DeviceContext4 {
  virtual void WaitUntilGPUIdle() = 0;
  virtual void PrepareFlush() = 0;
  virtual void UnbindResource(ID3D11Resource *pResource) = 0;
  virtual void Commit() = 0;
  virtual HRESULT WaitEvent(WMT::SharedEvent event, UINT64 value, ID3D12Fence *fence) = 0;
  virtual HRESULT SignalFence(ID3D12Fence *fence, UINT64 value) = 0;
  virtual HRESULT ReturnResource(ID3D11Resource *resource, std::function<void(mullion::ArgumentEncodingContext &)> &&before) = 0;
  virtual void SOGetTargetsWithOffsets(UINT NumBuffers, REFIID riid, void ** ppSOTargets, UINT *pOffsets) = 0;
  virtual HRESULT AcquireSync(ID3D11Resource *pResource, UINT64 Key, DWORD dwMilliseconds) = 0;
  virtual HRESULT ReleaseSync(ID3D11Resource *pResource, UINT64 Key) = 0;
};

namespace mullion {

class MTLCompiledGraphicsPipeline;
class MTLCompiledComputePipeline;
class MTLCompiledGeometryPipeline;
class MTLCompiledTessellationMeshPipeline;
namespace replay {
struct SamplerFacts;
}

class MTLD3D11Device : public ID3D11Device5 {
public:

  virtual WMT::Device STDMETHODCALLTYPE GetMTLDevice() = 0;

  virtual HRESULT CreateGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC * pDesc,
                                         MTLCompiledGraphicsPipeline *
                                             *ppPipeline) = 0;

  virtual HRESULT CreateComputePipeline(MTL_COMPUTE_PIPELINE_DESC * pDesc,
                                        MTLCompiledComputePipeline *
                                            *ppPipeline) = 0;

  virtual HRESULT CreateGeometryPipeline(MTL_GRAPHICS_PIPELINE_DESC * pDesc,
                                             MTLCompiledGeometryPipeline *
                                                 *ppPipeline) = 0;

  virtual HRESULT CreateTessellationMeshPipeline(MTL_GRAPHICS_PIPELINE_DESC * pDesc,
                                             MTLCompiledTessellationMeshPipeline *
                                                 *ppPipeline) = 0;

  // stores the recipe of a pipeline that is drawn with, or counts one that has none (d3d11_pipeline_replay.hpp)
  virtual void RecordRecipe(const MTL_GRAPHICS_PIPELINE_DESC &desc, const replay::SamplerFacts &samplers,
                            const replay::SamplerFacts &pixel_samplers) = 0;
  virtual void RecordRecipe(const MTL_COMPUTE_PIPELINE_DESC &desc, const replay::SamplerFacts &samplers) = 0;

  virtual bool IsTraced() = 0;

  virtual IMTLD3D11RasterizerState *GetDefaultRasterizerState() = 0;

  virtual Device& GetMullionDevice() = 0;

  virtual void CreateCommandList(ID3D11CommandList** pCommandList) = 0;

  virtual FormatCapability GetMTLPixelFormatCapability(WMTPixelFormat Format) = 0;

  virtual IMTLD3D11DeviceContext *GetImmediateContextPrivate() = 0;

  virtual unsigned int GetDirectXVersion() = 0;

  d3d11_device_mutex mutex;
  bool shares_with_d3d12 = false;

  // the number of a render pass a context opens: above every earlier one's, and never 0
  uint64_t NextPassNumber() { return pass_number_.fetch_add(1, std::memory_order_relaxed) + 1; }

  // a view of `texture` in `format` that casts it without Metal's format view (Texture::deferFormatView) makes the
  // allocation with it the immediate context moves the texture to at its next operation, before the view's first use
  // (TakeFormatViewMoves). false where the allocation cannot be made
  bool PrepareFormatView(Texture *texture, WMTPixelFormat format);
  bool FormatViewMovesPending() const { return format_view_pending_.load(std::memory_order_acquire); }
  std::vector<std::pair<Rc<Texture>, Rc<TextureAllocation>>> TakeFormatViewMoves();

  // released textures (D3D11TexturePool), closed with the device
  std::shared_ptr<D3D11TexturePool> texture_pool;
  struct TexturePoolClose {
    MTLD3D11Device *device;
    ~TexturePoolClose() {
      if (device->texture_pool)
        device->texture_pool->close();
    }
  } texture_pool_close{this};

private:
  mullion::mutex format_view_mutex_;
  std::vector<std::pair<Rc<Texture>, Rc<TextureAllocation>>> format_view_moves_; // under format_view_mutex_
  std::atomic<bool> format_view_pending_ = false;
  std::atomic<uint64_t> pass_number_ = 0;
};

D3D_FEATURE_LEVEL GetMaxFeatureLevel(WMT::Device device);

Com<IMTLDXGIDevice> CreateD3D11Device(std::unique_ptr<Device> &&device,
                                      IMTLDXGIAdapter *pAdapter,
                                      D3D_FEATURE_LEVEL FeatureLevel,
                                      UINT Flags);
} // namespace mullion
