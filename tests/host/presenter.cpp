// contract: a present waits a bounded time for a drawable, so that a fence behind it is not held up: nextDrawable "may
// block for up to one second" (CAMetalLayer.allowsNextDrawableTimeout), and a layer's property waits for AppKit's main
// thread. a frame without one is dropped, a drawable that came late shows a later frame where it still fits, and the
// last release of a presenter frees it, and its layer and drawable once nextDrawable is back (mullion_presenter.hpp),
// though the thread's closure stays.
// the bridge is a fake here, whose layer keeps its drawables back when a test says so
#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <thread>

// what mullion_presenter.cpp and mullion_diag.hpp name of Windows for functions that nothing here calls
struct BITMAPINFOHEADER {
  DWORD biSize;
  LONG biWidth, biHeight;
  WORD biPlanes, biBitCount;
  DWORD biCompression, biSizeImage;
  LONG biXPelsPerMeter, biYPelsPerMeter;
  DWORD biClrUsed, biClrImportant;
};
struct BITMAPINFO {
  BITMAPINFOHEADER bmiHeader;
  DWORD bmiColors[1];
};
enum { BI_RGB, DIB_RGB_COLORS, COLORONCOLOR, DCX_CACHE };
#define SRCCOPY 0
BOOL GetClientRect(HWND, RECT *);
HDC GetDCEx(HWND, void *, DWORD);
int ReleaseDC(HWND, HDC);
int SetStretchBltMode(HDC, int);
int StretchDIBits(HDC, int, int, int, int, int, int, int, int, const void *, const BITMAPINFO *, UINT, DWORD);
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
DWORD GetCurrentThreadId();
#include "../../src/mullion/mullion_presenter.hpp"

// a thread's closure stays when the thread is done, as in the engine (ThreadFn), so what it still holds would leak
namespace mullion {
struct KeptThread {
  std::function<void()> &run;
  KeptThread(std::function<void()> closure) : run(*new std::function(std::move(closure))) {
    static std::mutex mutex;
    static auto &kept = *new std::vector<std::function<void()> *>;
    std::lock_guard lock(mutex);
    kept.push_back(&run);
  }
  void
  detach() {
    std::thread([&run = run] { run(); }).detach();
  }
};
} // namespace mullion
#define thread KeptThread
#include "../../src/mullion/mullion_presenter.cpp"
#undef thread

using namespace mullion;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// at once: a thread may still wait for the fake, which exit would destroy
#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)

static constexpr obj_handle_t kLayer = 1, kStatistics = 2, kPool = 3, kEncoder = 4, kBackbuffer = 5, kTextures = 1000;
// SWTOR ends itself when a fence is this late, and no present may take as long
static constexpr auto kDeadline = 300ms;

static std::mutex fake;
static std::condition_variable let;
static std::map<obj_handle_t, int> references;
static std::map<obj_handle_t, WMTLayerProps> drawables; // with the layer's properties as each was made
static WMTLayerProps layer_props;
static WMTColorSpace layer_colorspace;
static obj_handle_t next_drawable = 100;
static bool held, asking;
static int asked, counted;
static std::thread::id asker;

