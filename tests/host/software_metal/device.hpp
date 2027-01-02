// Direct3D 11's device on the software Metal (gpu.hpp), and of Mullion and Windows what its sources call besides:
// answers where the tests get here, and the end of the test where they have no use for it. no log, configuration,
// shader cache or recipes, no swap chain, texture, fence or MetalFX
#pragma once
#include "gpu.hpp"
#include "d3d11_device.hpp"
#include "d3d11_fence.hpp"
#include "d3d11_on12.hpp"
#include "d3d11_resource.hpp"
#include "d3d11_swapchain.hpp"
#include "log/trace.hpp"
#include "mullion_device.hpp"
#include "mullion_diag.hpp"
#include "mullion_heartbeat.hpp"
#include "mullion_info.hpp"
#include "mullion_keyed_mutex.hpp"
#include "mullion_presenter.hpp"
#include "mullion_scaler.hpp"
#include "mullion_shader_cache.hpp"
#include "util_env.hpp"
#include "util_md5.hpp"
#include "wsi_platform.hpp"

#define UNUSED                                                                                                         \
  { Fail("%s is called", __PRETTY_FUNCTION__); }

extern "C" void
_massert(const char *what, const char *file, unsigned line) {
  Fail("%s:%u: %s", file, line, what);
}
DWORD
GetCurrentThreadId() {
  return 0;
}
BOOL
QueryPerformanceFrequency(LARGE_INTEGER *frequency) {
  frequency->QuadPart = 1;
  return true;
}
BOOL
QueryPerformanceCounter(LARGE_INTEGER *ticks) {
  ticks->QuadPart = 0;
  return true;
}
unsigned long long
GetTickCount64() {
  return 0;
}
HDC CreateCompatibleDC(HDC) UNUSED
HBITMAP CreateDIBSection(HDC, const BITMAPINFO *, UINT, void **, HANDLE, DWORD) UNUSED
HGDIOBJ SelectObject(HDC, HGDIOBJ) UNUSED
BOOL DeleteObject(HGDIOBJ) UNUSED
BOOL DeleteDC(HDC) UNUSED
BOOL GdiFlush() UNUSED
BOOL IntersectRect(RECT *, const RECT *, const RECT *) UNUSED
HANDLE CreateFileMappingA(HANDLE, SECURITY_ATTRIBUTES *, DWORD, DWORD, DWORD, const char *) UNUSED
HANDLE OpenFileMappingA(DWORD, BOOL, const char *) UNUSED
void *MapViewOfFile(HANDLE, DWORD, DWORD, DWORD, SIZE_T) UNUSED
BOOL UnmapViewOfFile(const void *) UNUSED
DWORD GetLastError() UNUSED
void OutputDebugStringA(const char *) UNUSED
void DebugBreak() UNUSED

