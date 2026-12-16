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

#include "mullion_window.hpp"
#include "d3d12_device.hpp"
#include "dxgi_interfaces.h"
#include "dxgi_object.hpp"
#include "dxgi_output.hpp"
#include "mullion_hud_state.hpp"
#include "mullion_presenter.hpp"
#include "mullion_scaler.hpp"
#include "mullion_format.hpp"
#include "dxgi_swapchain_settings.hpp"
#include "mullion_info.hpp"
#include "com/com_pointer.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include "wsi_window.hpp"
#include "util_hotpatch.h"
#include "config/config.hpp"
#include "util_env.hpp"
#include "util_switch.hpp"
#include "mullion_hitch.hpp"
#include "mullion_stats.hpp"
#include "mullion_memory.hpp"
#include "mullion_present_pacing.hpp"
#include <bit>
#include <cfloat>
#include <cstdlib>
#include <limits>

/**
Ref: https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-setmaximumframelatency
This value is 1 by default.
*/
constexpr size_t kSwapchainLatency = 1;

/**
TODO: some implementations can be shared with d3d11 swapchain
*/

namespace mullion {

WMTColorSpace
ConvertColorSpace(DXGI_COLOR_SPACE_TYPE color_space, bool hdr) {
  switch (color_space) {
  case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
    return WMTColorSpaceSRGB;
  case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
    return hdr ? WMTColorSpaceHDR_scRGB : WMTColorSpaceSRGBLinear;
  case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
    return WMTColorSpaceHDR_PQ;
  case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
    return WMTColorSpaceBT2020;
  default:
    return WMTColorSpaceInvalid;
  }
}

/**
 FIXME: duplicated implementation in dxgi_output.cpp
*/
uint32_t
GetMonitorFormatBpp(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
  case DXGI_FORMAT_R10G10B10A2_UNORM:
  case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    return 32;

  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    return 64;

  default:
    Logger::warn(str::format("GetMonitorFormatBpp: Unknown format: ", Format));
    return 32;
  }
}

class ModeSetGuard {
  std::atomic_flag in_progress_;
public:
  class ModeSetInProgress {
    ModeSetGuard &guard_;
    bool protected_;

  public:
    ModeSetInProgress(ModeSetGuard &guard) : guard_(guard) {
      protected_ = guard_.in_progress_.test_and_set();
    }
    ~ModeSetInProgress() {
      if (!protected_) {
        guard_.in_progress_.clear();
      }
    }
    operator bool() {
      return protected_;
    }
  };
};

// MULLION_STATS=1: a STATS line each second of presenting (src/mullion/mullion_stats.hpp, docs/swtor/README.md). Off
// by default; SWTOR on Mac's DX12 dev build turns it on. Read once: off, a Present pays one load and one branch
static sw::Switch<bool> kStats{"MULLION_STATS", false, sw::exactlyOne};
const bool stats::on = kStats();
static_assert(stats::kNoAnswer == WMTMainThreadWaitUnknown);

// MULLION_HITCH_MS: with MULLION_STATS=1, a frame this long or longer has a HITCH line. Whole ms, more than 0; read once
static unsigned
PositiveMs(const std::string &raw, const unsigned &fallback) {
  char *end = nullptr;
  unsigned long ms = raw.empty() ? 0 : std::strtoul(raw.c_str(), &end, 10);
  return ms && *end == '\0' && ms <= 60'000 ? unsigned(ms) : fallback;
}
static sw::Switch<unsigned> kHitchMs{"MULLION_HITCH_MS", hitch::kDefaultMs, PositiveMs};

// MULLION_MEMSTATS: a DIAG MEM line at each sample of the bridge's memory sampler (src/mullion/mullion_memory.hpp,
// docs/swtor/README.md). 0 (the default) off, 1 every 5 s, N every N s. Read once
static sw::Switch<unsigned> kMemstats{"MULLION_MEMSTATS", 0, memory::Period};
const unsigned memory::seconds = kMemstats();

// MULLION_SYNC_INTERVAL: "0" to "4" paces every Direct3D 12 present of a swap chain by that interval, whatever the
// game passes; unset, the game's (src/mullion/mullion_present_pacing.hpp). Read once per swap chain
static sw::Switch<std::string> kSyncInterval{"MULLION_SYNC_INTERVAL", present_pacing::kUnset, present_pacing::Grammar};

// MULLION_PACE: "wait" paces a Direct3D 12 swap chain's presents on the game's thread, which waits before each present
// for the frame's deadline, and gives Metal no minimum duration; "duration" (the default) hands the pacing to Metal's
// minimum duration, as before (src/mullion/mullion_present_pacing.hpp, private ticket 49). Read once per swap chain
static sw::Switch<std::string> kPace{"MULLION_PACE", present_pacing::kPaceDuration, present_pacing::PaceGrammar};
// MULLION_FPS_CAP: 20 to 1000, a deadline per frame on the game's thread, 1 / cap after the one before, on either path;
// it takes over from d3d12.preferredMaxFrameRate. 0 or unset: none. Read once per swap chain
static sw::Switch<unsigned> kFpsCap{"MULLION_FPS_CAP", 0, present_pacing::CapGrammar};
// MULLION_DISPLAY_SYNC=1: the layer's display sync on where the presenter's thread takes the drawables
// (MULLION_PRESENT_THREAD=1), so that a present waiting for the display holds up no command buffer; ignored, with a
// line, elsewhere. Read once per swap chain
static sw::Switch<bool> kDisplaySync{"MULLION_DISPLAY_SYNC", false, sw::exactlyOne};
static sw::Switch<bool> kDirectPresent{"MULLION_D3D12_DIRECT_PRESENT", false, sw::exactlyOne};

// the system's sleep for `ns` (NtDelayExecution, in 100 ns), as d9mt's frame cap sleeps
static void
SleepNs(uint64_t ns) {
  using Delay = LONG(WINAPI *)(BOOLEAN, LARGE_INTEGER *);
  static const Delay delay = [] {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll ? reinterpret_cast<Delay>(GetProcAddress(ntdll, "NtDelayExecution")) : nullptr;
  }();
  if (!delay) {
    Sleep(DWORD(ns / 1'000'000));
    return;
  }
  LARGE_INTEGER relative;
  relative.QuadPart = -int64_t((ns + 99) / 100);
  delay(FALSE, &relative);
}

// the bridge's memory sampler writes its samples here: every MULLION_MEMSTATS seconds, or every 30 s for the pressure
// line alone. Started at the first Present; never freed, since the sampler's thread writes it until the process ends
static WMTMemorySample *
MemorySample() {
  static WMTMemorySample *const sample = [] {
    auto sample = new WMTMemorySample{};
    WMTMemorySampler(sample, memory::seconds ? memory::seconds : memory::kQuietSeconds);
    return sample;
  }();
  return sample;
}
// the last sample a Present wrote the lines of, of any swap chain, and whether the pressure line was written
static std::atomic<uint32_t> memory_seen{0};
static std::atomic<bool> memory_pressed{false};

// the swap chain whose Presents the line counts: the first to present, until it goes. Two swap chains presenting
// would otherwise both close windows over the same counters
static std::atomic<const void *> stats_owner{nullptr};

