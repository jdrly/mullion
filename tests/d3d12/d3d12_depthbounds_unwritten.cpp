// contract: the depth bounds test on a depth buffer nothing has written (D3D12 Depth Bounds Test spec). "The default
// values are 0 and 1 for the minimum and maximum, respectively", and a D24_UNORM depth is in [0, 1] whatever its bits
// are (D3D11.3 3.2.3, UNORM to FLOAT), so a draw tested against that range or a wider one passes everywhere, and where
// the buffer's contents are undefined too: a placed one whose memory held ones, discarded (DiscardResource). what those
// depths are is not checked. a range inside [0, 1] tests as ever once the depth is cleared, and after a draw
// against the full range has written depth. a committed buffer starts as zeros, both planes ("committed resources and
// heaps are almost always zeroed upon creation", D3D12_HEAP_FLAG_CREATE_NOT_ZEROED), so [0, 0.25] and a stencil test
// for 0 pass everywhere: Apple10 gives a new texture zeros by itself, so only an older GPU tests that part.
// on a GPU without the test (Apple9 and before) a kernel reads the depth, which Metal stores as a float: of memory that
// held something else it can be a NaN, which is in no range.
// https://microsoft.github.io/DirectX-Specs/d3d/DepthBoundsTest.html
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_heap_flags
#include "d3d12_test.hpp"
#include <iterator>

static const char hlsl[] = R"hlsl(
cbuffer C : register(b0) { float depth; uint value; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), depth, 1);
}
uint ps() : SV_Target { return value; }
)hlsl";

