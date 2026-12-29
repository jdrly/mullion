// contract: threads that make a texture's first cast view at once share one twin, whole for each of them, while others
// record a render pass and a copy with the texture ("Two expression evaluations conflict if one of them modifies a
// memory location and the other one reads or modifies the same memory location", [intro.races]). the functions are
// d3d12_texture.cpp's and d3d12_command_list.cpp's (d3d12_parts.py), the texture is mullion_texture.hpp's, and Metal
// and the rest of the device are fakes
#include <windows.h>
// mullion_diag.hpp's, which only a Windows compiler knows
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
DWORD GetCurrentThreadId();
uint64_t GetTickCount64();
#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>
#include "../../src/mullion/mullion_texture.cpp"

using namespace mullion;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)
#undef FAIL
#define FAIL(hr) (hr)

static std::atomic<obj_handle_t> next = 100;

void NSObject_retain(obj_handle_t) {}
void NSObject_release(obj_handle_t) {}
obj_handle_t MTLDevice_newTexture(obj_handle_t, WMTTextureInfo *) { return ++next; }
bool MTLDevice_supportsFamily(obj_handle_t, WMTGPUFamily) { return true; }
bool mullion::memory::OverLimitPanics() { return false; }
bool mullion::memory::Lossy(WMT::Device, const WMTTextureInfo &) { return false; }
void WMTDiagTimeCalls() {}
// what the functions the linker keeps name, which no texture here comes to
obj_handle_t MTLDevice_newSharedTexture(obj_handle_t, WMTTextureInfo *) { std::abort(); }
obj_handle_t MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo *) { std::abort(); }
obj_handle_t MTLBuffer_newTexture(obj_handle_t, WMTTextureInfo *, uint64_t, uint64_t) { std::abort(); }
void mullion::Buffer::decRef() { std::abort(); }
uint64_t MTLDevice_currentAllocatedSize(obj_handle_t) { std::abort(); }
WMTSizeAndAlign MTLDevice_heapTextureSizeAndAlign(obj_handle_t, WMTTextureInfo *) { std::abort(); }
uint64_t mullion::memory::Limit(WMT::Device) { std::abort(); }
bool mullion::workaround::Enabled(Id) { std::abort(); }
void mullion::workaround::Acted(Id, const char *) { std::abort(); }

struct Device {
  std::atomic<int> registered = 0;

  WMT::Device
  GetMTLDevice() {
    WMT::Device device;
    device.handle = 1;
    return device;
  }
  void
  RegisterResidency(WMT::Texture) {
    registered++;
  }
};

struct ID3D12Resource {};
struct MTLD3D12Resource : ID3D12Resource {
  Rc<Texture> texture;
};

struct CastTexture : MTLD3D12Resource {
  Device *device_;
  mullion::mutex twins_mutex_;
  bool cast_twin_eligible_ = true;
  WMTTextureInfo cast_twin_info_{};
  Flags<TextureAllocationFlag> cast_twin_flags_ = TextureAllocationFlag::GpuPrivate;
  struct {
    DXGI_FORMAT Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  } desc_;
#define PART_RESOLVE_CAST_TWIN
#include "d3d12_parts.hpp"

  explicit CastTexture(Device &device) : device_(&device) {
    WMTTextureInfo info{};
    info.pixel_format = WMTPixelFormatRGBA8Unorm;
    info.width = info.height = 16;
    info.depth = info.array_length = info.sample_count = info.mipmap_level_count = 1;
    info.type = WMTTextureType2D;
    info.usage = WMTTextureUsage(WMTTextureUsageShaderRead | WMTTextureUsageRenderTarget);
    texture = new Texture(info, device.GetMTLDevice(), nullptr);
    texture->rename(texture->allocate(cast_twin_flags_));
    cast_twin_info_ = info;
    cast_twin_info_.usage = WMTTextureUsage(info.usage | WMTTextureUsagePixelFormatView);
  }
};

struct MTLD3D12GraphicsCommandListImpl {
  Texture *targets_[8] = {};

  void SyncPlanes(ID3D12Resource *, UINT, bool) {}
  void SyncTwins(ID3D12Resource *, UINT, bool) {}
#define PART_COPY_SYNC
#include "d3d12_parts.hpp"

  void
  StartPass() {
#define PART_PASS_CAST_TWINS
#include "d3d12_parts.hpp"
  }
};

int
main() {
  constexpr int kTurns = 200, kViews = 4, kLists = 2;
  for (int turn = 0; turn < kTurns; turn++) {
    Device device;
    CastTexture resource(device);
    Texture *seen[kViews] = {};
    std::barrier start(kViews + kLists);
    std::vector<std::thread> threads;
    for (int i = 0; i < kViews; i++)
      threads.emplace_back([&, i] {
        start.arrive_and_wait();
        Texture *view = resource.texture.ptr();
        EXPECT(resource.ResolveCastTwin(view, DXGI_FORMAT_R32_FLOAT, WMTPixelFormatR32Float, i % 2) == S_OK);
        EXPECT(view->cast_owner == resource.texture.ptr() && view->current()->texture());
        seen[i] = view;
      });
    for (int i = 0; i < kLists; i++)
      threads.emplace_back([&, i] {
        MTLD3D12GraphicsCommandListImpl list;
        list.targets_[0] = resource.texture.ptr();
        start.arrive_and_wait();
        if (i)
          list.StartPass();
        else
          MTLD3D12GraphicsCommandListImpl::CopySync(&list, &resource, 0, &resource, 0);
      });
    for (auto &thread : threads)
      thread.join();
    for (auto view : seen)
      EXPECT(view == seen[0] && view != resource.texture.ptr());
    EXPECT(device.registered == 1);

    // a pass into the texture leaves its twin behind, and one into the twin the texture
    MTLD3D12GraphicsCommandListImpl list;
    list.targets_[0] = resource.texture.ptr();
    list.StartPass();
    EXPECT(resource.texture->cast_twin_dirty == 1);
    list.targets_[0] = seen[0];
    list.StartPass();
    EXPECT(resource.texture->cast_twin_dirty == 2);
  }
  std::puts("passed");
}