class MTLD3D12SwapChain final : public MTLDXGISubObject<IMTLDXGISwapChain, MTLD3D12Device> {

  Com<IDXGIFactory1> factory_;
  Com<MTLD3D12CommandQueue> queue_;
  HWND hWnd;
  HMONITOR monitor_;
  Com<IDXGIOutput1> target_;
  wsi::MullionWindowState window_state_;
  ULONG presentation_count_ = 0;
  uint64_t dump_id_ = 0;
  // the back buffer the next Present shows
  UINT current_buffer_ = 0;
  DXGI_SWAP_CHAIN_DESC1 desc_;
  trace::Presents presents_;
  SwapChainSettings settings_;
  D3D12_RESOURCE_DESC backbuffer_desc_;
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_desc_;
  HANDLE present_semaphore_ = nullptr;
  std::shared_ptr<FrameLatency> latency_;
  WMT::Object native_view_;
  WindowFollower follower_;
  WMT::MetalLayer layer_weak_;
  Rc<Presenter> presenter;
  uint32_t frame_latency;
  DXGI_COLOR_SPACE_TYPE colorspace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  float scale_factor = 1.0;
  // MetalFX spatial upscaling (d3d12.metalSpatialUpscale, or d3d11's when d3d12 has none): the shown buffer goes
  // through `metalfx_scaler_` into `upscaled_`, scale_factor times its size
  bool metalfx_ = false;
  Rc<SpatialScaler> metalfx_scaler_;
  WMT::Reference<WMT::Texture> upscaled_;
  HUDState hud;
  double init_refresh_rate_ = DBL_MAX;
  int preferred_max_frame_rate = 0;
  // MULLION_SYNC_INTERVAL's interval, kNotForced for the game's, and the pacing line's limit
  int sync_forced_ = present_pacing::kNotForced;
  present_pacing::Limiter pacing_said_;
  // MULLION_FPS_CAP's cap (0 for none), MULLION_PACE=wait, MULLION_DISPLAY_SYNC where it applies, and the game's
  // thread's deadlines and sleep
  unsigned timer_fps_ = 0;
  bool pace_wait_ = false;
  bool display_sync_ = false;
  present_pacing::Cadence cadence_;
  present_pacing::Sleeper sleeper_;
  ModeSetGuard modeset_guard_;
  mullion::mutex mutex_;

  D3D12SwapChainBufferRefs buffer_refs_{this};
  std::vector<Com<MTLD3D12Resource, false>> backbuffers_;
  struct PresentQueue {
    Com<ID3D12CommandQueue> queue;
    Com<ID3D12Fence> ready;
  };
  std::vector<PresentQueue> present_queues_;
  Com<MTLD3D12CommandQueue> presentation_queue_;
  Com<ID3D12Fence> present_finished_;
  UINT64 presentation_sequence_ = 0;
  Com<IUnknown> window_reservation_;

  bool
  LayerSupportEDR() {
    WMTEDRValue edr_value;
    MetalLayer_getEDRValue(layer_weak_, &edr_value);
    return edr_value.maximum_potential_edr_color_component_value > 1.0f;
  };

  InternalCommandLibrary lib;

public:
  MTLD3D12SwapChain(
      IDXGIFactory1 *pFactory, MTLD3D12Device *pDevice, MTLD3D12CommandQueue *pQueue, HWND hWnd,
      const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc
  ) :
      MTLDXGISubObject(pDevice),
      factory_(pFactory),
      queue_(pQueue),
      hWnd(hWnd),
      monitor_(wsi::getWindowMonitor(hWnd)),
      desc_(*pDesc),
      hud(WMT::DeveloperHUDProperties::instance()),
      lib(pDevice->GetMTLDevice()) {

    if (!dump_frames.empty()) {
      static std::atomic_uint64_t next_id = 0;
      dump_id_ = ++next_id;
    }

    // frames can go to the window through GDI instead, as they do when a window gets no Metal view: slower, and
    // readable from the window
    if (!Config::getInstance().getOption<bool>("dxgi.presentThroughGDI", false))
      native_view_ = WMT::CreateMetalViewFromHWND((intptr_t)hWnd, follower_.placement(hWnd), pDevice->GetMTLDevice(), layer_weak_);
    follower_.follow(hWnd, native_view_, true);

    if (!native_view_) {
      WARN("No Metal view for this window; presenting through GDI (slower).");
    }

    // MetalSharp sets the d3d11 options, which then apply here too
    auto &config = Config::getInstance();
    if (env::getEnvVar("MULLION_METALFX_SPATIAL_SWAPCHAIN") == "1" ||
        config.getOption<bool>("d3d12.metalSpatialUpscale", config.getOption<bool>("d3d11.metalSpatialUpscale", false))) {
      if (pDevice->GetMTLDevice().supportsFXSpatialScaler()) {
        metalfx_ = true;
        scale_factor = std::max(
            config.getOption<float>(
                "d3d12.metalSpatialUpscaleFactor", config.getOption<float>("d3d11.metalSpatialUpscaleFactor", 2)
            ),
            1.0f
        );
      } else {
        WARN("MetalFX spatial scaler is not supported on this device");
      }
    }

    presenter =
        Rc(new Presenter(pDevice->GetMTLDevice(), layer_weak_, lib, scale_factor, desc_.SampleDesc.Count, hWnd, stats::on));

    if (presenter->threaded() && kDirectPresent()) {
      std::lock_guard lock(device_->fences.mutex);
      if (SUCCEEDED(device_->RemovedReason())) {
        presenter->enableDirect();
        device_->fences.direct_presenters.emplace(presenter.ptr(), presenter);
      }
    }

    frame_latency = kSwapchainLatency;
    if (desc_.Width == 0 || desc_.Height == 0) {
      wsi::getWindowSize(hWnd, &desc_.Width, &desc_.Height);
    }

    fullscreen_desc_ = pFullscreenDesc ? *pFullscreenDesc : DXGI_SWAP_CHAIN_FULLSCREEN_DESC{};
    fullscreen_desc_.Windowed = TRUE;

    preferred_max_frame_rate = Config::getInstance().getOption<int>("d3d12.preferredMaxFrameRate", 0);
    sync_forced_ = present_pacing::Forced(kSyncInterval());
    static std::atomic_bool said_sync;
    if (!present_pacing::Taken(sw::processRegistry().requested(kSyncInterval.name())) && !said_sync.exchange(true))
      Logger::warn("Mullion: MULLION_SYNC_INTERVAL is not 0 to 4; presents keep the game's interval");
    // MULLION_PACE, MULLION_FPS_CAP and MULLION_DISPLAY_SYNC: a value neither takes warns once per process, without
    // the value; display sync says once per process whether it applied
    timer_fps_ = kFpsCap();
    pace_wait_ = kPace() == present_pacing::kPaceWait;
    static std::atomic_bool said_pace, said_cap, said_synced, said_unsynced;
    if (!present_pacing::PaceTaken(sw::processRegistry().requested(kPace.name())) && !said_pace.exchange(true))
      Logger::warn("Mullion: MULLION_PACE is not duration or wait; presents keep Metal's minimum duration");
    if (!present_pacing::CapTaken(sw::processRegistry().requested(kFpsCap.name())) && !said_cap.exchange(true))
      Logger::warn("Mullion: MULLION_FPS_CAP is not 0 or 20 to 1000; no cap");
    if (kDisplaySync()) {
      display_sync_ = presenter->syncToDisplay();
      if (display_sync_ && !said_synced.exchange(true))
        Logger::info("Mullion: display sync=1");
      if (!display_sync_ && !said_unsynced.exchange(true))
        Logger::warn("Mullion: MULLION_DISPLAY_SYNC=1 ignored: the present thread is off");
    }
    wsi::WsiMode current_mode;
    if (wsi::getCurrentDisplayMode(monitor_, &current_mode) && current_mode.refreshRate.denominator != 0 &&
        current_mode.refreshRate.numerator != 0) {
      init_refresh_rate_ = (double)current_mode.refreshRate.numerator / (double)current_mode.refreshRate.denominator;
    }

    hud.initialize(GetVersionDescriptionText(12, device_->GetFeatureLevel()));

    backbuffer_desc_ = D3D12_RESOURCE_DESC{
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
        .Width = desc_.Width,
        .Height = desc_.Height,
        // a stereo buffer holds the left eye in slice 0, the right one in slice 1
        .DepthOrArraySize = UINT16(desc_.Stereo ? 2 : 1),
        .MipLevels = 1,
        .Format = desc_.Format,
        .SampleDesc =
            {
                .Count = 1,
                .Quality = 0,
            },
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
    };
    if (desc_.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS)
      backbuffer_desc_.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  }