bool
MTLDevice_supportsFamily(obj_handle_t, WMTGPUFamily family) {
  return family != WMTGPUFamilyMetal4;
}
bool
MTLDevice_supportsTextureSampleCount(obj_handle_t, uint8_t samples) {
  return samples == 1;
}
// min and max filters are emulated, as they are on an M1
bool
MTLDevice_supportsSamplerReduction(obj_handle_t) {
  return false;
}
bool
MTLDevice_supportsPlacementSparse(obj_handle_t) {
  return false;
}
bool
MTLDevice_supportsFXTemporalScaler(obj_handle_t) {
  return false;
}
bool
MTLDevice_supportsBCTextureCompression(obj_handle_t) {
  return true;
}
bool
MTLDevice_supports32BitMSAA(obj_handle_t) {
  return true;
}
bool
MTLDevice_supports32BitFloatFiltering(obj_handle_t) {
  return true;
}
bool
MTLDevice_hasUnifiedMemory(obj_handle_t) {
  return true;
}
uint64_t
MTLDevice_maxArgumentBufferSamplerCount(obj_handle_t) {
  return 1024;
}
uint64_t
MTLDevice_recommendedMaxWorkingSetSize(obj_handle_t) {
  return uint64_t(1) << 36;
}
uint64_t
MTLDevice_currentAllocatedSize(obj_handle_t) {
  return 0;
}
WMTSizeAndAlign
MTLDevice_heapTextureSizeAndAlign(obj_handle_t, WMTTextureInfo *) {
  return {16384, 16384};
}
obj_handle_t
MTLDevice_newFence(obj_handle_t) {
  return Handle(new Object);
}
obj_handle_t
MTLDevice_newDepthStencilState(obj_handle_t, const WMTDepthStencilInfo *) {
  return Handle(new Object);
}
uint64_t
MTLComputePipelineState_threadExecutionWidth(obj_handle_t) {
  return 32;
}
// a resource out of the residency set is read all the same: which are in it is host_residency's
obj_handle_t
MTLDevice_newResidencySet(obj_handle_t, uint64_t, obj_handle_t *) {
  return Handle(new Object);
}
void
MTLResidencySet_addAllocations(obj_handle_t, const obj_handle_t *, uint64_t) {}
void
MTLResidencySet_removeAllocations(obj_handle_t, const obj_handle_t *, uint64_t) {}
void
MTLResidencySet_commit(obj_handle_t) {}
void
MTLResidencySet_requestResidency(obj_handle_t) {}
void
MTLCommandQueue_addResidencySet(obj_handle_t, obj_handle_t) {}
void
MTLCommandEncoder_setLabel(obj_handle_t, obj_handle_t) {}
obj_handle_t
MTLCommandBuffer_logs(obj_handle_t) {
  return 0;
}
obj_handle_t
SharedEventListener_create() {
  return 0;
}
void
SharedEventListener_start(obj_handle_t) {}
void
SharedEventListener_destroy(obj_handle_t) {}
bool
WMTSetThreadQoS(uint32_t) {
  return true;
}
void
WMTGetMemoryState(uint64_t *pressure, uint64_t *available) {
  *pressure = 1, *available = uint64_t(1) << 36;
}
void
WMTGetOSVersion(uint64_t *major, uint64_t *minor, uint64_t *patch) {
  for (auto part : {major, minor, patch})
    if (part)
      *part = part == major ? 26 : 0;
}
void
WMTDiagTimeCalls() {}
const void *
WMTFlightSite(const char *format) {
  return format;
}
void
WMTFlightRecord(const void *, uint64_t, uint64_t, uint64_t, uint64_t) {}
AIRCONV_API void
SM50FreeError(sm50_error_t) UNUSED
AIRCONV_API size_t
SM50GetErrorMessage(sm50_error_t, char *, size_t) UNUSED

