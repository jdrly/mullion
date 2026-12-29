// contract: a new committed depth or stencil texture is made of zeros by a queue of its own device, and success is
// reported only when the GPU did it: not when Metal gave no queue, command buffer or encoder. a format of neither
// plane has nothing to clear, which is no failure (the caller fails the texture's creation on false).
// ZeroDepthStencil is d3d12_texture.cpp's (d3d12_parts.py); the device, the texture and Metal are fakes
#include <windows.h>
#include <d3d12.h>
#include <cstdio>
#include <vector>
#include "Metal.hpp"
#include "mullion_format.hpp"

using namespace mullion;

static int failures = 0;
#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("FAIL line %d: %s\n", __LINE__, #what), failures++

// handles: a device's is 1 to 9, its queue's 10 times that; one command buffer and one encoder
constexpr obj_handle_t kCommandBuffer = 1000, kEncoder = 1001, kTexture = 1002;

static struct {
  bool no_command_buffer = false;
  unsigned encoders_left = ~0u;
  WMTCommandBufferStatus status = WMTCommandBufferStatusCompleted;
  std::vector<obj_handle_t> queues; // each command buffer's
  std::vector<WMTRenderPassInfo> passes;
  int ended = 0, commits = 0, nil_calls = 0;
} metal;

static void
Called(obj_handle_t handle) {
  metal.nil_calls += !handle;
}

void NSObject_retain(obj_handle_t) {}
void NSObject_release(obj_handle_t) {}
obj_handle_t NSAutoreleasePool_alloc_init() { return 1; }
obj_handle_t MTLDevice_newCommandQueue(obj_handle_t device, uint64_t) { return device * 10; }
obj_handle_t
MTLCommandQueue_commandBuffer(obj_handle_t queue) {
  Called(queue);
  metal.queues.push_back(queue);
  return queue && !metal.no_command_buffer ? kCommandBuffer : NULL_OBJECT_HANDLE;
}
obj_handle_t
MTLCommandBuffer_renderCommandEncoder(obj_handle_t cmdbuf, WMTRenderPassInfo *info) {
  Called(cmdbuf);
  if (!cmdbuf || !metal.encoders_left)
    return NULL_OBJECT_HANDLE;
  metal.encoders_left--;
  metal.passes.push_back(*info);
  return kEncoder;
}
void
MTLCommandEncoder_endEncoding(obj_handle_t encoder) {
  Called(encoder);
  metal.ended++;
}
void
MTLCommandBuffer_commit(obj_handle_t cmdbuf) {
  Called(cmdbuf);
  metal.commits++;
}
void MTLCommandBuffer_waitUntilCompleted(obj_handle_t cmdbuf) { Called(cmdbuf); }
WMTCommandBufferStatus
MTLCommandBuffer_status(obj_handle_t cmdbuf) {
  Called(cmdbuf);
  return cmdbuf ? metal.status : WMTCommandBufferStatusNotEnqueued;
}

struct MTLD3D12Device {
  WMT::Device device;
  WMT::Reference<WMT::CommandQueue> zero_queue;

  explicit MTLD3D12Device(obj_handle_t handle) : device{handle}, zero_queue(device.newCommandQueue(4)) {}
  WMT::Device GetMTLDevice() { return device; }
};

struct Allocation {
  WMT::Texture texture() { return WMT::Texture{kTexture}; }
};

struct Texture {
  WMTPixelFormat format;
  unsigned mips = 1, slices = 1;
  Allocation allocation{};

  WMTPixelFormat pixelFormat() { return format; }
  unsigned miplevelCount() { return mips; }
  unsigned arrayLength() { return slices; }
  Allocation *current() { return &allocation; }
};

#define PART_ZERO_DEPTH_STENCIL
#include "d3d12_parts.hpp"

int
main() {
  MTLD3D12Device first(1), second(2);

  // every mip of every slice, both planes to zero
  Texture both{WMTPixelFormatDepth32Float_Stencil8, 2, 3};
  EXPECT(ZeroDepthStencil(&first, &both));
  EXPECT(metal.passes.size() == 6 && metal.ended == 6 && metal.commits == 1);
  for (unsigned i = 0; i < metal.passes.size(); i++) {
    auto &pass = metal.passes[i];
    EXPECT(pass.depth.texture == kTexture && pass.depth.level == i / 3 && pass.depth.slice == i % 3);
    EXPECT(pass.depth.load_action == WMTLoadActionClear && pass.depth.store_action == WMTStoreActionStore);
    EXPECT(pass.depth.clear_depth == 0.0f);
    EXPECT(pass.stencil.texture == kTexture && pass.stencil.level == i / 3 && pass.stencil.slice == i % 3);
    EXPECT(pass.stencil.load_action == WMTLoadActionClear && pass.stencil.store_action == WMTStoreActionStore);
    EXPECT(pass.stencil.clear_stencil == 0);
  }

  // a second device's texture goes through its own queue
  metal = {};
  Texture depth{WMTPixelFormatDepth32Float, 2};
  EXPECT(ZeroDepthStencil(&second, &depth));
  EXPECT(metal.queues == std::vector<obj_handle_t>{20});
  EXPECT(metal.passes.size() == 2 && !metal.passes[0].stencil.texture);

  // neither plane: nothing is encoded
  metal = {};
  Texture color{WMTPixelFormatRGBA8Unorm, 2};
  EXPECT(ZeroDepthStencil(&first, &color));
  EXPECT(metal.passes.empty() && !metal.commits);

  // no queue
  metal = {};
  MTLD3D12Device none(0);
  EXPECT(!ZeroDepthStencil(&none, &depth));
  EXPECT(metal.passes.empty() && !metal.commits && !metal.nil_calls);

  // no command buffer
  metal = {};
  metal.no_command_buffer = true;
  EXPECT(!ZeroDepthStencil(&first, &depth));
  EXPECT(!metal.commits && !metal.nil_calls);

  // no encoder for the second mip, which would keep what its memory held
  metal = {};
  metal.encoders_left = 1;
  EXPECT(!ZeroDepthStencil(&first, &depth));
  EXPECT(metal.ended == 1 && !metal.commits && !metal.nil_calls);

  // the GPU did not do it
  metal = {};
  metal.status = WMTCommandBufferStatusError;
  EXPECT(!ZeroDepthStencil(&first, &depth));

  if (failures)
    return 1;
  std::puts("passed");
}