void
NSObject_retain(obj_handle_t object) {
  std::lock_guard lock(fake);
  if (object)
    references[object]++;
}
void
NSObject_release(obj_handle_t object) {
  std::lock_guard lock(fake);
  if (object)
    EXPECT(references[object]-- > 0);
}
obj_handle_t
NSAutoreleasePool_alloc_init() {
  std::lock_guard lock(fake);
  references[kPool]++;
  return kPool;
}
obj_handle_t
WMTPresentStatistics_new() {
  std::lock_guard lock(fake);
  references[kStatistics]++;
  return kStatistics;
}
void
MetalLayer_getProps(obj_handle_t, WMTLayerProps *props) {
  std::lock_guard lock(fake);
  *props = layer_props;
}
void
MetalLayer_setProps(obj_handle_t, const WMTLayerProps *props) {
  std::lock_guard lock(fake);
  layer_props = *props;
}
bool
MetalLayer_setColorSpace(obj_handle_t, WMTColorSpace colorspace) {
  std::lock_guard lock(fake);
  layer_colorspace = colorspace;
  return true;
}
obj_handle_t
MetalLayer_nextDrawable(obj_handle_t layer) {
  std::unique_lock lock(fake);
  EXPECT(layer == kLayer && references[kLayer] > 0 && references[kPool] > 0);
  asked++, asking = true, asker = std::this_thread::get_id();
  let.notify_all();
  let.wait(lock, [] { return !held; });
  asking = false;
  let.notify_all();
  drawables[++next_drawable] = layer_props;
  return next_drawable;
}
obj_handle_t
MetalDrawable_texture(obj_handle_t drawable) {
  std::lock_guard lock(fake);
  // the caller holds it, as the pool of the thread that asked for it is gone
  EXPECT(drawables.count(drawable) && references[drawable] > 0);
  return kTextures + drawable;
}
void
MetalDrawable_countPresent(obj_handle_t, obj_handle_t, uint64_t) {
  counted++;
}
static WMTLayerProps
Made(obj_handle_t texture) {
  std::lock_guard lock(fake);
  return texture == kBackbuffer ? layer_props : drawables.at(texture - kTextures);
}
uint64_t
MTLTexture_width(obj_handle_t texture) {
  return Made(texture).drawable_width;
}
uint64_t
MTLTexture_height(obj_handle_t texture) {
  return Made(texture).drawable_height;
}
WMTPixelFormat
MTLTexture_pixelFormat(obj_handle_t texture) {
  return Made(texture).pixel_format;
}
obj_handle_t
MTLCommandBuffer_renderCommandEncoder(obj_handle_t, WMTRenderPassInfo *) {
  return kEncoder;
}
void
MTLRenderCommandEncoder_encodeCommands(obj_handle_t, const wmtcmd_base *) {}
void
MTLCommandEncoder_endEncoding(obj_handle_t) {}
// a frame that reaches a window through GDI, and a labelled one, which are none of these
#define UNUSED                                                                                                         \
  { std::abort(); }
BOOL GetClientRect(HWND, RECT *) UNUSED
HDC GetDCEx(HWND, void *, DWORD) UNUSED
int ReleaseDC(HWND, HDC) UNUSED
int SetStretchBltMode(HDC, int) UNUSED
int StretchDIBits(HDC, int, int, int, int, int, int, int, int, const void *, const BITMAPINFO *, UINT, DWORD) UNUSED
obj_handle_t MTLDevice_newTexture(obj_handle_t, WMTTextureInfo *) UNUSED
obj_handle_t MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo *) UNUSED
obj_handle_t MTLCommandBuffer_blitCommandEncoder(obj_handle_t) UNUSED
void MTLBlitCommandEncoder_encodeCommands(obj_handle_t, const wmtcmd_base *) UNUSED
void MTLCommandEncoder_setLabel(obj_handle_t, obj_handle_t) UNUSED
obj_handle_t NSString_string(const char *, WMTStringEncoding) UNUSED
void Logger::info(const std::string &) UNUSED
void *wsi::aligned_malloc(size_t, size_t) UNUSED
void wsi::aligned_free(void *) UNUSED
void
WMTDiagTimeCalls() {}
void
env::setThreadName(const std::string &) {}
std::string
env::getEnvVar(const char *) {
  return {};
}
const trace::Mask &
mullion::trace::Get() {
  static const Mask none;
  return none;
}

static void
Hold(bool hold) {
  std::lock_guard lock(fake);
  held = hold;
  let.notify_all();
}
static void
Until(bool asks) {
  std::unique_lock lock(fake);
  EXPECT(let.wait_for(lock, 20s, [&] { return asking == asks; }));
}
static int
Asked() {
  std::lock_guard lock(fake);
  return asked;
}

struct Frames {
  Rc<Presenter> presenter;
  Presenter::PresentState state{};
  Clock::duration took{};

