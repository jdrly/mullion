// contract: a compute shader whose conversion failed gives no pipeline, and Metal is never asked for one without a
// function (MTLCompiledComputePipelineImpl::RunThreadpoolWork, d3d11_pipeline.cpp). the bridge is a fake here
#include <windows.h>
#include "Metal.hpp"
#include <cstdio>
#include <cstdlib>

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

static constexpr obj_handle_t kFunction = 7, kState = 8;
static unsigned asked, errors;

obj_handle_t
MTLDevice_newComputePipelineState(obj_handle_t, const WMTComputePipelineInfo *info, obj_handle_t *) {
  asked++;
  EXPECT(info->compute_function == kFunction);
  return kState;
}
void
NSObject_retain(obj_handle_t) {}
void
NSObject_release(obj_handle_t) {}
obj_handle_t
NSObject_description(obj_handle_t) {
  return 0;
}
uint64_t
NSString_lengthOfBytesUsingEncoding(obj_handle_t, WMTStringEncoding) {
  return 0;
}
uint32_t
NSString_getCString(obj_handle_t, char *, uint64_t, WMTStringEncoding) {
  return false;
}

#define TRACE(...)
#define ERR(...) errors++

struct ThreadpoolWork {};
struct MTL_COMPILED_SHADER {
  WMT::Function Function;
};
struct CompiledShader : ThreadpoolWork {
  bool ready = false;
  WMT::Function function;
  bool
  GetShader(MTL_COMPILED_SHADER *shader) {
    if (ready)
      *shader = {function};
    return ready;
  }
};
struct Pipeline : ThreadpoolWork {
  struct {
    WMT::Device
    GetMTLDevice() {
      return {};
    }
  } device, *device_ = &device;
  CompiledShader *ComputeShader;
  WMT::Reference<WMT::ComputePipelineState> state_;
  bool tgsize_is_multiple_of_sgwidth = true;
#define PART_COMPUTE_PIPELINE
#include "d3d11_parts.hpp"
};

int
main() {
  CompiledShader shader;
  Pipeline pipeline;
  pipeline.ComputeShader = &shader;
  // the pool runs the shader's conversion first
  EXPECT(pipeline.RunThreadpoolWork() == &shader && !asked);
  shader.ready = true;
  EXPECT(pipeline.RunThreadpoolWork() == &pipeline && !asked && errors == 1 && !pipeline.state_);
  shader.function.handle = kFunction;
  EXPECT(pipeline.RunThreadpoolWork() == &pipeline && asked == 1 && errors == 1 && pipeline.state_);
  std::printf("passed\n");
}
