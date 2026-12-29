// which draws the emulated depth bounds test takes, and the passes that zero a new committed depth stencil texture:
// src/d3d12's own lines (depth_stencil_start.sh), against a device that records the passes
#include "../../src/winemetal/winemetal.h"
#include <windows.h>
#include <unknwn.h>
#include <d3d12.h>
#include <cstdio>
#include <cstring>
#include <vector>

// the native headers are older than the flag
static constexpr UINT D3D12_HEAP_FLAG_CREATE_NOT_ZEROED = 0x1000;

#define WARN(...) (warnings++)

static int warnings = 0, commits = 0, waits = 0;
static std::vector<WMTRenderPassInfo> passes;
static WMTCommandBufferStatus status = WMTCommandBufferStatusCompleted;

namespace WMT {
struct Encoder {
  void endEncoding() {}
};
struct CommandBuffer {
  Encoder
  renderCommandEncoder(const WMTRenderPassInfo &info) {
    passes.push_back(info);
    return {};
  }
  void commit() { commits++; }
  void waitUntilCompleted() { waits += commits; }
  WMTCommandBufferStatus status() { return ::status; }
};
struct Queue {
  CommandBuffer commandBuffer() { return {}; }
};
struct Device {
  Queue newCommandQueue(uint64_t) { return {}; }
};
static int MakeAutoreleasePool() { return 0; }
// Metal.hpp's defaults of the attachments: a depth of 1
static void
InitializeRenderPassInfo(WMTRenderPassInfo &info) {
  std::memset(&info, 0, sizeof(info));
  info.depth.load_action = info.stencil.load_action = WMTLoadActionClear;
  info.depth.clear_depth = 1.0f;
}
}

static unsigned
DepthStencilPlanarFlags(WMTPixelFormat format) {
  return format == WMTPixelFormatDepth32Float_Stencil8 ? 3 : format == WMTPixelFormatDepth32Float ? 1 : 0;
}

struct Allocation {
  obj_handle_t texture() { return 7; }
};
struct Texture {
  WMTPixelFormat format;
  unsigned mips = 1, slices = 1;
  Allocation allocation{};
  WMTPixelFormat pixelFormat(int = 0) const { return format; }
  unsigned miplevelCount() const { return mips; }
  unsigned arrayLength() const { return slices; }
  Allocation *current() { return &allocation; }
};
struct MTLD3D12Device {
  WMT::Device GetMTLDevice() { return {}; }
};

static void
#include "zero.inc"

struct Made {
  D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  bool not_zeroed = false, placed = false, adopted = false, reserved = false;
};

static size_t
Make(Texture made, Made how) {
  struct {
    Texture *made;
    Texture *ptr() { return made; }
  } storage{&made};
  MTLD3D12Device device, *device_ = &device;
  struct {
    D3D12_RESOURCE_FLAGS Flags;
  } desc_{how.flags};
  const bool pHeap = how.placed, pTexture = how.adopted, Reserved = how.reserved;
  const UINT HeapFlags = how.not_zeroed ? D3D12_HEAP_FLAG_CREATE_NOT_ZEROED : 0;
  passes.clear();
  warnings = commits = waits = 0;
#include "made.inc"
  return passes.size();
}

static bool
Tested(float min, float max, bool emulated = true, WMTPixelFormat format = WMTPixelFormatDepth32Float_Stencil8) {
  struct {
    bool depth_bounds_emulated;
    unsigned dsv_mask;
  } pso{emulated, 3}, *pso_graphics_ = &pso;
  Texture texture{format};
  struct {
    ::Texture *Texture;
    int View;
  } dsv{&texture, 0};
  const float depth_bounds_[2] = {min, max};
#include "tested.inc"
  return bounds_tested;
}

static int failures = 0;

static void
check(bool ok, const char *what) {
  if (!ok)
    failures++, std::printf("failed: %s\n", what);
}

int
main() {
  check(!Tested(0, 1), "the default range tests nothing");
  check(!Tested(-1, 2), "a range wider than [0, 1] tests nothing");
  check(Tested(0, .5f), "a range that ends inside [0, 1] tests");
  check(Tested(.5f, 1), "a range that starts inside [0, 1] tests");
  check(Tested(.4f, .6f), "a range inside [0, 1] tests");
  check(Tested(1, 0), "an inverted range tests, and fails every sample");
  check(!Tested(.4f, .6f, false), "a pipeline that doesn't emulate the test has none");
  check(!Tested(.4f, .6f, true, WMTPixelFormatStencil8), "a view without depth has none");

  const Texture both{WMTPixelFormatDepth32Float_Stencil8, 3, 2};
  check(Make(both, {}) == 6, "each mip level of each slice has a pass");
  bool seen[3][2] = {};
  for (auto &pass : passes) {
    check(pass.depth.texture == 7 && pass.depth.load_action == WMTLoadActionClear && pass.depth.clear_depth == 0 &&
              pass.depth.store_action == WMTStoreActionStore,
          "the depth is cleared to 0 and stored");
    check(pass.stencil.texture == 7 && pass.stencil.load_action == WMTLoadActionClear &&
              pass.stencil.clear_stencil == 0 && pass.stencil.store_action == WMTStoreActionStore,
          "the stencil is cleared to 0 and stored");
    check(pass.depth.level == pass.stencil.level && pass.depth.slice == pass.stencil.slice,
          "both planes of a pass are one subresource's");
    if (pass.depth.level < 3 && pass.depth.slice < 2)
      seen[pass.depth.level][pass.depth.slice] = true;
  }
  for (auto &level : seen)
    for (bool slice : level)
      check(slice, "every subresource is cleared");
  check(commits == 1 && waits == 1, "the clears are done before the application has the texture");
  check(!warnings, "clears that ran write no line");
  check(Make({WMTPixelFormatDepth32Float}, {}) == 1 && !passes[0].stencil.texture, "a depth alone has no stencil");

  check(!Make(both, {.flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET}), "a color texture is left as it is");
  check(!Make(both, {.not_zeroed = true}), "CREATE_NOT_ZEROED lifts the zeros");
  check(!Make(both, {.placed = true}), "a placed texture keeps its heap's memory");
  check(!Make(both, {.adopted = true}), "an adopted texture keeps its contents");
  check(!Make(both, {.reserved = true}), "a reserved texture has no memory to clear");
  status = WMTCommandBufferStatusError;
  Make(both, {});
  check(warnings == 1, "clears that failed write one line");
  std::printf("depth stencil start %s\n", failures ? "failed" : "passed");
  return failures != 0;
}
