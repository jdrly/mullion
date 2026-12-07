// contract: the lists of one ExecuteCommandLists are one stream of work: "the second command list (D) may begin
// executing work before all work from the first (C) has finished", while two calls are ordered: "the first workload (A)
// finishes before the second workload (B)" (ID3D12CommandQueue::ExecuteCommandLists). so across lists of a call draws
// keep their submission order (D3D11.3 functional specification, 4.2 Fixed Order of Pipeline Results) and a barrier in
// either list orders what it names; across calls everything is ordered. a slow draw ends one list, and a quick one to
// the same target, or a dispatch that reads what the slow one's pixels wrote, begins the next.
// argv[2] "bench": how long a call of lists that nothing orders takes, each a draw to its own target, as a game's
// lists recorded on several threads are; the median and fastest of its runs, argv[3] of them.
#include "d3d12_test.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>

static constexpr UINT size = 512, group = 64, repeats = 4;
// so many iterations a pixel or thread that work after the slow one which did not wait for it would run first
static constexpr UINT work = 1u << 15;
static const char hlsl[] = R"hlsl(
cbuffer Parameters : register(b0) { uint value; uint work; uint mask; };
cbuffer Extra : register(b1) { uint cb_val; };
RWStructuredBuffer<uint> written : register(u0);
RWStructuredBuffer<uint> read : register(u1);
StructuredBuffer<uint> source : register(t0);
struct VsOut { float4 pos : SV_Position; nointerpolation uint val : VALUE; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
VsOut vs_vb(uint val : VALUE, uint id : SV_VertexID) {
  VsOut o;
  o.pos = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
  o.val = val;
  return o;
}
uint slow(uint v) {
  [loop] for (uint i = 0; i < work; i++)
    v = v * 1664525u + 1013904223u;
  return value + (v & mask);
}
uint ps(float4 position : SV_Position) : SV_Target {
  return slow(uint(position.x) ^ uint(position.y));
}
uint write(float4 position : SV_Position) : SV_Target {
  return written[uint(position.y) * SIZE + uint(position.x)] = slow(uint(position.x) ^ uint(position.y));
}
uint read_srv(float4 position : SV_Position) : SV_Target {
  uint idx = uint(position.y) * SIZE + uint(position.x);
  uint v = slow(idx) - value;
  return source[idx] + 1 + (v & mask);
}
uint ps_vb(VsOut input) : SV_Target {
  uint v = slow(uint(input.pos.x) ^ uint(input.pos.y)) - value;
  return input.val + (v & mask);
}
uint ps_cbv(float4 position : SV_Position) : SV_Target {
  uint v = slow(uint(position.x) ^ uint(position.y)) - value;
  return cb_val + (v & mask);
}
[numthreads(GROUP, 1, 1)] void copy(uint3 tid : SV_DispatchThreadID) {
  read[tid.x] = written[tid.x] + 1;
}
[numthreads(GROUP, 1, 1)] void fill(uint3 tid : SV_DispatchThreadID) {
  written[tid.x] = slow(tid.x);
}
)hlsl";

enum Case {
  Draw,
  BarrierBefore,
  BarrierAfter,
  Calls,
  CallsDispatchThenDraw,
  CallsReadThenWrite,
  MidPassUpload,
  MidPassUploadCoalesce,
  MidPassUploadCoalesceConflict,
  MidPassUploadRootCBV,
  MidPassUploadRootCBVConflict,
  TrailingUploadV11StaticTable,
  TrailingUploadV10Table,
  TrailingUploadV10LateCBV,
  TrailingUploadV10Reexecute,
  Cases
};
static const char *names[] = {
    "a draw in the next list",
    "a barrier ending the list",
    "a barrier beginning the next list",
    "the next call, without a barrier",
    "a dispatch then draw followed by a call reading the dispatch's buffer",
    "a draw reading a buffer followed by a call writing it through a UAV",
    "mid-pass buffer uploads (safe hoist and conflicting write-after-read)",
    "mid-pass buffer uploads after >256 bridged and disjoint draws (safe hoist)",
    "mid-pass buffer uploads after >256 bridged and disjoint draws (WAR and WAW conflicts)",
    "mid-pass buffer uploads next to small and end-of-buffer root CBVs (safe hoist)",
    "mid-pass buffer uploads overwriting small and end-of-buffer root CBVs (WAR conflict)",
    "trailing VB upload past v1.1 non-volatile CBV+SRV tables (immediate hoist and pass continuation)",
    "trailing VB upload past v1.0 CBV+SRV tables (deferred hoist and pass continuation)",
    "trailing upload past v1.0 CBV table with late CreateConstantBufferView after Close (no hoist)",
    "re-executing a closed list after creating a CBV on its deferred upload target (no hoist on second run)"};

static std::string
read_file(const std::filesystem::path &path) {
  std::ifstream file(path, std::ios::binary);
  return file ? std::string(std::istreambuf_iterator<char>(file), {}) : std::string();
}

static unsigned
count_lines(const std::string &text, const char *first, const char *second) {
  unsigned found = 0;
  for (size_t at = 0, end; at < text.size(); at = end + 1) {
    end = text.find('\n', at);
    end = end == std::string::npos ? text.size() : end;
    auto line = text.substr(at, end - at);
    found += line.find(first) != std::string::npos && line.find(second) != std::string::npos;
  }
  return found;
}

