// contract: what a copy before the open render pass reads is written there by no later upload or copy, as Metal 3
// orders no commands within a blit encoder, and other copies out of it still go there (HoistedCopy and
// RenamedCopyDestination in d3d11_context_impl.cpp, whose functions these are). the rest of the context is a fake
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)
#define FAILED(result) ((result) < 0)

using HRESULT = int;
using UINT = unsigned;
constexpr int D3D11_MAP_WRITE_DISCARD = 4;
struct D3D11_MAPPED_SUBRESOURCE {};
class ArgumentEncodingContext;
struct BufferAllocation {};
template <typename T> using Rc = std::shared_ptr<T>;
namespace env {
std::string
getEnvVar(const char *) {
  return {};
}
} // namespace env
struct D3D11ResourceCommon {
  std::atomic<uint64_t> used_in_pass_ = 0, written_in_pass_ = 0;
};
struct ID3D11Resource : D3D11ResourceCommon {};

class Context {
public:
  static D3D11ResourceCommon *
  GetResourceCommon(ID3D11Resource *resource) {
    return resource;
  }
  // a dynamic buffer of 16 bytes, whose next allocation a map takes
  bool
  GetDynamicBuffer(ID3D11Resource *, UINT *length, UINT *) {
    *length = 16;
    return true;
  }
  HRESULT
  MapResource(ID3D11Resource *resource, UINT, int, UINT, D3D11_MAPPED_SUBRESOURCE *) {
    WrittenInPass(resource);
    return 0;
  }
  std::pair<Rc<BufferAllocation>, uint32_t>
  GetDynamicBufferAllocation(bool) {
    return {};
  }
#include "d3d11_parts.hpp"

  void
  StartPass() {
    pass_prelude_ = std::make_shared<Prelude>();
    pass_seq_++;
  }
};

int
main() {
  Context context;
  ID3D11Resource source, copied, other, renamed;
  EXPECT(!context.HoistedCopy(&copied, &source));

  context.StartPass();
  EXPECT(context.HoistedCopy(&copied, &source));
  EXPECT(!context.HoistedUpdate(&source) && !context.HoistedCopy(&source, &other));
  EXPECT(context.HoistedCopy(&other, &source));

  // the next pass has a prelude of its own
  context.StartPass();
  EXPECT(context.HoistedUpdate(&source));
  // a copy that isn't moved leaves its source as it was
  EXPECT(!context.HoistedCopy(&copied, &source) && !context.IsInPass(copied.used_in_pass_));
  context.UsedInPass(&copied);
  EXPECT(!context.HoistedCopy(&copied, &other) && !context.IsInPass(other.used_in_pass_));

  context.StartPass();
  EXPECT(!context.RenamedCopyDestination(&renamed, &source, 0, 8) && !context.IsInPass(source.used_in_pass_));
  EXPECT(context.RenamedCopyDestination(&renamed, &source, 0, 16));
  EXPECT(!context.HoistedUpdate(&source) && !context.HoistedCopy(&source, &other));
  EXPECT(context.RenamedCopyDestination(&other, &source, 0, 16));
  std::puts("passed");
}