  HRESULT
  InitializeLatency() {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return S_OK;
    present_semaphore_ = CreateSemaphore(nullptr, frame_latency, DXGI_MAX_SWAP_CHAIN_BUFFERS, nullptr);
    if (!present_semaphore_)
      return HRESULT_FROM_WIN32(GetLastError());
    std::shared_ptr<void> semaphore(present_semaphore_, [](HANDLE handle) {
      if (diag::profile)
        diag::LatencyClosed(handle);
      CloseHandle(handle);
    });
    latency_ = std::make_shared<FrameLatency>([semaphore] {
      if (diag::profile)
        diag::LatencyReleased(semaphore.get());
      ReleaseSemaphore(semaphore.get(), 1, nullptr);
    });
    std::lock_guard lock(device_->fences.mutex);
    device_->fences.latencies.insert(latency_);
    return S_OK;
  }

  void
  RetireScaler() {
    if (metalfx_scaler_)
      EndAfterWorkInFlight(device_, [scaler = std::move(metalfx_scaler_), output = std::move(upscaled_)] {});
  }

  ~MTLD3D12SwapChain() {
    if (device_->scene_scaling)
      device_->scene_scaling->Resize(device_, this, 0, 0);
    RetireScaler();
    if (!fullscreen_desc_.Windowed)
      static_cast<MTLDXGIOutput *>(target_.ptr())->SetFullscreen(false);
    if (presenter->direct()) {
      presenter->disableDirect();
      std::lock_guard lock(device_->fences.mutex);
      device_->fences.direct_presenters.erase(presenter.ptr());
    }
    WMT::ReleaseMetalView(native_view_);
    native_view_ = {};
    if (latency_) {
      latency_->Stop();
      std::lock_guard lock(device_->fences.mutex);
      device_->fences.latencies.erase(latency_);
    }
    if (stats::on) {
      const void *self = this;
      stats_owner.compare_exchange_strong(self, nullptr);
    }
  };

  // MULLION_STATS: a Present counted, and at the end of a second its lines, from this thread. The window and its
  // count go on across owners
  void
  CountPresent() {
    const void *none = nullptr;
    if (stats_owner.load(std::memory_order_relaxed) != this && !stats_owner.compare_exchange_strong(none, this))
      return;
    static stats::Window window;
    static hitch::Frames frames;
    static const double hitch_ms = kHitchMs();
    auto now = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
    auto totals = stats::Read();
    bool due = window.Add(now);
    SYSTEMTIME local{};
    // the frame's lines first: the report counts a HITCH in the second the next STATS line closes
    if (frames.End(now, hitch::Take(), totals, hitch::Read(), hitch_ms)) {
      GetLocalTime(&local);
      // COMPILE at warn in a hitch, as d9mt's
      if (frames.Hitch())
        Logger::warn(frames.HitchLine({local.wHour, local.wMinute, local.wSecond, local.wMilliseconds}) +
                     (frames.Compile() ? "\n" + frames.CompileLine() : ""));
      else
        Logger::info(frames.CompileLine());
    }
    if (!due)
      return;
    GetLocalTime(&local);
    std::string text;
    for (auto &line : window.Take(now, totals, device_->GetMTLDevice().currentAllocatedSize(), WMTMainThreadWaitMax(),
                                  {local.wHour, local.wMinute, local.wSecond, local.wMilliseconds}))
      text += (text.empty() ? "" : "\n") + line;
    // one message: its lines stay together
    Logger::warn(text);
  }

