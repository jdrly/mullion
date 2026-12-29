// contract: a pipeline's members are all set before its compile is queued, as a compile thread reads them from then on
// ("Two expression evaluations conflict if one of them modifies a memory location and the other one reads or modifies
// the same memory location", [intro.races]): what a pipeline keeps for topologies with adjacency sets the masks of its
// targets again, and does so before. one whose adjacency inputs fail queues no compile. the functions are
// d3d12_pipeline_graphics.cpp's (d3d12_parts.py), the compile threads d3d12_deferred_pipeline.hpp's, and Metal is a fake
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>
enum { THREAD_PRIORITY_LOWEST, THREAD_PRIORITY_BELOW_NORMAL };
static int GetCurrentThread() { return 0; }
static void SetThreadPriority(int, int) {}
#include "Metal.hpp"
#include "../../src/d3d12/d3d12_deferred_pipeline.hpp"

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::fprintf(stderr, "failed: line %d: %s\n", __LINE__, #what), std::_Exit(1)
#undef ERR
#undef FAIL
#define ERR(...) (void)0
#define FAIL(hr) (hr)

void NSObject_retain(obj_handle_t) {}
void NSObject_release(obj_handle_t) {}
obj_handle_t NSObject_description(obj_handle_t) { return 0; }
uint32_t NSString_getCString(obj_handle_t, char *, uint64_t, WMTStringEncoding) { return 0; }
bool WMTSetThreadQoS(uint32_t) { return true; }
void mullion::Logger::info(const std::string &) {}
void mullion::Logger::warn(const std::string &) {}
std::string
mullion::env::getEnvVar(const char *) {
  return {};
}

using namespace mullion;

static std::atomic<int> compiles, queued;

struct Device {
  void
  Defer(std::shared_ptr<DeferredPipeline> pipeline, int) {
    queued++;
    DeferredPipeline::Queue(std::move(pipeline));
  }
};

struct Description {
  int VS, PS;
};

struct Pipeline {
  Device *device_;
  std::string name = "test";
  uint32_t rtv_mask = 0, dsv_mask = 0;
  bool pixel_shader = true;
  int archive_key = 0;
  WMT::Reference<WMT::RenderPipelineState> pso;
  std::shared_ptr<int> topology_inputs_;
  std::shared_ptr<DeferredPipeline> deferred;
  mullion::mutex render_targets_mutex_;
#define PART_DESCRIPTOR
#include "d3d12_parts.hpp"

  explicit Pipeline(Device &device) : device_(&device) {}
  ~Pipeline() {
    if (deferred)
      deferred->Cancel();
  }

  void DumpShaders(std::initializer_list<int>) {}
  template <typename Info>
  WMT::Reference<WMT::RenderPipelineState>
  MetalPipeline(const Info &, WMT::Reference<WMT::Error> &) {
    return WMT::Reference<WMT::RenderPipelineState>(WMT::RenderPipelineState{obj_handle_t(++compiles)});
  }
#define PART_CREATE_PIPELINE
#include "d3d12_parts.hpp"

  // as InitializePSO does, for the pipeline and once more for its adjacency inputs
  void
  Targets() {
    for (uint32_t i = 0; i < 8; i++)
      rtv_mask |= 1u << i;
    dsv_mask = 3;
  }

  HRESULT
  Initialize(bool adjacency, bool fails) {
    WMTRenderPipelineInfo info;
    WMT::InitializeRenderPipelineInfo(info);
    WMT::Reference<WMT::Error> err;
    WMT::Reference<WMT::Function> vs_func(WMT::Function{1}), ps_func(WMT::Function{2});
    Description description{}, *pDesc = &description;
    Targets();
    auto geometry_inputs = [&] {
      Targets();
      return fails ? nullptr : std::make_shared<int>(1);
    };
#define PART_PLAIN_PIPELINE
#include "d3d12_parts.hpp"
    return S_OK;
  }
};

int
main() {
  Device device;
  for (int i = 0; i < 300; i++) {
    Pipeline pipeline(device);
    bool adjacency = i % 3;
    EXPECT(pipeline.Initialize(adjacency, false) == S_OK && bool(pipeline.topology_inputs_) == adjacency);
    // some go with their compile queued or under way
    if (i % 5 == 0)
      continue;
    pipeline.deferred->Wait();
    EXPECT(pipeline.pso && pipeline.pipeline_descriptors_.count(pipeline.pso.handle));
  }
  EXPECT(queued == 300);
  {
    Pipeline pipeline(device);
    EXPECT(FAILED(pipeline.Initialize(true, true)) && !pipeline.deferred && queued == 300);
  }
  std::puts("passed");
  // the compile threads wait for more, which exit would destroy
  std::fflush(stdout);
  std::_Exit(0);
}