namespace mullion {
Logger Logger::s_instance("");
Logger::Logger(const std::string &) : m_minLevel(LogLevel::Error) {}
Logger::~Logger() {}
void
Logger::err(const std::string &message) {
  Fail("%s", message.c_str());
}
void Logger::warn(const std::string &) {}
void Logger::info(const std::string &) {}
void Logger::debug(const std::string &) {}
void Logger::trace(const std::string &) {}
namespace trace {
const Mask &
Get() {
  static const Mask none;
  return none;
}
std::string Directory() { return {}; }
void Write(Category, const std::string &) {}
void WriteFlight(Category, const char *, const uint64_t *) {}
} // namespace trace
namespace env {
std::string getEnvVar(const char *) { return {}; }
std::string getExeName() { return {}; }
std::string getExeBaseName() { return {}; }
std::string getExePath() { return {}; }
std::string getUnixPath(const std::string &) { return {}; }
void setThreadName(const std::string &) {}
bool metalVR() { return false; }
} // namespace env
namespace heartbeat {
uint64_t Watch(std::function<void(bool)>) { return 0; }
void Forget(uint64_t) {}
void Submitted() {}
} // namespace heartbeat
namespace wsi {
void *aligned_malloc(size_t size, size_t alignment) { return std::aligned_alloc(alignment, size); }
void aligned_free(void *memory) { std::free(memory); }
} // namespace wsi
WMTMetalVersion ShaderMetalVersion(WMT::Device) { return WMTMetal320; }
void MaximizeConcurrentCompilation(WMT::Device) {}
SM50_SHADER_FLAG GPUShaderFlags(WMT::Device) { return {}; }
uint64_t MeshBytesPerDraw(WMT::Device) { return uint64_t(4) << 30; }
uint32_t MeshGridLimit(WMT::Device) { return 1 << 20; }
D3D_FEATURE_LEVEL GetMaxFeatureLevel(WMT::Device) { return D3D_FEATURE_LEVEL_11_1; }
std::string ShaderCacheDirectory() { return {}; }
uint64_t ShaderCacheVersion() { return 1; }
ShaderCache::ShaderCache(WMTMetalVersion) {}
ShaderCache &
ShaderCache::getInstance(WMTMetalVersion version) {
  static ShaderCache cache(version);
  return cache;
}
bool ShaderCache::getReflection(const Sha1Digest &, ShaderReflection &) { return false; }
void ShaderCache::setReflection(const Sha1Digest &, const ShaderReflection &) {}
bool ShaderCache::flush() { return true; }
ShaderReflection
ReadShaderReflection(sm50_shader_t shader, const MTL_SHADER_REFLECTION &reflection) {
  ShaderReflection read{reflection};
  read.arguments.resize(reflection.NumConstantBuffers + reflection.NumArguments);
  SM50GetArgumentsInfo(shader, read.arguments.data(), read.arguments.data() + reflection.NumConstantBuffers);
  return read;
}

HRESULT CreateSwapChain(
    IDXGIFactory1 *, MTLD3D11Device *, HWND, const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *,
    IDXGISwapChain1 **
) UNUSED
HRESULT CreateFence(MTLD3D11Device *, UINT64, D3D11_FENCE_FLAG, REFIID, void **) UNUSED
HRESULT OpenSharedFence(MTLD3D11Device *, HANDLE, REFIID, void **) UNUSED
HRESULT ImportSharedTexture(MTLD3D11Device *, HANDLE, REFIID, void **) UNUSED
HRESULT ImportSharedTextureFromNtHandle(MTLD3D11Device *, HANDLE, REFIID, void **) UNUSED
HRESULT ImportSharedTextureByName(MTLD3D11Device *, LPCWSTR, DWORD, REFIID, void **) UNUSED
#define TEXTURES(made, desc, texture)                                                                                  \
  HRESULT made(MTLD3D11Device *, const desc *, const D3D11_SUBRESOURCE_DATA *, texture **) UNUSED
TEXTURES(CreateDeviceTexture1D, D3D11_TEXTURE1D_DESC, ID3D11Texture1D)
TEXTURES(CreateDeviceTexture3D, D3D11_TEXTURE3D_DESC1, ID3D11Texture3D1)
TEXTURES(CreateDynamicTexture1D, D3D11_TEXTURE1D_DESC, ID3D11Texture1D)
TEXTURES(CreateDynamicTexture2D, D3D11_TEXTURE2D_DESC1, ID3D11Texture2D1)
TEXTURES(CreateDynamicTexture3D, D3D11_TEXTURE3D_DESC1, ID3D11Texture3D1)
TEXTURES(CreateDynamicLinearTexture1D, D3D11_TEXTURE1D_DESC, ID3D11Texture1D)
TEXTURES(CreateDynamicLinearTexture2D, D3D11_TEXTURE2D_DESC1, ID3D11Texture2D1)
HRESULT CreateDeviceTexture2D(
    MTLD3D11Device *, const D3D11_TEXTURE2D_DESC1 *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D1 **,
    WMTTextureUsage, bool
) UNUSED
HRESULT D3D11On12Device::QueryInterface(REFIID, void **) UNUSED
ULONG D3D11On12Device::AddRef() UNUSED
ULONG D3D11On12Device::Release() UNUSED
HRESULT D3D11On12Device::CreateWrappedResource(
    IUnknown *, const D3D11_RESOURCE_FLAGS *, D3D12_RESOURCE_STATES, D3D12_RESOURCE_STATES, REFIID, void **
) UNUSED
void D3D11On12Device::ReleaseWrappedResources(ID3D11Resource *const *, UINT) UNUSED
void D3D11On12Device::AcquireWrappedResources(ID3D11Resource *const *, UINT) UNUSED
HRESULT D3D11On12Device::GetD3D12Device(REFIID, ID3D12Device **) UNUSED
HRESULT D3D11On12Device::UnwrapUnderlyingResource(ID3D11Resource *, ID3D12CommandQueue *, REFIID, void **) UNUSED
HRESULT D3D11On12Device::ReturnUnderlyingResource(ID3D11Resource *, UINT, UINT64 *, ID3D12Fence **) UNUSED
HRESULT KeyedMutex::acquire(KeyedMutexAcquire &&, uint64_t, uint32_t) UNUSED
HRESULT KeyedMutex::release(KeyedMutexRelease &&, uint64_t) UNUSED
void KeyedMutex::decRef() UNUSED
SpatialScaler::SpatialScaler(WMT::Device, const WMTFXSpatialScalerInfo &, bool metal4) : metal4_(metal4) UNUSED
Rc<SpatialScaler> SpatialScaler::Create(WMT::Device, const WMTFXSpatialScalerInfo &, bool) UNUSED
void SpatialScaler::incRef() UNUSED
void SpatialScaler::decRef() UNUSED
TemporalScaler::TemporalScaler(WMT::Device, const WMTFXTemporalScalerInfo &, bool) UNUSED
void TemporalScaler::incRef() UNUSED
void TemporalScaler::decRef() UNUSED
HRESULT Presenter::frameStatistics(DXGI_FRAME_STATISTICS *, double) UNUSED
template <typename CommandBuffer, typename Encoder>
WMT::MetalDrawable Presenter::encodeCommands(
    CommandBuffer, WMT::Texture, const PresentState &, std::type_identity_t<std::function<void(Encoder)>> &&,
    std::type_identity_t<std::function<void(Encoder)>> &&, uint64_t, unsigned *
) UNUSED
template WMT::MetalDrawable Presenter::encodeCommands(
    WMT::CommandBuffer, WMT::Texture, const PresentState &,
    std::type_identity_t<std::function<void(WMT::RenderCommandEncoder)>> &&,
    std::type_identity_t<std::function<void(WMT::RenderCommandEncoder)>> &&, uint64_t, unsigned *
);
} // namespace mullion