  Frames(InternalCommandLibrary &lib) {
    presenter = Rc(new Presenter({}, WMT::MetalLayer{kLayer}, lib, 1, 1, nullptr));
    state.layer_props.drawable_width = 640, state.layer_props.drawable_height = 480;
    state.layer_props.pixel_format = WMTPixelFormatBGRA8Unorm;
    state.colorspace = WMTColorSpaceSRGB;
  }
  // what a queue does before the fence behind the present
  WMT::Reference<WMT::MetalDrawable>
  Present() {
    auto began = Clock::now();
    int fences = 0;
    auto drawable = presenter->encodeCommands(
        WMT::CommandBuffer{}, WMT::Texture{kBackbuffer}, state, [&](WMT::RenderCommandEncoder) { fences++; },
        [&](WMT::RenderCommandEncoder) { fences++; }
    );
    took = Clock::now() - began;
    EXPECT(took < kDeadline && fences == (drawable ? 2 : 0));
    return drawable;
  }
};

int
main() {
  // its constructor makes a library, which these frames take their pipelines without
  alignas(InternalCommandLibrary) static std::byte storage[sizeof(InternalCommandLibrary)];
  auto &lib = reinterpret_cast<InternalCommandLibrary &>(storage);
  {
    Frames frames(lib);
    // drawables that come: each frame has one, of its own properties, asked for on another thread
    for (int i = 1; i <= 20; i++) {
      EXPECT(frames.Present());
      EXPECT(Asked() == i && counted == i);
    }
    EXPECT(asker != std::this_thread::get_id());
    EXPECT(layer_props.drawable_width == 640 && layer_colorspace == WMTColorSpaceSRGB);

    // kept back: frames are dropped, each in time, the later ones sooner, and the layer is asked once
    Hold(true);
    EXPECT(!frames.Present() && frames.took >= 90ms);
    for (int i = 0; i < 5; i++)
      EXPECT(!frames.Present() && frames.took >= 25ms);
    EXPECT(Asked() == 21 && counted == 20);
    // nor does what a queue runs once such a frame's work is done wait a sync interval for each of them
    auto done = Clock::now();
    for (int i = 0; i < 3; i++)
      frames.presenter->drawToWindow(1);
    EXPECT(Clock::now() - done < kDeadline);

    // it comes after all: the next frame shows it, and the one after asks again
    Hold(false), Until(false);
    auto late = frames.Present();
    EXPECT(late && late.handle == next_drawable && Asked() == 21);
    EXPECT(frames.Present() && Asked() == 22);

    // one that no longer fits is let go, for one that does
    auto stale = [&](auto change) {
      Hold(true);
      EXPECT(!frames.Present());
      int before = Asked();
      Hold(false), Until(false);
      auto last = next_drawable;
      change();
      auto drawable = frames.Present();
      EXPECT(drawable && drawable.handle != last && Asked() == before + 1);
      std::lock_guard lock(fake);
      EXPECT(references[last] == 0);
    };
    stale([&] { frames.state.layer_props.drawable_width = 800; });
    EXPECT(layer_props.drawable_width == 800);
    stale([&] { frames.state.layer_props.drawable_height = 600; });
    stale([&] { frames.state.layer_props.pixel_format = WMTPixelFormatRGBA16Float; });
    stale([&] { frames.state.colorspace = WMTColorSpaceHDR_scRGB; });
    EXPECT(layer_colorspace == WMTColorSpaceHDR_scRGB);

    // the last release while the layer keeps a drawable back: at once, and the presenter with it
    Hold(true);
    EXPECT(!frames.Present());
    Until(true);
    auto began = Clock::now();
    frames.presenter = nullptr;
    EXPECT(Clock::now() - began < kDeadline);
    std::lock_guard lock(fake);
    EXPECT(references[kStatistics] == 0 && references[kLayer] == 1);
  }
  // the thread holds the layer until nextDrawable is back, and lets the drawable go too
  Hold(false);
  auto released = [] {
    std::lock_guard lock(fake);
    for (auto &[object, count] : references)
      if (count)
        return false;
    return true;
  };
  for (auto began = Clock::now(); !released(); std::this_thread::sleep_for(1ms))
    EXPECT(Clock::now() - began < 20s);

  // presenters released with their threads idle, or never used
  for (int i = 0; i < 20; i++) {
    Frames frames(lib);
    if (i % 2)
      EXPECT(frames.Present());
  }
  for (auto began = Clock::now(); !released(); std::this_thread::sleep_for(1ms))
    EXPECT(Clock::now() - began < 20s);
  std::puts("passed");
}