// a pipeline stream entry: its type, then its data, at pointer alignment
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename Data> struct alignas(void *) Subobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  Data data;
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!vs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device2> device;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS tier{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS2 options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &tier, sizeof(tier)));
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &options, sizeof(options)));
  if (!expect(options.DepthBoundsTestSupported, "no depth bounds test") ||
      !expect(tier.ResourceHeapTier >= D3D12_RESOURCE_HEAP_TIER_2, "no heap for both a buffer and a depth buffer"))
    return verdict();
  // a band of columns for each result
  const UINT size = 256, band = 32;
  struct Band {
    const char *name;
    UINT want;
  } bands[] = {
      {"undefined depth, the default range", 1},
      {"undefined depth, a range wider than [0, 1]", 2},
      {"depth 0.5, range [0.6, 1]", 0},
      {"depth 0.5, range [0.4, 0.6]", 4},
      {"depth 0.9 written at [0, 1], then range [0.4, 0.6]", 5},
      {"depth 0.9 written at [0, 1], then range [0.8, 1]", 8},
      {"a new committed depth, range [0, 0.25]", 9},
      {"a new committed stencil, equal to 0", 10},
  };
  static_assert(size == band * std::size(bands));

  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
  param.Constants = {0, 0, 2};
  auto rs = root_signature(device.Get(), {1, &param});
  struct {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> rs;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1> depth;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depth_format;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
  } stream{};
  stream.rs.data = rs.Get(), stream.vs.data = bytecode(vs), stream.ps.data = bytecode(ps);
  stream.depth_format.data = DXGI_FORMAT_D24_UNORM_S8_UINT;
  stream.targets.data = {{DXGI_FORMAT_R32_UINT}, 1};
  stream.topology.data = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  stream.rasterizer.data = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  stream.rasterizer.data.DepthClipEnable = TRUE;
  // each tests the depth bounds: one with nothing else, one that writes depth, one that tests the stencil
  auto pipeline = [&](bool write, bool stencil, ComPtr<ID3D12PipelineState> &out) {
    const D3D12_DEPTH_STENCILOP_DESC keep{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                          D3D12_COMPARISON_FUNC_EQUAL};
    stream.depth.data = {write, write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO,
                         D3D12_COMPARISON_FUNC_ALWAYS, stencil, 0xff, 0, keep, keep, TRUE};
    D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
    return device->CreatePipelineState(&desc, IID_PPV_ARGS(&out));
  };
  ComPtr<ID3D12PipelineState> tested, writes, stenciled;
  CHECK(pipeline(false, false, tested));
  CHECK(pipeline(true, false, writes));
  CHECK(pipeline(false, true, stenciled));

  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, DXGI_FORMAT_R32_UINT,
                                        {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  auto depth_desc = target_desc;
  depth_desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
  depth_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
  // a buffer over all of the depth buffer's memory, what the driver keeps beside its texels included
  const auto need = device->GetResourceAllocationInfo(0, 1, &depth_desc);
  const D3D12_RESOURCE_DESC ones_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, need.SizeInBytes, 1, 1, 1,
                                      DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
  const D3D12_HEAP_DESC memory_desc{need.SizeInBytes, heap, need.Alignment,
                                    D3D12_HEAP_FLAG_ALLOW_ALL_BUFFERS_AND_TEXTURES};
  ComPtr<ID3D12Heap> memory;
  CHECK(device->CreateHeap(&memory_desc, IID_PPV_ARGS(&memory)));
  ComPtr<ID3D12Resource> target, ones, undefined, fresh;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  CHECK(device->CreatePlacedResource(
      memory.Get(), 0, &ones_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&ones)
  ));
  CHECK(device->CreatePlacedResource(
      memory.Get(), 0, &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&undefined)
  ));
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&fresh)
  ));
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1}, dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart(),
             undefined_dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  const D3D12_CPU_DESCRIPTOR_HANDLE fresh_dsv{
      undefined_dsv.ptr + device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
  };
  const D3D12_DEPTH_STENCIL_VIEW_DESC view{DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_DSV_DIMENSION_TEXTURE2D};
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  device->CreateDepthStencilView(undefined.Get(), &view, undefined_dsv);
  device->CreateDepthStencilView(fresh.Get(), &view, fresh_dsv);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList1> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

  step("ones in the heap's memory");
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, need.SizeInBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  void *bytes;
  CHECK(upload->Map(0, nullptr, &bytes));
  memset(bytes, 0xff, need.SizeInBytes);
  upload->Unmap(0, nullptr);
  list->CopyBufferRegion(ones.Get(), 0, upload.Get(), 0, need.SizeInBytes);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  CHECK(allocator->Reset());
  CHECK(list->Reset(allocator.Get(), nullptr));

  step("draws tested against depth nothing has written");
  D3D12_RESOURCE_BARRIER alias{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
  alias.Aliasing = {ones.Get(), undefined.Get()};
  list->ResourceBarrier(1, &alias);
  list->DiscardResource(undefined.Get(), nullptr);
  const float zero[4] = {};
  list->ClearRenderTargetView(rtv, zero, 0, nullptr);
  list->SetGraphicsRootSignature(rs.Get());
  D3D12_VIEWPORT viewport{0, 0, (float)size, (float)size, 0, 1};
  list->RSSetViewports(1, &viewport);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  auto draw = [&](UINT at, ID3D12PipelineState *pso, float z, UINT value) {
    const D3D12_RECT columns{LONG(at * band), 0, LONG((at + 1) * band), LONG(size)};
    const UINT constants[2] = {*reinterpret_cast<const UINT *>(&z), value};
    list->RSSetScissorRects(1, &columns);
    list->SetPipelineState(pso);
    list->SetGraphicsRoot32BitConstants(0, 2, constants, 0);
    list->DrawInstanced(3, 1, 0, 0);
  };
  list->OMSetRenderTargets(1, &rtv, FALSE, &undefined_dsv);
  draw(0, tested.Get(), 0, 1); // no OMSetDepthBounds in this list yet
  list->OMSetDepthBounds(-1, 2);
  draw(1, tested.Get(), 0, 2);
  // the same buffer once it is defined
  list->ClearDepthStencilView(undefined_dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.5f, 0, 0, nullptr);
  list->OMSetDepthBounds(0.6f, 1);
  draw(2, tested.Get(), 0, 3);
  list->OMSetDepthBounds(0.4f, 0.6f);
  draw(3, tested.Get(), 0, 4);
  // against the full range, but a depth write all the same: what follows is tested against the new depth
  list->OMSetDepthBounds(0, 1);
  draw(4, writes.Get(), 0.9f, 5);
  draw(5, writes.Get(), 0.9f, 6);
  list->OMSetDepthBounds(0.4f, 0.6f);
  draw(4, tested.Get(), 0, 7);
  list->OMSetDepthBounds(0.8f, 1);
  draw(5, tested.Get(), 0, 8);
  // a committed buffer nothing has touched
  list->OMSetRenderTargets(1, &rtv, FALSE, &fresh_dsv);
  list->OMSetDepthBounds(0, 0.25f);
  draw(6, tested.Get(), 0, 9);
  list->OMSetDepthBounds(0, 1);
  list->OMSetStencilRef(0);
  draw(7, stenciled.Get(), 0, 10);

  const UINT row = size * 4;
  static_assert(size * 4 % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, row * size, D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(forget(readback.Get()));
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION source{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
      result{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  result.PlacedFootprint = {0, {DXGI_FORMAT_R32_UINT, size, size, 1, row}};
  list->CopyTextureRegion(&result, 0, 0, 0, &source, nullptr);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  UINT *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  for (UINT b = 0; b < std::size(bands); b++) {
    step("%s", bands[b].name);
    UINT wrong = 0, x = 0, y = 0;
    for (UINT i = 0; i < size * band; i++) {
      const UINT column = b * band + i % band, line = i / band;
      if (got[line * size + column] != bands[b].want && !wrong++)
        x = column, y = line;
    }
    expect(!wrong, "%u of %u texels, the first at %u,%u: %u, want %u", wrong, size * band, x, y, got[y * size + x],
           bands[b].want);
  }
  readback->Unmap(0, nullptr);
  return verdict();
}