// an adapter of the software Metal, which has no outputs and answers nothing but its device
struct Adapter final : IMTLDXGIAdapter {
  Object metal;

  WMT::Device
  GetMTLDevice() override {
    WMT::Device device;
    device.handle = Handle(&metal);
    return device;
  }
  HRESULT QueryInterface(REFIID, void **) override { return E_NOINTERFACE; }
  ULONG AddRef() override { return 1; }
  ULONG Release() override { return 1; }
  HRESULT SetPrivateData(REFGUID, UINT, const void *) override UNUSED
  HRESULT SetPrivateDataInterface(REFGUID, const IUnknown *) override UNUSED
  HRESULT GetPrivateData(REFGUID, UINT *, void *) override UNUSED
  HRESULT GetParent(REFIID, void **) override UNUSED
  HRESULT EnumOutputs(UINT, IDXGIOutput **) override UNUSED
  HRESULT GetDesc(DXGI_ADAPTER_DESC *) override UNUSED
  HRESULT CheckInterfaceSupport(REFGUID, LARGE_INTEGER *) override UNUSED
  HRESULT GetDesc1(DXGI_ADAPTER_DESC1 *) override UNUSED
  HRESULT GetDesc2(DXGI_ADAPTER_DESC2 *) override UNUSED
  HRESULT RegisterHardwareContentProtectionTeardownStatusEvent(HANDLE, DWORD *) override UNUSED
  void UnregisterHardwareContentProtectionTeardownStatus(DWORD) override UNUSED
  HRESULT QueryVideoMemoryInfo(UINT, DXGI_MEMORY_SEGMENT_GROUP, DXGI_QUERY_VIDEO_MEMORY_INFO *) override UNUSED
  HRESULT SetVideoMemoryReservation(UINT, DXGI_MEMORY_SEGMENT_GROUP, UINT64) override UNUSED
  HRESULT RegisterVideoMemoryBudgetChangeNotificationEvent(HANDLE, DWORD *) override UNUSED
  void UnregisterVideoMemoryBudgetChangeNotification(DWORD) override UNUSED
  HRESULT GetDesc3(DXGI_ADAPTER_DESC3 *) override UNUSED
};