  // MULLION_SYNC_INTERVAL: the pacing line at the swap chain's first present and when a field changes, at most once a
  // second (mullion_present_pacing.hpp). Otherwise a compare of the fields
  void
  PacingLine(UINT game, const present_pacing::Pacing &pacing, const present_pacing::Plan &plan) {
    present_pacing::Fields fields{pacing.interval, game, sync_forced_, init_refresh_rate_, preferred_max_frame_rate,
                                  plan.after, timer_fps_, pace_wait_, plan.period_ns, display_sync_};
    auto now = [] {
      return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    uint64_t changes = 0;
    if (!pacing_said_.Present(fields, now, changes))
      return;
    SYSTEMTIME local{};
    GetLocalTime(&local);
    Logger::info(
        present_pacing::Line(fields, {local.wHour, local.wMinute, local.wSecond, local.wMilliseconds}, changes)
    );
  }

  // MULLION_PACE=wait and MULLION_FPS_CAP: the game's thread waits for the frame's deadline, `period_ns` after the one
  // before (mullion_present_pacing.hpp). With no period: no clock read, nothing waited for
  void
  WaitForDeadline(uint64_t period_ns) {
    uint64_t now = period_ns ? hitch::SteadyNs() : 0;
    if (uint64_t until = cadence_.Next(now, period_ns))
      cadence_.Woke(sleeper_.SleepUntil(now, until, hitch::SteadyNs, SleepNs));
  }

  // a sample the bridge's memory sampler wrote since the last: its lines (mullion_memory.hpp), from the Present that
  // sees it first. Otherwise the sample's guard, two loads (the sample's sequence, the last seen) and a compare
  void
  MemoryLines() {
    WMTMemorySample *sample = MemorySample();
    uint32_t sequence = __atomic_load_n(&sample->sequence, __ATOMIC_ACQUIRE);
    uint32_t seen = memory_seen.load(std::memory_order_relaxed);
    if (sequence == seen || (sequence & 1))
      return;
    auto get = [](const uint64_t &field) { return __atomic_load_n(&field, __ATOMIC_RELAXED); };
    memory::Numbers numbers{.footprint = get(sample->footprint), .footprint_peak = get(sample->footprint_peak),
                            .swap_used = get(sample->swap_used), .compressed = get(sample->compressed),
                            .free_memory = get(sample->free_memory), .pageouts = get(sample->pageouts),
                            .swapouts = get(sample->swapouts)};
    bool pressure = __atomic_load_n(&sample->pressure, __ATOMIC_RELAXED);
    memory::Pressure pressed{get(sample->pressure_swap_used), get(sample->pressure_footprint),
                             get(sample->physical_memory),
                             memory::TimeOfDay(__atomic_load_n(&sample->pressure_at, __ATOMIC_RELAXED))};
    // the sampler wrote again while this read: the next Present reads the newer one
    std::atomic_thread_fence(std::memory_order_acquire);
    if (__atomic_load_n(&sample->sequence, __ATOMIC_RELAXED) != sequence ||
        !memory_seen.compare_exchange_strong(seen, sequence))
      return;
    std::string text;
    if (memory::seconds) {
      auto device = device_->GetMTLDevice();
      numbers.frame = PresentsSoFar();
      numbers.allocated = device.currentAllocatedSize();
      numbers.working_set = device.recommendedMaxWorkingSetSize();
      // what the game is told
      Com<IDXGIAdapter3> adapter;
      DXGI_QUERY_VIDEO_MEMORY_INFO info{};
      if (SUCCEEDED(device_->GetAdapter(IID_PPV_ARGS(&adapter))))
        adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
      numbers.budget = info.Budget, numbers.usage = info.CurrentUsage;
      numbers.heaps = memory::heaps.load(std::memory_order_relaxed);
      numbers.heap_bytes = memory::heap_bytes.load(std::memory_order_relaxed);
      SYSTEMTIME local{};
      GetLocalTime(&local);
      text = memory::Line(numbers, {local.wHour, local.wMinute, local.wSecond, local.wMilliseconds});
    }
    // once a process, whichever swap chain sees it first
    if (pressure && !memory_pressed.exchange(true, std::memory_order_relaxed))
      text += (text.empty() ? "" : "\n") + memory::PressureLine(pressed);
    // one message: its lines stay together
    if (!text.empty())
      Logger::warn(text);
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain) || riid == __uuidof(IDXGISwapChain1) || riid == __uuidof(IDXGISwapChain2) ||
        riid == __uuidof(IDXGISwapChain3) || riid == __uuidof(IDXGISwapChain4) ||
        riid == __uuidof(IMTLDXGISwapChain)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IDXGISwapChain1), riid)) {
      WARN("DXGISwapChain: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  };

  HRESULT STDMETHODCALLTYPE
  SetWindowReservation(IUnknown *reservation) final {
    if (!reservation || window_reservation_)
      return DXGI_ERROR_INVALID_CALL;
    window_reservation_ = reservation;
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetParent(REFIID riid, void **parent) final {
    return factory_->QueryInterface(riid, parent);
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  Present(UINT sync_interval, UINT flags) final {
    return PresentFrame(sync_interval, flags, nullptr);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetBuffer(UINT Buffer, REFIID riid, void **ppSurface) final {
    if (Buffer >= backbuffers_.size())
      return DXGI_ERROR_NOT_FOUND;
    return backbuffers_[Buffer]->QueryInterface(riid, ppSurface);
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  SetFullscreenState(BOOL Fullscreen, IDXGIOutput *pTarget) final {
    if (!Fullscreen && pTarget)
      return FAIL(DXGI_ERROR_INVALID_CALL);
    ModeSetGuard::ModeSetInProgress modeset_inprogress(modeset_guard_);
    if (modeset_inprogress)
      return !!Fullscreen == !fullscreen_desc_.Windowed ? S_OK : DXGI_STATUS_MODE_CHANGE_IN_PROGRESS;
    Com<IDXGIOutput1> target;

    if (pTarget) {
      DXGI_OUTPUT_DESC desc;

      if (HRESULT hr = pTarget->QueryInterface(IID_PPV_ARGS(&target)); FAILED(hr))
        return hr;
      if (HRESULT hr = target->GetDesc(&desc); FAILED(hr))
        return hr;

      if (!fullscreen_desc_.Windowed && Fullscreen && monitor_ != desc.Monitor) {
        HRESULT hr = LeaveFullscreenMode();
        if (FAILED(hr))
          return hr;
      }
    }

    if (fullscreen_desc_.Windowed && Fullscreen)
      return EnterFullscreenMode(target.ptr());
    else if (!fullscreen_desc_.Windowed && !Fullscreen)
      return LeaveFullscreenMode();

    if (target && !fullscreen_desc_.Windowed)
      target_ = std::move(target);
    return S_OK;
  };

  HRESULT
  EnterFullscreenMode(IDXGIOutput1 *pTarget) {
    Com<IDXGIOutput1> output = pTarget;

    if (!wsi::isWindow(hWnd))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    if (output == nullptr) {
      if (FAILED(GetOutputFromMonitor(wsi::getWindowMonitor(hWnd), &output))) {
        ERR("DXGI: EnterFullscreenMode: Cannot query containing output");
        return E_FAIL;
      }
    }

    if (!GetWindowRect(hWnd, &window_state_.rect))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    DXGI_OUTPUT_DESC desc;
    if (HRESULT hr = output->GetDesc(&desc); FAILED(hr))
      return hr;

    DXGI_MODE_DESC1 preferred_display_mode = {
        desc_.Width,
        desc_.Height,
        fullscreen_desc_.RefreshRate,
        desc_.Format,
        fullscreen_desc_.ScanlineOrdering,
        fullscreen_desc_.Scaling
    };
    bool modeSwitch = (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) != 0u;
    if (modeSwitch && FAILED(ChangeDisplayMode(output.ptr(), &preferred_display_mode))) {
      ERR("DXGI: EnterFullscreenMode: Failed to change display mode");
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }

    if (!wsi::enterFullscreenMode(desc.Monitor, hWnd, &window_state_, modeSwitch)) {
      if (modeSwitch && FAILED(RestoreDisplayMode(desc.Monitor)))
        ERR("DXGI: EnterFullscreenMode: Failed to restore display mode");
      ERR("DXGI: EnterFullscreenMode: Failed to enter fullscreen mode");
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    std::lock_guard<mullion::mutex> lock(mutex_);
    fullscreen_desc_.Windowed = FALSE;
    static_cast<MTLDXGIOutput *>(output.ptr())->SetFullscreen(true);
    monitor_ = desc.Monitor;
    target_ = std::move(output);
    return S_OK;
  }

  HRESULT
  LeaveFullscreenMode() {
    if (HRESULT hr = RestoreDisplayMode(monitor_); FAILED(hr)) {
      WARN("DXGI: LeaveFullscreenMode: Failed to restore display mode");
      return hr;
    }

    if (wsi::isWindow(hWnd) && !wsi::leaveFullscreenMode(hWnd, &window_state_, true)) {
      ERR("DXGI: LeaveFullscreenMode: Failed to exit fullscreen mode");
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    auto monitor = wsi::getWindowMonitor(hWnd);
    std::lock_guard<mullion::mutex> lock(mutex_);
    fullscreen_desc_.Windowed = TRUE;
    static_cast<MTLDXGIOutput *>(target_.ptr())->SetFullscreen(false);
    target_ = nullptr;
    monitor_ = monitor;
    presenter->changeGammaRamp(nullptr);

    return S_OK;
  }

  HRESULT
  ChangeDisplayMode(IDXGIOutput1 *pOutput, DXGI_MODE_DESC1 *pDisplayMode) {
    if (!pOutput)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    // Find a mode that the output supports

    DXGI_MODE_DESC1 preferred_mode = *pDisplayMode;
    DXGI_MODE_DESC1 selected_mode = {};

    if (preferred_mode.Format == DXGI_FORMAT_UNKNOWN)
      preferred_mode.Format = desc_.Format;

    HRESULT hr = pOutput->FindClosestMatchingMode1(&preferred_mode, &selected_mode, nullptr);

    if (FAILED(hr)) {
      ERR("DXGI: Failed to query closest mode:"
          "\n"
          "  Format: ",
          preferred_mode.Format,
          "\n"
          "  Mode:   ",
          preferred_mode.Width, "x", preferred_mode.Height, "@",
          preferred_mode.RefreshRate.Numerator / std::max(preferred_mode.RefreshRate.Denominator, 1u));
      return hr;
    }

    if (!selected_mode.RefreshRate.Denominator)
      selected_mode.RefreshRate.Denominator = 1;

    DXGI_OUTPUT_DESC output_desc;
    if (HRESULT hr = pOutput->GetDesc(&output_desc); FAILED(hr))
      return hr;
    wsi::WsiMode wsi_mode{
        selected_mode.Width,
        selected_mode.Height,
        {selected_mode.RefreshRate.Numerator, selected_mode.RefreshRate.Denominator},
        GetMonitorFormatBpp(selected_mode.Format),
        selected_mode.ScanlineOrdering == DXGI_MODE_SCANLINE_ORDER_UPPER_FIELD_FIRST ||
            selected_mode.ScanlineOrdering == DXGI_MODE_SCANLINE_ORDER_LOWER_FIELD_FIRST
    };
    if (!wsi::setWindowMode(output_desc.Monitor, hWnd, wsi_mode))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    *pDisplayMode = selected_mode;
    init_refresh_rate_ = double(selected_mode.RefreshRate.Numerator) / double(selected_mode.RefreshRate.Denominator);
    return S_OK;
  }

  HRESULT
  RestoreDisplayMode(HMONITOR hMonitor) {
    if (!hMonitor)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    if (!wsi::restoreDisplayMode(hMonitor))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    init_refresh_rate_ = DBL_MAX;
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetFullscreenState(BOOL *pFullscreen, IDXGIOutput **ppTarget) final {
    HRESULT hr = S_OK;

    if (pFullscreen != nullptr)
      *pFullscreen = !fullscreen_desc_.Windowed;

    if (ppTarget != nullptr)
      *ppTarget = target_.ref();

    return hr;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetDesc(DXGI_SWAP_CHAIN_DESC *pDesc) final {
    if (!pDesc)
      return FAIL(E_INVALIDARG);

    pDesc->BufferDesc.Width = desc_.Width;
    pDesc->BufferDesc.Height = desc_.Height;
    pDesc->BufferDesc.RefreshRate = fullscreen_desc_.RefreshRate;
    pDesc->BufferDesc.Format = desc_.Format;
    pDesc->BufferDesc.ScanlineOrdering = fullscreen_desc_.ScanlineOrdering;
    pDesc->BufferDesc.Scaling = fullscreen_desc_.Scaling;
    pDesc->SampleDesc = desc_.SampleDesc;
    pDesc->BufferUsage = desc_.BufferUsage;
    pDesc->BufferCount = desc_.BufferCount;
    pDesc->OutputWindow = hWnd;
    pDesc->Windowed = fullscreen_desc_.Windowed;
    pDesc->SwapEffect = desc_.SwapEffect;
    pDesc->Flags = desc_.Flags;
    return S_OK;
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT flags) final {
    return Resize(BufferCount, Width, Height, Format, flags, nullptr, nullptr);
  }

  HRESULT
  Resize(
      UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT flags, const UINT *pCreationNodeMask,
      IUnknown *const *ppPresentQueue
  ) {
    // held buffers cannot be retired (IDXGISwapChain::ResizeBuffers, Remarks).
    {
      std::lock_guard<mullion::mutex> lock(buffer_refs_.mutex);
      if (buffer_refs_.referenced_buffers)
        return FAIL(DXGI_ERROR_INVALID_CALL);
    }
    // the new buffers first: the swap chain stays as it is when they cannot be made. 0 and DXGI_FORMAT_UNKNOWN keep
    // what there is (the window's size for a size of 0), and the flags are the swap chain's from now on, except that
    // tearing is allowed for a swap chain's whole life (IDXGISwapChain::ResizeBuffers)
    auto desc = desc_;
    wsi::getWindowSize(hWnd, &desc.Width, &desc.Height);
    if (Width)
      desc.Width = Width;
    if (Height)
      desc.Height = Height;
    if (Format != DXGI_FORMAT_UNKNOWN)
      desc.Format = Format;
    if (BufferCount)
      desc.BufferCount = BufferCount;
    if (desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
      return E_INVALIDARG;
    if (!IsFlipSwapChainFormat(desc.Format))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (desc.BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS)
      return FAIL(E_INVALIDARG);
    if (desc.BufferCount < 2)
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if ((flags ^ desc_.Flags) &
        (DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    desc.Flags = flags;
    auto backbuffer_desc = backbuffer_desc_;
    backbuffer_desc.Width = std::max(desc.Width, 1u);
    backbuffer_desc.Height = std::max(desc.Height, 1u);
    backbuffer_desc.Format = desc.Format;
    decltype(backbuffers_) backbuffers;
    std::vector<PresentQueue> present_queues(ppPresentQueue || presentation_queue_ ? desc.BufferCount : 0);
    D3D12_HEAP_PROPERTIES heap_props = device_->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_DEFAULT);
    for (UINT i = 0; i < present_queues.size(); i++) {
      auto &present = present_queues[i];
      Com<ID3D12Device> device;
      UINT mask = pCreationNodeMask && pCreationNodeMask[i] ? pCreationNodeMask[i] : 1;
      auto object = ppPresentQueue ? ppPresentQueue[i] : static_cast<IUnknown *>(queue_.ptr());
      if (!std::has_single_bit(mask) || UINT(std::bit_width(mask)) > device_->GetNodeCount() || !object ||
          FAILED(object->QueryInterface(IID_PPV_ARGS(&present.queue))) ||
          FAILED(present.queue->GetDevice(IID_PPV_ARGS(&device))) || device.ptr() != device_)
        return DXGI_ERROR_INVALID_CALL;
      auto queue_desc = present.queue->GetDesc();
      if (queue_desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || (queue_desc.NodeMask ? queue_desc.NodeMask : 1) != mask)
        return DXGI_ERROR_INVALID_CALL;
      if (HRESULT hr = CreateFence(device_, 0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&present.ready)); FAILED(hr))
        return hr;
    }
    for (unsigned i = 0; i < desc.BufferCount; i++) {
      if (pCreationNodeMask) {
        heap_props.CreationNodeMask = pCreationNodeMask[i] ? pCreationNodeMask[i] : 1;
        heap_props.VisibleNodeMask =
            std::numeric_limits<UINT>::max() >> (std::numeric_limits<UINT>::digits - device_->GetNodeCount());
      }
      Com<ID3D12Resource> backbuffer;
      if (HRESULT hr = mullion::CreateCommittedTexture(
              device_, &heap_props, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES, &backbuffer_desc,
              D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(&backbuffer), &buffer_refs_
          );
          FAILED(hr))
        return hr;
      backbuffers.push_back(reinterpret_cast<MTLD3D12Resource *>(backbuffer.ptr()));
    }
    if (ppPresentQueue && !presentation_queue_) {
      Com<ID3D12CommandQueue> queue;
      Com<ID3D12Fence> finished;
      D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
      if (HRESULT hr = CreateCommandQueue(device_, &queue_desc, IID_PPV_ARGS(&queue)); FAILED(hr))
        return hr;
      if (HRESULT hr = CreateFence(device_, 0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&finished)); FAILED(hr))
        return hr;
      presentation_queue_ = static_cast<MTLD3D12CommandQueue *>(queue.ptr());
      present_finished_ = std::move(finished);
    }
    Rc<SpatialScaler> scaler;
    WMT::Reference<WMT::Texture> upscaled;
    if (metalfx_) {
      auto &color = backbuffers[0]->texture;
      WMTTextureInfo info{};
      info.pixel_format = color->pixelFormat();
      // the display's (or the window's) resolution; the factor where the layer has no size yet
      info.width = uint32_t(backbuffer_desc.Width * scale_factor);
      info.height = uint32_t(backbuffer_desc.Height * scale_factor);
      presenter->upscaleOutputSize(uint32_t(backbuffer_desc.Width), backbuffer_desc.Height, info.width, info.height);
      if (!scene::Upscales(backbuffer_desc.Width, backbuffer_desc.Height, info.width, info.height)) {
        Logger::info("MetalFX: presenting directly at native resolution");
      } else {
        info.depth = 1;
        info.array_length = 1;
        info.type = WMTTextureType2D;
        info.mipmap_level_count = 1;
        info.sample_count = 1;
        info.usage = WMTTextureUsage(WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite | WMTTextureUsageRenderTarget);
        info.options = WMTResourceOptions(WMTResourceStorageModePrivate | WMTResourceHazardTrackingModeUntracked);
        upscaled = device_->GetMTLDevice().newTexture(info);
        WMTFXSpatialScalerInfo scaler_info{
            .color_format = color->pixelFormat(),
            .output_format = color->pixelFormat(),
            .input_width = uint32_t(backbuffer_desc.Width),
            .input_height = backbuffer_desc.Height,
            .output_width = info.width,
            .output_height = info.height,
        };
        if (upscaled)
          scaler = new SpatialScaler(device_->GetMTLDevice(), scaler_info, device_->UsesMetal4());
        if (!upscaled || !scaler->scaler()) {
          WARN("MetalFX: no spatial scaler for ", backbuffer_desc.Width, "x", backbuffer_desc.Height, " to ", info.width,
               "x", info.height, "; presenting without it");
          scaler = nullptr;
          upscaled = {};
        } else {
          Logger::info(str::format(
              "MetalFX: spatial upscaling ", backbuffer_desc.Width, "x", backbuffer_desc.Height, " to ", info.width, "x",
              info.height, device_->UsesMetal4() ? " (Metal 4)" : ""
          ));
        }
      }
    }

    desc_ = desc;
    backbuffer_desc_ = backbuffer_desc;
    backbuffers_ = std::move(backbuffers);
    present_queues_ = std::move(present_queues);
    if (device_->scene_scaling)
      device_->scene_scaling->Resize(device_, this, desc.Width, desc.Height);
    RetireScaler();
    metalfx_scaler_ = std::move(scaler);
    upscaled_ = std::move(upscaled);
    // the first of the new buffers is the next to be presented
    current_buffer_ = 0;
    settings_.Resized();
    ApplyLayerProps();
    return S_OK;
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  ResizeTarget(const DXGI_MODE_DESC *pDesc) final {
    if (!pDesc)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    if (!wsi::isWindow(hWnd))
      return FAIL(DXGI_ERROR_INVALID_CALL);

    ModeSetGuard::ModeSetInProgress modeset_inprogress(modeset_guard_);
    if (modeset_inprogress)
      return DXGI_STATUS_MODE_CHANGE_IN_PROGRESS;

    // Promote display mode
    DXGI_MODE_DESC1 newDisplayMode = {};
    newDisplayMode.Width = pDesc->Width;
    newDisplayMode.Height = pDesc->Height;
    newDisplayMode.RefreshRate = pDesc->RefreshRate;
    newDisplayMode.Format = pDesc->Format;
    newDisplayMode.ScanlineOrdering = pDesc->ScanlineOrdering;
    newDisplayMode.Scaling = pDesc->Scaling;

    if (fullscreen_desc_.Windowed) {
      if (!wsi::resizeWindow(hWnd, &window_state_, newDisplayMode.Width, newDisplayMode.Height))
        return FAIL(DXGI_ERROR_INVALID_CALL);
    } else {
      RECT bounds{}, rect{};
      if (!wsi::getDesktopCoordinates(monitor_, &bounds) || !GetWindowRect(hWnd, &rect))
        return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
      auto state = window_state_;
      if (rect.right - rect.left != bounds.right - bounds.left ||
          rect.bottom - rect.top != bounds.bottom - bounds.top) {
        state.rect = rect;
        state.style = GetWindowLongW(hWnd, GWL_STYLE);
        state.exstyle = GetWindowLongW(hWnd, GWL_EXSTYLE);
      }
      if (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH)
        if (HRESULT hr = ChangeDisplayMode(target_.ptr(), &newDisplayMode); FAILED(hr))
          return hr;
      if (!wsi::updateFullscreenWindow(monitor_, hWnd, &state, false))
        return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
      window_state_ = state;
    }
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (pDesc->RefreshRate.Numerator != 0)
      fullscreen_desc_.RefreshRate = pDesc->RefreshRate;
    fullscreen_desc_.ScanlineOrdering = pDesc->ScanlineOrdering;
    fullscreen_desc_.Scaling = pDesc->Scaling;
    return S_OK;
  };

  void
  ApplyLayerProps() {
    settings_.Update(desc_, fullscreen_desc_.Windowed, hWnd, *presenter);
    auto target_color_space = ConvertColorSpace(
        desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : colorspace_,
        LayerSupportEDR()
    );
    // the target scaled as MetalFX scales the buffer: a window the picture keeps its size in has its own size
    double width = settings_.target_width * (upscaled_ ? double(upscaled_.width()) / desc_.Width : 1.0),
           height = settings_.target_height * (upscaled_ ? double(upscaled_.height()) / desc_.Height : 1.0);
    if (presenter->changeLayerProperties(desc_.Format, target_color_space, width, height, desc_.SampleDesc.Count)) {
      // TODO(d3d12): flush command queue
    }
  };

  HRESULT GetOutputFromMonitor(
          HMONITOR                  Monitor,
          IDXGIOutput1**            ppOutput) {
    if (!ppOutput)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    Com<IDXGIAdapter> adapter;
    Com<IDXGIOutput> output;

    if (FAILED(device_->GetAdapter(IID_PPV_ARGS(&adapter))))
      return FAIL(E_FAIL);

    for (uint32_t i = 0; SUCCEEDED(adapter->EnumOutputs(i, &output)); i++) {
      DXGI_OUTPUT_DESC outputDesc;
      output->GetDesc(&outputDesc);
      
      if (outputDesc.Monitor == Monitor)
        return output->QueryInterface(IID_PPV_ARGS(ppOutput));
      
      output = nullptr;
    }
    
    return DXGI_ERROR_NOT_FOUND;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetContainingOutput(IDXGIOutput **ppOutput) final {
    InitReturnPtr(ppOutput);
    
    if (!wsi::isWindow(hWnd))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    
    Com<IDXGIOutput1> output;

    if (target_ == nullptr) {
      HRESULT hr = GetOutputFromMonitor(wsi::getWindowMonitor(hWnd), &output);

      if (FAILED(hr))
        return hr;
    } else {
      output = target_;
    }

    *ppOutput = output.ref();
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) final {
    if (!stats)
      return E_INVALIDARG;
    wsi::WsiMode mode;
    if (!wsi::getCurrentDisplayMode(monitor_, &mode) || !mode.refreshRate.numerator || !mode.refreshRate.denominator)
      return DXGI_ERROR_FRAME_STATISTICS_DISJOINT;
    return presenter->frameStatistics(stats, double(mode.refreshRate.numerator) / mode.refreshRate.denominator);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetLastPresentCount(UINT *last_present_count) final {
    if (last_present_count == NULL) {
      return FAIL(E_POINTER);
    }
    *last_present_count = presentation_count_;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetDesc1(DXGI_SWAP_CHAIN_DESC1 *pDesc) final {
    if (pDesc == NULL) {
      return FAIL(E_POINTER);
    }
    *pDesc = desc_;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pDesc) final {
    if (pDesc == NULL) {
      return FAIL(E_POINTER);
    }
    *pDesc = fullscreen_desc_;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetHwnd(HWND *pHwnd) final {
    if (pHwnd == NULL) {
      return FAIL(E_POINTER);
    }
    *pHwnd = hWnd;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetCoreWindow(REFIID refiid, void **ppUnk) final {
    ERR("Not implemented");
    return E_NOTIMPL;
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) final {
    return PresentFrame(SyncInterval, PresentFlags, pPresentParameters);
  }

  // Present and Present1 share PresentFrame, as CreateSwapChain and CreateSwapChainForHwnd share a function
  // (dxgi_factory.cpp, CreateSwapChainForWindow): on ARM64EC a call from Present to Present1 enters Present1's patchable
  // x64 entry, so the Present hooks of overlays and of Streamline's Frame Generation ran twice for each frame
  HRESULT
  PresentFrame(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) {
    trace::PresentTrace traced(presents_, this, SyncInterval, PresentFlags);
    // TEST validates the interval too (IDXGISwapChain::Present, SyncInterval: 0 through 4).
    if (SyncInterval > 4)
      return DXGI_ERROR_INVALID_CALL;
    if (((PresentFlags & DXGI_PRESENT_ALLOW_TEARING) &&
         (SyncInterval || !(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) || !fullscreen_desc_.Windowed)) ||
        ((PresentFlags & DXGI_PRESENT_STEREO_PREFER_RIGHT) && !desc_.Stereo) ||
        (PresentFlags & (DXGI_PRESENT_STEREO_TEMPORARY_MONO | DXGI_PRESENT_RESTRICT_TO_OUTPUT)))
      return DXGI_ERROR_INVALID_CALL;
    if (FAILED(device_->RemovedReason()))
      return FAIL(DXGI_ERROR_DEVICE_REMOVED);
    HRESULT hr = S_OK;
    follower_.follow(hWnd, native_view_);
    if (desc_.Width == 0 || desc_.Height == 0)
      hr = DXGI_STATUS_OCCLUDED;
    if (presenter->direct())
      presenter->observeWindow(hr == DXGI_STATUS_OCCLUDED);
    const bool test = PresentFlags & DXGI_PRESENT_TEST;
    auto credit = FrameLatency::Begin(latency_, test);
    if (test)
      return hr;
    // MULLION_STATS: the call's time, to the end of its frame, in the frame's HITCH line
    hitch::Scope presenting(hitch::Present);
    auto began = diag::profile ? diag::Now() : 0;
    // a window the picture keeps its size in may have another size by now
    if (settings_.Update(desc_, fullscreen_desc_.Windowed, hWnd, *presenter))
      ApplyLayerProps();

    // MULLION_SYNC_INTERVAL: the checks above take the game's interval, the pacing the forced one. MULLION_FPS_CAP takes
    // over from d3d12.preferredMaxFrameRate, and MULLION_PACE says whether Metal or the game's thread paces
    auto pacing = present_pacing::Pace(SyncInterval, sync_forced_, init_refresh_rate_,
                                       present_pacing::CapInEffect(preferred_max_frame_rate, timer_fps_));
    auto plan = present_pacing::Planned(pacing, timer_fps_, pace_wait_);
    double vsync_duration = plan.after;
    PacingLine(SyncInterval, pacing, plan);

    auto &backbuffer = backbuffers_[current_buffer_];
    // the frame presented last is the buffer before this one, which the frame shown keeps where it is not new
    auto &previous = backbuffers_[(current_buffer_ + backbuffers_.size() - 1) % backbuffers_.size()];
    auto copies = backbuffers_.size() > 1 ? PresentCopies(pPresentParameters, desc_.Width, desc_.Height)
                                          : std::vector<PresentCopy>{};
    // the output is mono: a stereo buffer shows its left eye, or its right one when the present prefers it
    auto &shown = backbuffer->texture;
    auto eye = shown->createView(
        {shown->pixelFormat(), WMTTextureType2D, 0, 1, PresentFlags & DXGI_PRESENT_STEREO_PREFER_RIGHT ? 1u : 0u, 1}
    );
    // full screen, the output's gamma ramp
    if (target_)
      presenter->changeGammaRamp(static_cast<MTLDXGIOutput *>(target_.ptr())->GetGammaRamp());
    // MULLION_PRESENT_THREAD: the game, not the queue, waits for the presenter's thread to keep up
    presenter->throttle();
    // MULLION_PACE=wait, MULLION_FPS_CAP: then the frame's deadline, in the HITCH line's present time
    WaitForDeadline(plan.period_ns);
    if (present_queues_.empty()) {
      hr = queue_->Present(
          this, this->presenter.ptr(), backbuffer.ptr(), eye, credit, vsync_duration, dump_id_,
          presentation_count_, previous.ptr(), std::move(copies), metalfx_scaler_.ptr(), upscaled_
      );
    } else {
      // one presentation order, bracketed by the assigned queue's work (IDXGISwapChain3::ResizeBuffers1).
      auto &present = present_queues_[current_buffer_];
      auto sequence = ++presentation_sequence_;
      if (FAILED(hr = present.queue->Signal(present.ready.ptr(), sequence)) ||
          FAILED(hr = presentation_queue_->Wait(present.ready.ptr(), sequence)) ||
          FAILED(
              hr = presentation_queue_->Present(
                  this, presenter.ptr(), backbuffer.ptr(), eye, credit, vsync_duration, dump_id_,
                  presentation_count_, previous.ptr(), std::move(copies), metalfx_scaler_.ptr(), upscaled_
              )
          ) ||
          FAILED(hr = presentation_queue_->Signal(present_finished_.ptr(), sequence)) ||
          FAILED(hr = present.queue->Wait(present_finished_.ptr(), sequence)))
        return hr;
    }
    if (FAILED(hr))
      return hr;

    if (credit)
      credit->Accept();
    presentation_count_ += 1;
    current_buffer_ = (current_buffer_ + 1) % backbuffers_.size();
    presenting.End();
    if (stats::on)
      CountPresent();
    MemoryLines();
    if (began) {
      diag::Write(diag::Line("span", "present", "", GetCurrentThreadId(), began, diag::Now() - began));
      diag::LatencyPresented(present_semaphore_);
    }

    return hr;
  };

  BOOL STDMETHODCALLTYPE
  IsTemporaryMonoSupported() final {
    return FALSE;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetRestrictToOutput(IDXGIOutput **ppRestrictToOutput) final {
    if (!ppRestrictToOutput)
      return FAIL(E_INVALIDARG);
    // a swap chain here is restricted to no output
    *ppRestrictToOutput = nullptr;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  SetBackgroundColor(const DXGI_RGBA *pColor) final {
    return settings_.SetBackgroundColor(pColor);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetBackgroundColor(DXGI_RGBA *pColor) final {
    if (!pColor)
      return FAIL(E_INVALIDARG);
    *pColor = settings_.background;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  SetRotation(DXGI_MODE_ROTATION Rotation) final {
    return settings_.SetRotation(desc_, Rotation);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetRotation(DXGI_MODE_ROTATION *pRotation) final {
    if (!pRotation)
      return FAIL(E_INVALIDARG);
    *pRotation = settings_.rotation;
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  SetSourceSize(UINT Width, UINT Height) override {
    return settings_.SetSourceSize(desc_, Width, Height);
  };

  HRESULT STDMETHODCALLTYPE
  GetSourceSize(UINT *pWidth, UINT *pHeight) override {
    return settings_.GetSourceSize(desc_, pWidth, pHeight);
  };

  HRESULT STDMETHODCALLTYPE
  SetMaximumFrameLatency(UINT max_latency) override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (max_latency == 0 || max_latency > DXGI_MAX_SWAP_CHAIN_BUFFERS) {
      return FAIL(DXGI_ERROR_INVALID_CALL);
    }
    if (max_latency > frame_latency) {
      if (diag::profile)
        diag::LatencyReleased(present_semaphore_);
      ReleaseSemaphore(present_semaphore_, max_latency - frame_latency, nullptr);
    }
    frame_latency = max_latency;

    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  GetMaximumFrameLatency(UINT *max_latency) override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (max_latency) {
      *max_latency = frame_latency;
    }
    return S_OK;
  };

  HANDLE STDMETHODCALLTYPE
  GetFrameLatencyWaitableObject() override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) {
      return nullptr;
    }

    HANDLE result = nullptr;
    HANDLE processHandle = GetCurrentProcess();

    if (!DuplicateHandle(processHandle, present_semaphore_, processHandle, &result, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
      return nullptr;
    }
    if (diag::profile)
      diag::LatencyTaken(present_semaphore_);

    return result;
  };

  HRESULT STDMETHODCALLTYPE
  SetMatrixTransform(const DXGI_MATRIX_3X2_F *matrix) override {
    return FAIL(DXGI_ERROR_INVALID_CALL);
  };

  HRESULT STDMETHODCALLTYPE
  GetMatrixTransform(DXGI_MATRIX_3X2_F *matrix) override {
    return FAIL(DXGI_ERROR_INVALID_CALL);
  };

  HRESULT STDMETHODCALLTYPE
  CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT *pColorSpaceSupport) override {
    if (!pColorSpaceSupport)
      return FAIL(E_INVALIDARG);
    *pColorSpaceSupport = CGColorSpace_checkColorSpaceSupported(ConvertColorSpace(ColorSpace, false))
                              ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT
                              : 0;
    return S_OK;
  };

  UINT STDMETHODCALLTYPE
  GetCurrentBackBufferIndex() override {
    return current_buffer_;
  }

  MULLION_HOTPATCHABLE
  HRESULT STDMETHODCALLTYPE
  ResizeBuffers1(
      UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT SwapChainFlags, const UINT *pCreationNodeMask,
      IUnknown *const *ppPresentQueue
  ) override {
    if (!pCreationNodeMask || !ppPresentQueue)
      return DXGI_ERROR_INVALID_CALL;
    return Resize(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue);
  }

  HRESULT STDMETHODCALLTYPE
  SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override {
    UINT support = 0;
    CheckColorSpaceSupport(ColorSpace, &support);
    if (!(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
      return FAIL(E_INVALIDARG);
    auto target_color_space = ConvertColorSpace(ColorSpace, LayerSupportEDR());
    if (presenter->changeLayerColorSpace(target_color_space)) {
      // TODO(d3d12): flush command queue
    }
    colorspace_ = ColorSpace;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void *pMetaData) override {
    // the metadata is for a monitor to adjust its output by and "may be ignored" (IDXGISwapChain4::SetHDRMetaData):
    // it does not change the pixels presented
    return S_OK;
  }
};

HRESULT
CreateSwapChain(
    IDXGIFactory1 *pFactory, MTLD3D12Device *pDevice, MTLD3D12CommandQueue *pQueue, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
    IDXGISwapChain1 **ppSwapChain
) {
  // Direct3D 12 Swap Chains, Swap effects: only flip sequential and flip discard are supported
  if (pDesc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL && pDesc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD)
    return FAIL(DXGI_ERROR_INVALID_CALL);
  auto swapchain = Com<MTLD3D12SwapChain>::transfer(new MTLD3D12SwapChain(pFactory, pDevice, pQueue, hWnd, pDesc, pFullscreenDesc));
  HRESULT hr = swapchain->InitializeLatency();
  if (FAILED(hr))
    return hr;
  hr = swapchain->ResizeBuffers(0, pDesc->Width, pDesc->Height, DXGI_FORMAT_UNKNOWN, pDesc->Flags);
  if (FAILED(hr))
    return hr;
  if (pFullscreenDesc && !pFullscreenDesc->Windowed) {
    hr = swapchain->SetFullscreenState(TRUE, nullptr);
    if (FAILED(hr)) {
      HRESULT restore_hr = swapchain->SetFullscreenState(FALSE, nullptr);
      if (FAILED(restore_hr))
        return restore_hr;
      if (hr != DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
        return hr;
      // fullscreen unavailable at creation returns a windowed swap chain (IDXGIFactory::CreateSwapChain, Remarks).
      hr = DXGI_STATUS_OCCLUDED;
    }
  }
  *ppSwapChain = swapchain.takeOwnership();
  return hr;
}

}; // namespace mullion