static std::string
env_string(const char *name) {
  DWORD len = GetEnvironmentVariableA(name, nullptr, 0);
  if (!len)
    return {};
  std::string value(len, '\0');
  DWORD got = GetEnvironmentVariableA(name, value.data(), len);
  value.resize(got && got < len ? got : 0);
  return value;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return 77;
  const std::vector<std::string> defines = {"GROUP=" + std::to_string(group), "SIZE=" + std::to_string(size)};
  auto vs = compiler.compile(hlsl, "vs", "vs", defines), vs_vb = compiler.compile(hlsl, "vs_vb", "vs", defines),
       ps = compiler.compile(hlsl, "ps", "ps", defines), write = compiler.compile(hlsl, "write", "ps", defines),
       read_srv = compiler.compile(hlsl, "read_srv", "ps", defines), ps_vb = compiler.compile(hlsl, "ps_vb", "ps", defines),
       ps_cbv = compiler.compile(hlsl, "ps_cbv", "ps", defines), copy = compiler.compile(hlsl, "copy", "cs", defines),
       fill = compiler.compile(hlsl, "fill", "cs", defines);
  if (!expect(!vs.empty() && !vs_vb.empty() && !ps.empty() && !write.empty() && !read_srv.empty() && !ps_vb.empty() &&
                  !ps_cbv.empty() && !copy.empty() && !fill.empty(),
              "HLSL did not compile"))
    return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER parameters[5] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
      {D3D12_ROOT_PARAMETER_TYPE_SRV},
      {D3D12_ROOT_PARAMETER_TYPE_CBV},
  };
  parameters[0].Constants.Num32BitValues = 3;
  parameters[2].Descriptor.ShaderRegister = 1;
  parameters[4].Descriptor.ShaderRegister = 1;
  auto roots = root_signature(
      device.Get(),
      {UINT(std::size(parameters)), parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  CHECK(roots ? S_OK : E_FAIL);
  ComPtr<ID3D12PipelineState> writing, writing_masked, reading, reading_vb, reading_cbv, copying, filling, drawing;
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{roots.Get(), bytecode(copy)};
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&copying)));
  compute_desc.CS = bytecode(fill);
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&filling)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{roots.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
  desc.SampleDesc = {1, 0};
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&drawing)));
  desc.PS = bytecode(read_srv);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&reading)));
  desc.PS = bytecode(ps_cbv);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&reading_cbv)));
  D3D12_INPUT_ELEMENT_DESC vb_element{"VALUE", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC vb_desc = desc;
  vb_desc.VS = bytecode(vs_vb);
  vb_desc.PS = bytecode(ps_vb);
  vb_desc.InputLayout = {&vb_element, 1};
  CHECK(device->CreateGraphicsPipelineState(&vb_desc, IID_PPV_ARGS(&reading_vb)));
  desc.PS = bytecode(write);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&writing)));
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&writing_masked)));

  // v1.0 (volatile descriptors) and v1.1 (non-volatile descriptors) root signatures with CBV + SRV tables
  D3D12_DESCRIPTOR_RANGE cbv_range_v10{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, 0};
  D3D12_DESCRIPTOR_RANGE srv_range_v10{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER table_params_v10[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
  };
  table_params_v10[0].Constants = {0, 0, 3};
  table_params_v10[1].DescriptorTable = {1, &cbv_range_v10};
  table_params_v10[2].DescriptorTable = {1, &srv_range_v10};
  auto roots_table_v10 = root_signature(
      device.Get(),
      {UINT(std::size(table_params_v10)), table_params_v10, 0, nullptr,
       D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  D3D12_DESCRIPTOR_RANGE1 cbv_range_v11{
      D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, 0};
  D3D12_DESCRIPTOR_RANGE1 srv_range_v11{
      D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, 0};
  D3D12_ROOT_PARAMETER1 table_params_v11[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
  };
  table_params_v11[0].Constants = {0, 0, 3};
  table_params_v11[1].DescriptorTable = {1, &cbv_range_v11};
  table_params_v11[2].DescriptorTable = {1, &srv_range_v11};
  auto roots_table_v11 = root_signature1(
      device.Get(),
      {UINT(std::size(table_params_v11)), table_params_v11, 0, nullptr,
       D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  CHECK(roots_table_v10 && roots_table_v11 ? S_OK : E_FAIL);
  ComPtr<ID3D12PipelineState> reading_cbv_table_v10, reading_vb_table_v10, reading_cbv_table_v11, reading_vb_table_v11;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC table_cbv_desc = desc;
  table_cbv_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  table_cbv_desc.PS = bytecode(ps_cbv);
  table_cbv_desc.pRootSignature = roots_table_v10.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_cbv_desc, IID_PPV_ARGS(&reading_cbv_table_v10)));
  table_cbv_desc.pRootSignature = roots_table_v11.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_cbv_desc, IID_PPV_ARGS(&reading_cbv_table_v11)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC table_vb_desc = vb_desc;
  table_vb_desc.pRootSignature = roots_table_v10.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_vb_desc, IID_PPV_ARGS(&reading_vb_table_v10)));
  table_vb_desc.pRootSignature = roots_table_v11.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_vb_desc, IID_PPV_ARGS(&reading_vb_table_v11)));

  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  // the first list, the second, and the one that reads back
  ComPtr<ID3D12CommandAllocator> allocators[3];
  ComPtr<ID3D12GraphicsCommandList> lists[3];
  for (UINT i = 0; i < 3; i++) {
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[i])));
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].Get(), nullptr,
                                    IID_PPV_ARGS(&lists[i])));
    CHECK(lists[i]->Close());
  }
  ComPtr<ID3D12Fence> fence;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  UINT64 signaled = 0;
  // runs lists in one call and waits for them: the device's reason for being removed, or S_OK
  auto run = [&](UINT count, ID3D12CommandList *const *ran) {
    queue->ExecuteCommandLists(count, ran);
    HRESULT hr;
    if (FAILED(hr = queue->Signal(fence.Get(), ++signaled)) || FAILED(hr = fence->SetEventOnCompletion(signaled, nullptr)))
      return hr;
    return device->GetDeviceRemovedReason();
  };
  auto begin = [&](UINT i) {
    HRESULT hr;
    if (FAILED(hr = allocators[i]->Reset()) || FAILED(hr = lists[i]->Reset(allocators[i].Get(), nullptr)))
      return hr;
    lists[i]->SetGraphicsRootSignature(roots.Get());
    lists[i]->SetComputeRootSignature(roots.Get());
    lists[i]->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    return S_OK;
  };
  D3D12_HEAP_PROPERTIES properties{D3D12_HEAP_TYPE_DEFAULT};

  if (argc > 2 && !strcmp(argv[2], "bench")) {
    constexpr UINT passes = 32, side = 64, bench_work = 1u << 12;
    const UINT runs = argc > 3 ? atoi(argv[3]) : 21;
    D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, DXGI_FORMAT_R32_UINT,
                                    {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> targets[passes];
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, passes};
    CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
    const UINT step_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ComPtr<ID3D12CommandAllocator> bench_allocators[passes];
    ComPtr<ID3D12GraphicsCommandList> bench_lists[passes];
    ID3D12CommandList *ran[passes];
    for (UINT i = 0; i < passes; i++) {
      CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &target_desc,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&targets[i])));
      device->CreateRenderTargetView(targets[i].Get(), nullptr,
                                     {heap->GetCPUDescriptorHandleForHeapStart().ptr + i * step_size});
      CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&bench_allocators[i])));
      CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, bench_allocators[i].Get(), drawing.Get(),
                                      IID_PPV_ARGS(&bench_lists[i])));
      auto list = bench_lists[i].Get();
      list->SetGraphicsRootSignature(roots.Get());
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      D3D12_CPU_DESCRIPTOR_HANDLE rtv{heap->GetCPUDescriptorHandleForHeapStart().ptr + i * step_size};
      list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
      D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      UINT constants[] = {i, bench_work, 0};
      list->SetGraphicsRoot32BitConstants(0, UINT(std::size(constants)), constants, 0);
      list->DrawInstanced(3, 1, 0, 0);
      CHECK(list->Close());
      ran[i] = list;
    }
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    std::vector<double> took;
    for (UINT r = 0; r < runs; r++) {
      LARGE_INTEGER began, ended;
      QueryPerformanceCounter(&began);
      CHECK(run(passes, ran));
      QueryPerformanceCounter(&ended);
      took.push_back(double(ended.QuadPart - began.QuadPart) * 1000 / frequency.QuadPart);
    }
    // the first run makes the pipeline's Metal objects
    took.erase(took.begin());
    std::sort(took.begin(), took.end());
    printf("bench: %u lists of a pass of %ux%u, median %.3f ms, fastest %.3f ms\n", passes, side, side,
           took[took.size() / 2], took[0]);
    return verdict();
  }

  D3D12_RESOURCE_DESC color_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> color;
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &color_desc,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&color)));
  ComPtr<ID3D12DescriptorHeap> rtv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtv_heap)));
  auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(color.Get(), nullptr, rtv);
  const UINT elements = size * size;
  const UINT64 bytes = UINT64(elements) * sizeof(UINT);
  ComPtr<ID3D12Resource> written, read, shared_buf;
  for (auto uav : {std::ref(written), std::ref(read)}) {
    uav.get() = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    CHECK(uav.get() ? S_OK : E_FAIL);
  }
  shared_buf = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto upload_src = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes * 2, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto upload_dst = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON);
  auto fresh_dst = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON);
  CHECK(shared_buf && upload_src && upload_dst && fresh_dst ? S_OK : E_FAIL);

  constexpr UINT64 slice_bytes = 256;
  constexpr UINT vb_slices = 900;
  constexpr UINT vb_extra_slices = 6;
  auto vb_upload =
      buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, (vb_slices + vb_extra_slices) * slice_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto vb_ring = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, vb_slices * slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  auto vb_fresh = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  auto vb_waw = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  CHECK(vb_upload && vb_ring && vb_fresh && vb_waw ? S_OK : E_FAIL);

  // adjacent 64 KiB placed buffers so an unclamped root CBV near the end of cb_placed spills into neighbor_placed,
  // plus a pool of 256-byte committed buffers (< 64 KiB) to find an adjacent pair within 64 KiB of each other
  D3D12_HEAP_DESC cb_heap_desc{128 * 1024, properties, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
                               D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
  ComPtr<ID3D12Heap> cb_heap;
  CHECK(device->CreateHeap(&cb_heap_desc, IID_PPV_ARGS(&cb_heap)));
  D3D12_RESOURCE_DESC cb_placed_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
  ComPtr<ID3D12Resource> cb_placed, neighbor_placed;
  CHECK(device->CreatePlacedResource(cb_heap.Get(), 0, &cb_placed_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                     IID_PPV_ARGS(&cb_placed)));
  CHECK(device->CreatePlacedResource(cb_heap.Get(), 65536, &cb_placed_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                     IID_PPV_ARGS(&neighbor_placed)));
  constexpr UINT small_pool_count = 32;
  ComPtr<ID3D12Resource> small_pool[small_pool_count];
  std::vector<ID3D12Resource *> small_sorted;
  small_sorted.reserve(small_pool_count);
  for (UINT i = 0; i < small_pool_count; i++) {
    small_pool[i] = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
    CHECK(small_pool[i] ? S_OK : E_FAIL);
    small_sorted.push_back(small_pool[i].Get());
  }
  std::sort(small_sorted.begin(), small_sorted.end(), [](ID3D12Resource *a, ID3D12Resource *b) {
    return a->GetGPUVirtualAddress() < b->GetGPUVirtualAddress();
  });
  ID3D12Resource *cb_small = small_sorted[0], *neighbor_small = small_sorted[1];
  UINT64 best_small_gap = UINT64_MAX;
  for (UINT i = 0; i + 1 < small_pool_count; i++) {
    UINT64 a_va = small_sorted[i]->GetGPUVirtualAddress();
    UINT64 b_va = small_sorted[i + 1]->GetGPUVirtualAddress();
    if (b_va > a_va && b_va - a_va < best_small_gap) {
      best_small_gap = b_va - a_va;
      cb_small = small_sorted[i];
      neighbor_small = small_sorted[i + 1];
    }
  }
  if (best_small_gap >= 65536)
    printf("note: no 256-byte buffer pair within 64 KiB (closest gap %llu); placed pair covers <64 KiB CBV clamp\n",
           (unsigned long long)best_small_gap);
  auto cb_upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 6 * slice_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  CHECK(cb_upload ? S_OK : E_FAIL);

  ComPtr<ID3D12DescriptorHeap> cbv_srv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC cbv_srv_heap_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  CHECK(device->CreateDescriptorHeap(&cbv_srv_heap_desc, IID_PPV_ARGS(&cbv_srv_heap)));
  const UINT cbv_srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto table_cpu = [&](UINT slot) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{cbv_srv_heap->GetCPUDescriptorHandleForHeapStart().ptr + slot * cbv_srv_step};
  };
  auto table_gpu = [&](UINT slot) {
    return D3D12_GPU_DESCRIPTOR_HANDLE{cbv_srv_heap->GetGPUDescriptorHandleForHeapStart().ptr + slot * cbv_srv_step};
  };
  auto table_upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 4 * slice_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto cb_table_buf = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  auto srv_table_buf = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  auto other_cb_buf = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  auto pure_vb_v11 = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  auto pure_vb_v10 = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  CHECK(table_upload && cb_table_buf && srv_table_buf && other_cb_buf && pure_vb_v11 && pure_vb_v10 ? S_OK : E_FAIL);
  {
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv_desc{cb_table_buf->GetGPUVirtualAddress(), UINT(slice_bytes)};
    device->CreateConstantBufferView(&cbv_desc, table_cpu(0));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = DXGI_FORMAT_UNKNOWN;
    srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_desc.Buffer = {0, 1, sizeof(UINT), D3D12_BUFFER_SRV_FLAG_NONE};
    device->CreateShaderResourceView(srv_table_buf.Get(), &srv_desc, table_cpu(1));
  }
  bool cb_table_ready = false, pure_v11_ready = false, pure_v10_ready = false, other_cb_ready = false;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 image_bytes;
  device->GetCopyableFootprints(&color_desc, 0, 1, 0, &footprint, nullptr, nullptr, &image_bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, std::max(image_bytes, bytes), D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(readback ? S_OK : E_FAIL);

  auto constants = [&](ID3D12GraphicsCommandList *list, bool graphics, UINT value, UINT iterations) {
    UINT values[] = {value, iterations, 0};
    if (graphics)
      list->SetGraphicsRoot32BitConstants(0, UINT(std::size(values)), values, 0);
    else
      list->SetComputeRoot32BitConstants(0, UINT(std::size(values)), values, 0);
  };
  auto draw = [&](ID3D12GraphicsCommandList *list, ID3D12PipelineState *pipeline, UINT value, UINT iterations,
                  ID3D12Resource *uav_buf = nullptr, ID3D12Resource *srv_buf = nullptr,
                  D3D12_RECT scissor = {0, 0, LONG(size), LONG(size)}) {
    list->SetPipelineState(pipeline);
    list->SetGraphicsRootUnorderedAccessView(1, (uav_buf ? uav_buf : written.Get())->GetGPUVirtualAddress());
    if (srv_buf)
      list->SetGraphicsRootShaderResourceView(3, srv_buf->GetGPUVirtualAddress());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constants(list, true, value, iterations);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto draw_vb = [&](ID3D12GraphicsCommandList *list, D3D12_GPU_VIRTUAL_ADDRESS vb_va, UINT iterations,
                     D3D12_RECT scissor) {
    list->SetPipelineState(reading_vb.Get());
    D3D12_VERTEX_BUFFER_VIEW view{vb_va, UINT(slice_bytes), sizeof(UINT)};
    list->IASetVertexBuffers(0, 1, &view);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constants(list, true, 0, iterations);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto draw_cbv = [&](ID3D12GraphicsCommandList *list, D3D12_GPU_VIRTUAL_ADDRESS cb_va, UINT iterations,
                      D3D12_RECT scissor) {
    list->SetPipelineState(reading_cbv.Get());
    list->SetGraphicsRootConstantBufferView(4, cb_va);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constants(list, true, 0, iterations);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto draw_table_cbv = [&](ID3D12GraphicsCommandList *list, ID3D12RootSignature *rs, ID3D12PipelineState *pso,
                            UINT cbv_slot, UINT iterations, D3D12_RECT scissor) {
    ID3D12DescriptorHeap *heaps[] = {cbv_srv_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(rs);
    list->SetPipelineState(pso);
    list->SetGraphicsRootDescriptorTable(1, table_gpu(cbv_slot));
    list->SetGraphicsRootDescriptorTable(2, table_gpu(1));
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constants(list, true, 0, iterations);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto draw_table_vb = [&](ID3D12GraphicsCommandList *list, ID3D12RootSignature *rs, ID3D12PipelineState *pso,
                           UINT cbv_slot, D3D12_GPU_VIRTUAL_ADDRESS vb_va, UINT iterations, D3D12_RECT scissor) {
    ID3D12DescriptorHeap *heaps[] = {cbv_srv_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(rs);
    list->SetPipelineState(pso);
    list->SetGraphicsRootDescriptorTable(1, table_gpu(cbv_slot));
    list->SetGraphicsRootDescriptorTable(2, table_gpu(1));
    D3D12_VERTEX_BUFFER_VIEW view{vb_va, UINT(slice_bytes), sizeof(UINT)};
    list->IASetVertexBuffers(0, 1, &view);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constants(list, true, 0, iterations);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto fill_buffer = [&](ID3D12GraphicsCommandList *list, ID3D12Resource *dst, UINT value, UINT iterations) {
    list->SetPipelineState(filling.Get());
    list->SetComputeRootUnorderedAccessView(1, dst->GetGPUVirtualAddress());
    constants(list, false, value, iterations);
    list->Dispatch(elements / group, 1, 1);
  };
  auto copy_written = [&](ID3D12GraphicsCommandList *list) {
    list->SetPipelineState(copying.Get());
    list->SetComputeRootUnorderedAccessView(1, written->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(2, read->GetGPUVirtualAddress());
    list->Dispatch(elements / group, 1, 1);
  };
  const char *trace_case = (argc > 2 && !strncmp(argv[2], "trace-", 6)) ? argv[2] + 6 : nullptr;
  UINT first_case = 0, last_case = Cases, case_repeats = repeats;
  if (trace_case) {
    case_repeats = 1;
    if (!strcmp(trace_case, "coalesce"))
      first_case = MidPassUploadCoalesce, last_case = MidPassUploadCoalesce + 1;
    else if (!strcmp(trace_case, "coalesce-conflict"))
      first_case = MidPassUploadCoalesceConflict, last_case = MidPassUploadCoalesceConflict + 1;
    else if (!strcmp(trace_case, "root-cbv"))
      first_case = MidPassUploadRootCBV, last_case = MidPassUploadRootCBV + 1;
    else if (!strcmp(trace_case, "root-cbv-conflict"))
      first_case = MidPassUploadRootCBVConflict, last_case = MidPassUploadRootCBVConflict + 1;
    else if (!strcmp(trace_case, "v11-static-table"))
      first_case = TrailingUploadV11StaticTable, last_case = TrailingUploadV11StaticTable + 1;
    else if (!strcmp(trace_case, "v10-table"))
      first_case = TrailingUploadV10Table, last_case = TrailingUploadV10Table + 1;
    else if (!strcmp(trace_case, "v10-late-cbv"))
      first_case = TrailingUploadV10LateCBV, last_case = TrailingUploadV10LateCBV + 1;
    else if (!strcmp(trace_case, "v10-reexecute"))
      first_case = TrailingUploadV10Reexecute, last_case = TrailingUploadV10Reexecute + 1;
    else {
      expect(false, "unknown trace case: %s", trace_case);
      return verdict();
    }
  }
  const UINT slow = 1, quick = 2;
  for (UINT c = first_case; c < last_case; c++) {
    step("%s", names[c]);
    for (UINT r = 0; r < case_repeats; r++) {
      // a value of each repeat's own, which what an earlier one left cannot match
      const UINT value = 2048 * (c * repeats + r) + 16;
      ComPtr<ID3D12Resource> late_cbv_buf, reexec_buf;
      if (c == CallsDispatchThenDraw || c == CallsReadThenWrite) {
        CHECK(begin(2));
        auto setup = lists[2].Get();
        fill_buffer(setup, shared_buf.Get(), c == CallsReadThenWrite ? value : 0, 0);
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c == MidPassUpload) {
        UINT *mapped_up;
        CHECK(upload_src->Map(0, nullptr, (void **)&mapped_up));
        std::fill_n(mapped_up, elements, value);
        std::fill_n(mapped_up + elements, elements, value + 7);
        upload_src->Unmap(0, nullptr);
        CHECK(begin(2));
        auto setup = lists[2].Get();
        setup->CopyBufferRegion(upload_dst.Get(), 0, upload_src.Get(), 0, bytes);
        transition(setup, upload_dst.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c == MidPassUploadCoalesce || c == MidPassUploadCoalesceConflict) {
        BYTE *mapped_up;
        CHECK(vb_upload->Map(0, nullptr, (void **)&mapped_up));
        memset(mapped_up, 0, (vb_slices + vb_extra_slices) * slice_bytes);
        auto write_slice = [&](UINT idx, UINT v) {
          UINT verts[3] = {v, v, v};
          memcpy(mapped_up + idx * slice_bytes, verts, sizeof(verts));
        };
        for (UINT s = 0; s < vb_slices; s++)
          write_slice(s, value + s);
        write_slice(vb_slices + 0, value + 1000); // untouched gap slice 321
        write_slice(vb_slices + 1, value + 1001); // vb_fresh
        write_slice(vb_slices + 2, value + 1002); // WAR overwrite of bridged slice 100
        write_slice(vb_slices + 3, value + 1003); // WAR overwrite of >256th disjoint slice 836
        write_slice(vb_slices + 4, value + 1004); // WAW first copy to vb_waw
        write_slice(vb_slices + 5, value + 1005); // WAW second copy to vb_waw
        vb_upload->Unmap(0, nullptr);
        CHECK(begin(2));
        auto setup = lists[2].Get();
        setup->CopyBufferRegion(vb_ring.Get(), 0, vb_upload.Get(), 0, vb_slices * slice_bytes);
        transition(setup, vb_ring.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c == MidPassUploadRootCBV || c == MidPassUploadRootCBVConflict) {
        BYTE *mapped_up;
        CHECK(cb_upload->Map(0, nullptr, (void **)&mapped_up));
        memset(mapped_up, 0, 6 * slice_bytes);
        for (UINT i = 0; i < 6; i++) {
          UINT v = value + 1 + i;
          memcpy(mapped_up + i * slice_bytes, &v, sizeof(v));
        }
        cb_upload->Unmap(0, nullptr);
        CHECK(begin(2));
        auto setup = lists[2].Get();
        setup->CopyBufferRegion(cb_placed.Get(), 65536 - slice_bytes, cb_upload.Get(), 0 * slice_bytes, slice_bytes);
        transition(setup, cb_placed.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        setup->CopyBufferRegion(cb_small, 0, cb_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(setup, cb_small, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c >= TrailingUploadV11StaticTable) {
        BYTE *mapped_up;
        CHECK(table_upload->Map(0, nullptr, (void **)&mapped_up));
        memset(mapped_up, 0, 4 * slice_bytes);
        auto write_table_slice = [&](UINT idx, UINT v) {
          UINT verts[3] = {v, v, v};
          memcpy(mapped_up + idx * slice_bytes, verts, sizeof(verts));
        };
        write_table_slice(0, value + 1);
        write_table_slice(1, value + 2);
        write_table_slice(2, value + 20);
        write_table_slice(3, value + 99);
        table_upload->Unmap(0, nullptr);

        CHECK(begin(2));
        auto setup = lists[2].Get();
        if (c == TrailingUploadV11StaticTable || c == TrailingUploadV10Table) {
          if (cb_table_ready)
            transition(setup, cb_table_buf.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(cb_table_buf.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, cb_table_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          cb_table_ready = true;
          auto &target_vb = c == TrailingUploadV11StaticTable ? pure_vb_v11 : pure_vb_v10;
          bool &target_ready = c == TrailingUploadV11StaticTable ? pure_v11_ready : pure_v10_ready;
          if (target_ready)
            transition(setup, target_vb.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(target_vb.Get(), 0, table_upload.Get(), 1 * slice_bytes, slice_bytes);
          transition(setup, target_vb.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          target_ready = true;
        } else if (c == TrailingUploadV10LateCBV) {
          // fresh committed buffer with zero prior CBV/SRV creation at command-list record time
          late_cbv_buf = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
          CHECK(late_cbv_buf ? S_OK : E_FAIL);
          setup->CopyBufferRegion(late_cbv_buf.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, late_cbv_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          device->CreateConstantBufferView(nullptr, table_cpu(2));
        } else if (c == TrailingUploadV10Reexecute) {
          reexec_buf = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
          CHECK(reexec_buf ? S_OK : E_FAIL);
          if (other_cb_ready)
            transition(setup, other_cb_buf.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(other_cb_buf.Get(), 0, table_upload.Get(), 1 * slice_bytes, slice_bytes);
          transition(setup, other_cb_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          other_cb_ready = true;
          setup->CopyBufferRegion(reexec_buf.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, reexec_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          D3D12_CONSTANT_BUFFER_VIEW_DESC other_cbv{other_cb_buf->GetGPUVirtualAddress(), UINT(slice_bytes)};
          device->CreateConstantBufferView(&other_cbv, table_cpu(3));
        }
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      }
      CHECK(begin(0));
      CHECK(begin(1));
      auto first = lists[0].Get(), second = lists[1].Get();
      D3D12_RESOURCE_BARRIER uav{D3D12_RESOURCE_BARRIER_TYPE_UAV};
      if (c == Draw) {
        const float zero[4] = {};
        first->ClearRenderTargetView(rtv, zero, 0, nullptr);
        draw(first, drawing.Get(), slow, work);
        draw(second, drawing.Get(), quick, 0);
      } else if (c == CallsDispatchThenDraw) {
        // call 1 dispatches to shared_buf then draws to color with no barrier (independent render pass); call 2 draws
        // to color reading shared_buf, which must wait for call 1's dispatch
        fill_buffer(first, shared_buf.Get(), value, work);
        draw(first, drawing.Get(), slow, 0);
        draw(second, reading.Get(), 0, 0, nullptr, shared_buf.Get());
      } else if (c == CallsReadThenWrite) {
        // call 1 slowly reads shared_buf; call 2 writes shared_buf through a UAV on the same target (masked off), so
        // call 2 must wait for call 1's reads instead of joining its render encoder
        draw(first, reading.Get(), 0, work, nullptr, shared_buf.Get());
        draw(second, writing_masked.Get(), value + 7, 0, shared_buf.Get());
      } else if (c == MidPassUpload) {
        // draw 1 slowly reads upload_dst on the left half; fresh_dst is an un-barriered safe mid-pass upload, while
        // upload_dst is overwritten mid-pass and must not hoist ahead of draw 1
        draw(first, reading.Get(), 0, work, nullptr, upload_dst.Get(), {0, 0, LONG(size / 2), LONG(size)});
        first->CopyBufferRegion(fresh_dst.Get(), 0, upload_src.Get(), bytes, bytes);
        transition(first, fresh_dst.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        transition(first, upload_dst.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(upload_dst.Get(), 0, upload_src.Get(), bytes, bytes);
        transition(first, upload_dst.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        draw(first, reading.Get(), 0, 0, nullptr, upload_dst.Get(), {LONG(size / 2), 0, LONG(size), LONG(size / 2)});
        draw(first, reading.Get(), 0, 0, nullptr, fresh_dst.Get(),
             {LONG(size / 2), LONG(size / 2), LONG(size), LONG(size)});
        transition(first, upload_dst.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        transition(first, fresh_dst.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
      } else if (c == MidPassUploadCoalesce) {
        // bridge 160 even + 159 odd out-of-order slices into one interval, then draw 260 disjoint even slices (>256
        // distinct ranges); mid-pass copies into untouched gap slice 321 and vb_fresh must hoist without splitting
        UINT64 vb_base = vb_ring->GetGPUVirtualAddress();
        D3D12_RECT dot{0, 0, 1, 1};
        for (UINT i = 0; i < 160; i++)
          draw_vb(first, vb_base + (2 * i) * slice_bytes, 0, dot);
        for (UINT i = 159; i-- > 0;)
          draw_vb(first, vb_base + (2 * i + 1) * slice_bytes, 0, dot);
        for (UINT i = 0; i < 260; i++)
          draw_vb(first, vb_base + (320 + 2 * i) * slice_bytes, 0, dot);
        transition(first, vb_ring.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(vb_ring.Get(), 321 * slice_bytes, vb_upload.Get(), (vb_slices + 0) * slice_bytes, slice_bytes);
        first->CopyBufferRegion(vb_fresh.Get(), 0, vb_upload.Get(), (vb_slices + 1) * slice_bytes, slice_bytes);
        transition(first, vb_ring.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(first, vb_fresh.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_vb(first, vb_base + 321 * slice_bytes, 0, {0, 0, LONG(size / 2), LONG(size)});
        draw_vb(first, vb_fresh->GetGPUVirtualAddress(), 0, {LONG(size / 2), 0, LONG(size), LONG(size)});
        transition(first, vb_ring.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON);
        transition(first, vb_fresh.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON);
      } else if (c == MidPassUploadCoalesceConflict) {
        // list 1: bridge 160 even + 159 odd slices, slow-draw bridged slice 100, overwrite slice 100 (WAR must refuse
        // hoisting), then issue two overlapping copies to vb_waw (WAW must refuse hoisting)
        UINT64 vb_base = vb_ring->GetGPUVirtualAddress();
        D3D12_RECT dot_top{0, 0, 1, 1};
        for (UINT i = 0; i < 160; i++)
          draw_vb(first, vb_base + (2 * i) * slice_bytes, 0, dot_top);
        for (UINT i = 159; i-- > 0;)
          draw_vb(first, vb_base + (2 * i + 1) * slice_bytes, 0, dot_top);
        draw_vb(first, vb_base + 100 * slice_bytes, work, {0, 0, LONG(size / 2), LONG(size / 2)});
        transition(first, vb_ring.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(vb_ring.Get(), 100 * slice_bytes, vb_upload.Get(), (vb_slices + 2) * slice_bytes, slice_bytes);
        transition(first, vb_ring.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_vb(first, vb_base + 100 * slice_bytes, 0, {LONG(size / 2), 0, LONG(size), LONG(size / 4)});
        first->CopyBufferRegion(vb_waw.Get(), 0, vb_upload.Get(), (vb_slices + 4) * slice_bytes, slice_bytes);
        first->CopyBufferRegion(vb_waw.Get(), 0, vb_upload.Get(), (vb_slices + 5) * slice_bytes, slice_bytes);
        transition(first, vb_waw.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_vb(first, vb_waw->GetGPUVirtualAddress(), 0, {LONG(size / 2), LONG(size / 2), LONG(size), LONG(size)});
        transition(first, vb_waw.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON);

        // list 2: draw 260 disjoint even slices (>256 ranges), slow-draw slice 836, overwrite slice 836 (WAR must
        // refuse hoisting)
        D3D12_RECT dot_bot{0, LONG(size / 2), 1, LONG(size / 2) + 1};
        for (UINT i = 0; i < 260; i++)
          draw_vb(second, vb_base + (320 + 2 * i) * slice_bytes, 0, dot_bot);
        draw_vb(second, vb_base + 836 * slice_bytes, work, {0, LONG(size / 2), LONG(size / 2), LONG(size)});
        transition(second, vb_ring.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
        second->CopyBufferRegion(vb_ring.Get(), 836 * slice_bytes, vb_upload.Get(), (vb_slices + 3) * slice_bytes, slice_bytes);
        transition(second, vb_ring.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_vb(second, vb_base + 836 * slice_bytes, 0, {LONG(size / 2), LONG(size / 4), LONG(size), LONG(size / 2)});
        transition(second, vb_ring.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON);
      } else if (c == MidPassUploadRootCBV) {
        // root CBVs at the end of cb_placed and in 256-byte cb_small (< 64 KiB) must clamp to their allocation ends so
        // mid-pass copies into neighbor_placed and neighbor_small hoist without splitting the render pass
        UINT64 placed_va = cb_placed->GetGPUVirtualAddress() + 65536 - slice_bytes;
        draw_cbv(first, placed_va, 0, {0, 0, LONG(size / 2), LONG(size / 2)});
        draw_cbv(first, cb_small->GetGPUVirtualAddress(), 0, {0, LONG(size / 2), LONG(size / 2), LONG(size)});
        first->CopyBufferRegion(neighbor_placed.Get(), 0, cb_upload.Get(), 2 * slice_bytes, slice_bytes);
        first->CopyBufferRegion(neighbor_small, 0, cb_upload.Get(), 5 * slice_bytes, slice_bytes);
        transition(first, neighbor_placed.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(first, neighbor_small, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_cbv(first, neighbor_placed->GetGPUVirtualAddress(), 0, {LONG(size / 2), 0, LONG(size), LONG(size / 2)});
        draw_cbv(first, neighbor_small->GetGPUVirtualAddress(), 0,
                 {LONG(size / 2), LONG(size / 2), LONG(size), LONG(size)});
        transition(first, neighbor_placed.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COMMON);
        transition(first, neighbor_small, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON);
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON);
        transition(first, cb_small, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON);
      } else if (c == MidPassUploadRootCBVConflict) {
        // overlapping copies into the same root CBV buffers must still refuse hoisting (preventing WAR corruption)
        UINT64 placed_va = cb_placed->GetGPUVirtualAddress() + 65536 - slice_bytes;
        draw_cbv(first, placed_va, work, {0, 0, LONG(size / 2), LONG(size / 2)});
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(cb_placed.Get(), 65536 - slice_bytes, cb_upload.Get(), 1 * slice_bytes, slice_bytes);
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_cbv(first, placed_va, 0, {LONG(size / 2), 0, LONG(size), LONG(size / 2)});
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON);

        draw_cbv(second, cb_small->GetGPUVirtualAddress(), work, {0, LONG(size / 2), LONG(size / 2), LONG(size)});
        transition(second, cb_small, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
        second->CopyBufferRegion(cb_small, 0, cb_upload.Get(), 4 * slice_bytes, slice_bytes);
        transition(second, cb_small, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_cbv(second, cb_small->GetGPUVirtualAddress(), 0, {LONG(size / 2), LONG(size / 2), LONG(size), LONG(size)});
        transition(second, cb_small, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON);
      } else if (c == TrailingUploadV11StaticTable || c == TrailingUploadV10Table) {
        // draw with CBV+SRV descriptor tables, then upload a pure VB (never had CBV or SRV) at the tail of list 1;
        // list 2 reads that VB and continues list 1's render pass in one pass
        ID3D12RootSignature *rs =
            c == TrailingUploadV11StaticTable ? roots_table_v11.Get() : roots_table_v10.Get();
        ID3D12PipelineState *cbv_pso =
            c == TrailingUploadV11StaticTable ? reading_cbv_table_v11.Get() : reading_cbv_table_v10.Get();
        ID3D12PipelineState *vb_pso =
            c == TrailingUploadV11StaticTable ? reading_vb_table_v11.Get() : reading_vb_table_v10.Get();
        ID3D12Resource *target_vb = c == TrailingUploadV11StaticTable ? pure_vb_v11.Get() : pure_vb_v10.Get();
        draw_table_cbv(first, rs, cbv_pso, 0, 0, {0, 0, LONG(size / 2), LONG(size)});
        transition(first, target_vb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(target_vb, 0, table_upload.Get(), 2 * slice_bytes, slice_bytes);
        transition(first, target_vb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_vb(second, rs, vb_pso, 0, target_vb->GetGPUVirtualAddress(), 0,
                      {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadV10LateCBV) {
        // v1.0 CBV table slot 2 is populated with late_cbv_buf only AFTER Close() and BEFORE ExecuteCommandLists();
        // deferred hoisting must decline so list 1's slow draw observes pre-copy data
        draw_table_cbv(first, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 2, work,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, late_cbv_buf.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(late_cbv_buf.Get(), 0, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(first, late_cbv_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_cbv(second, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 2, 0,
                       {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadV10Reexecute) {
        // recorded once while reexec_buf has never had a CBV; run 1 hoists, then slot 3 gets a CBV on reexec_buf and
        // run 2 re-executes the same closed lists without hoisting
        draw_table_cbv(first, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 3, work,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, reexec_buf.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(reexec_buf.Get(), 0, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(first, reexec_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_table_v10.Get(), 3, reexec_buf->GetGPUVirtualAddress(),
                      0, {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else {
        // a dispatch ignores the pixel waits of the draws before it: only an ordered pass waits for their pixels' UAV
        // writes. the barrier ends the draws' pass
        draw(first, writing.Get(), value, work);
        if (c == BarrierBefore)
          first->ResourceBarrier(1, &uav);
        if (c == BarrierAfter)
          second->ResourceBarrier(1, &uav);
        copy_written(second);
      }
      CHECK(first->Close());
      CHECK(second->Close());
      ID3D12CommandList *ran[] = {first, second};
      if (c == TrailingUploadV10LateCBV) {
        // create the CBV on late_cbv_buf after Close() and before ExecuteCommandLists()
        D3D12_CONSTANT_BUFFER_VIEW_DESC late_cbv{late_cbv_buf->GetGPUVirtualAddress(), UINT(slice_bytes)};
        device->CreateConstantBufferView(&late_cbv, table_cpu(2));
      }
      // the calls follow each other, the queue's thread given the second before the GPU ends the first
      if (c == Calls || c == CallsDispatchThenDraw || c == CallsReadThenWrite) {
        queue->ExecuteCommandLists(1, ran);
        CHECK(run(1, ran + 1));
      } else if (c == MidPassUpload || c == MidPassUploadCoalesce || c == MidPassUploadRootCBV) {
        CHECK(run(1, ran));
      } else if (c == MidPassUploadCoalesceConflict || c == MidPassUploadRootCBVConflict) {
        CHECK(run(1, ran));
        CHECK(run(1, ran + 1));
      } else if (c == TrailingUploadV10Reexecute) {
        // run 1: reexec_buf has never had a CBV -> deferred hoist succeeds
        CHECK(run(2, ran));
        // restore reexec_buf to pre-copy value and bind a CBV to it before re-executing the same closed lists
        CHECK(begin(2));
        auto reset_list = lists[2].Get();
        transition(reset_list, reexec_buf.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        reset_list->CopyBufferRegion(reexec_buf.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
        transition(reset_list, reexec_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        const float zero[4] = {};
        reset_list->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), reset_list));
        D3D12_CONSTANT_BUFFER_VIEW_DESC reexec_cbv{reexec_buf->GetGPUVirtualAddress(), UINT(slice_bytes)};
        device->CreateConstantBufferView(&reexec_cbv, table_cpu(3));
        // run 2: re-execute the exact same closed lists -> must decline hoisting and preserve pre-copy data
        CHECK(run(2, ran));
      } else {
        CHECK(run(2, ran));
      }
      CHECK(forget(readback.Get()));
      CHECK(begin(2));
      auto back = lists[2].Get();
      const bool reads_color = c == Draw || c == CallsDispatchThenDraw || c == CallsReadThenWrite || c >= MidPassUpload;
      if (reads_color) {
        transition(back, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{color.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = footprint;
        back->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(back, color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      } else {
        transition(back, read.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        back->CopyBufferRegion(readback.Get(), 0, read.Get(), 0, bytes);
        transition(back, read.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      CHECK(submit(device.Get(), queue.Get(), back));
      BYTE *mapped;
      CHECK(readback->Map(0, nullptr, (void **)&mapped));
      UINT wrong = 0, got_first = 0, want_first = 0;
      for (UINT e = 0; e < elements; e++) {
        UINT got, x = e % size, y = e / size;
        UINT want = value + 1;
        if (c == Draw)
          want = quick;
        else if (c == MidPassUpload)
          want = x >= size / 2 ? value + 8 : value + 1;
        else if (c == MidPassUploadCoalesce)
          want = x < size / 2 ? value + 1000 : value + 1001;
        else if (c == MidPassUploadCoalesceConflict)
          want = x < size / 2 ? (y < size / 2 ? value + 100 : value + 836)
                              : (y < size / 4 ? value + 1002 : (y < size / 2 ? value + 1003 : value + 1005));
        else if (c == MidPassUploadRootCBV)
          want = x < size / 2 ? (y < size / 2 ? value + 1 : value + 4) : (y < size / 2 ? value + 3 : value + 6);
        else if (c == MidPassUploadRootCBVConflict)
          want = x < size / 2 ? (y < size / 2 ? value + 1 : value + 4) : (y < size / 2 ? value + 2 : value + 5);
        else if (c == TrailingUploadV11StaticTable || c == TrailingUploadV10Table)
          want = x < size / 2 ? value + 1 : value + 20;
        else if (c == TrailingUploadV10LateCBV || c == TrailingUploadV10Reexecute)
          want = x < size / 2 ? value + 1 : value + 99;
        auto offset = reads_color ? y * footprint.Footprint.RowPitch + x * sizeof(UINT) : e * sizeof(UINT);
        memcpy(&got, mapped + offset, sizeof(UINT));
        if (got != want && !wrong++)
          got_first = got, want_first = want;
      }
      readback->Unmap(0, nullptr);
      expect(!wrong, "repeat %u: %u of %u wrong, the first %u, want %u", r, wrong, elements, got_first, want_first);
    }
  }

  // verify pass-count hoisting behavior on Mullion via MULLION_TRACE_PASS=heavy when upload hoisting is enabled
  HMODULE winemetal = GetModuleHandleA("winemetal.dll");
  bool on_mullion = winemetal && GetProcAddress(winemetal, "WMTTraceWrite");
  if (!trace_case && on_mullion && env_string("MULLION_D3D12_ISOLATE").empty() &&
      env_string("MULLION_D3D12_HOIST_COPIES") != "0" && env_string("MULLION_D3D12_HOIST_BUFFER_UPLOADS") != "0") {
    step("pass trace setup");
    auto unix_name =
        (char *(__cdecl *)(const WCHAR *))GetProcAddress(GetModuleHandleA("kernel32.dll"), "wine_get_unix_file_name");
    char exe[MAX_PATH], temporary[MAX_PATH], directory[MAX_PATH];
    if (expect(unix_name && GetModuleFileNameA(nullptr, exe, sizeof(exe)) && GetTempPathA(sizeof(temporary), temporary) &&
                   temporary_directory(temporary, "hov", directory),
               "trace paths found")) {
      std::filesystem::path folder(directory);
      std::wstring wide = folder.wstring();
      char *unix_folder = unix_name(wide.c_str());
      if (expect(unix_folder != nullptr, "unix trace path found")) {
        auto prev_dir = env_string("MULLION_TRACE_DIR");
        auto prev_pass = env_string("MULLION_TRACE_PASS");
        SetEnvironmentVariableA("MULLION_TRACE_DIR", unix_folder);
        SetEnvironmentVariableA("MULLION_TRACE_PASS", "heavy");
        HeapFree(GetProcessHeap(), 0, unix_folder);

        struct TraceCheck {
          const char *arg;
          unsigned want_passes;
        };
        const TraceCheck checks[] = {
            {"trace-coalesce", 1},
            {"trace-coalesce-conflict", 5},
            {"trace-root-cbv", 1},
            {"trace-root-cbv-conflict", 4},
            {"trace-v11-static-table", 1},
            {"trace-v10-table", 1},
            {"trace-v10-late-cbv", 2},
            {"trace-v10-reexecute", 3},
        };
        for (const auto &tc : checks) {
          step("pass trace: %s", tc.arg);
          std::error_code rm_err;
          std::filesystem::remove(folder / "mullion.log", rm_err);
          std::filesystem::remove(folder / "mullion.prev.log", rm_err);
          std::string command = std::string("\"") + exe + "\" " + (argc > 1 ? argv[1] : "dxil") + " " + tc.arg;
          STARTUPINFOA startup{sizeof(startup)};
          PROCESS_INFORMATION process{};
          if (!expect(
                  CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process),
                  "child started"))
            continue;
          auto waited = WaitForSingleObject(process.hProcess, 120000);
          if (waited != WAIT_OBJECT_0)
            TerminateProcess(process.hProcess, 1), WaitForSingleObject(process.hProcess, 60000);
          DWORD status = 1;
          GetExitCodeProcess(process.hProcess, &status);
          CloseHandle(process.hThread);
          CloseHandle(process.hProcess);
          if (!expect(waited == WAIT_OBJECT_0 && status == 0, "child exit %lu, wait %lu", status, waited))
            continue;
          auto log = read_file(folder / "mullion.log");
          if (expect(log.rfind("Mullion trace ", 0) == 0, "mullion.log missing or lacks trace header")) {
            unsigned passes = count_lines(log, "[pass] ", ": render ");
            expect(passes == tc.want_passes, "%u render passes logged, want %u", passes, tc.want_passes);
          }
        }

        SetEnvironmentVariableA("MULLION_TRACE_DIR", prev_dir.empty() ? nullptr : prev_dir.c_str());
        SetEnvironmentVariableA("MULLION_TRACE_PASS", prev_pass.empty() ? nullptr : prev_pass.c_str());
      }
      std::error_code error;
      std::filesystem::remove_all(folder, error);
      expect(!error, "trace folder removed: %s", error.message().c_str());
    }
  }
  return verdict();
}
