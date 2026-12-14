#include <bit>
#include <cassert>
#include <cstdint>
#include <initializer_list>

using D3D12_PIPELINE_STATE_SUBOBJECT_TYPE = uint32_t;
constexpr auto D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL = 11u;
constexpr auto D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 = 21u;
constexpr auto D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2 = 26u;
constexpr int E_INVALIDARG = -1, S_OK = 0;
#define ERR(...) ((void)0)

static int
parse(std::initializer_list<uint32_t> types, uint32_t D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MAX_VALID = 25) {
  auto stream_start = reinterpret_cast<const char *>(types.begin());
  auto stream_end = reinterpret_cast<const char *>(types.end());
#include "mask.inc"
  return S_OK;
}

int
main() {
  constexpr uint32_t variants[] = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL,
                                   D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1,
                                   D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2};
  for (auto depth : variants) {
    assert(parse({depth}) == S_OK);
    assert(parse({1, depth, 16}) == S_OK);
    assert(parse({depth, 1, depth}) == E_INVALIDARG);
    for (auto other : variants)
      if (other != depth)
        assert(parse({depth, other}) == E_INVALIDARG);
  }
  assert(parse({1, 1}) == E_INVALIDARG);
  assert(parse({64}) == E_INVALIDARG);
  constexpr uint32_t extended_max = 65;
  assert(parse({0, 32, 63}, extended_max) == S_OK);
  assert(parse({63, 63}, extended_max) == E_INVALIDARG);
  assert(parse({64}, extended_max) == E_INVALIDARG);
}
