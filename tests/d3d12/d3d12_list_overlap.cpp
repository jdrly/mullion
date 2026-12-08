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

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename Data> struct alignas(void *) PsoSubobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  Data data;
};

static constexpr UINT size = 512, group = 64, repeats = 4;
// so many iterations a pixel or thread that work after the slow one which did not wait for it would run first
static constexpr UINT work = 1u << 15;
static const char hlsl[] = R"hlsl(
cbuffer Parameters : register(b0) { uint value; uint work; uint mask; uint depth_bits; };
cbuffer Extra : register(b1) { uint cb_val; };
RWStructuredBuffer<uint> written : register(u0);
RWStructuredBuffer<uint> read : register(u1);
StructuredBuffer<uint> source : register(t0);
Texture2D<uint> source_tex : register(t1);
struct VsOut { float4 pos : SV_Position; nointerpolation uint val : VALUE; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
float4 vs_depth(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, asfloat(depth_bits), 1);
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
uint ps_srv(float4 position : SV_Position) : SV_Target {
  uint v = slow(uint(position.x) ^ uint(position.y)) - value;
  return source[0] + (v & mask);
}
uint ps_tex(float4 position : SV_Position) : SV_Target {
  uint v = slow(uint(position.x) ^ uint(position.y)) - value;
  return source_tex.Load(int3(int2(position.xy), 0)) + 1 + (v & mask);
}
[numthreads(GROUP, 1, 1)] void copy(uint3 tid : SV_DispatchThreadID) {
  read[tid.x] = written[tid.x] + 1;
}
[numthreads(GROUP, 1, 1)] void fill(uint3 tid : SV_DispatchThreadID) {
  written[tid.x] = slow(tid.x);
}
)hlsl";

static const char hlsl_wide_cbv[] = R"hlsl(
cbuffer Parameters : register(b0) { uint value; uint work; uint mask; uint depth_bits; };
cbuffer ExtraWide : register(b1) { uint4 cb_pad[16]; uint cb_val_wide; };
uint ps_cbv_wide(float4 position : SV_Position) : SV_Target {
  uint v = uint(position.x) ^ uint(position.y);
  [loop] for (uint i = 0; i < work; i++)
    v = v * 1664525u + 1013904223u;
  return cb_val_wide + (v & mask);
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
  DsvToggleDsvFirst,
  DsvToggleNoDsvFirst,
  DsvPromotionFailClosed,
  DsvSwitchDepthBounds,
  ArraySliceOverlap,
  TrailingUploadPlacedGranule,
  TrailingUploadPlacedAliasConflict,
  TrailingUploadExactTableCBV,
  TrailingUploadExactTableLateOverlap,
  TrailingUploadExactTableReexecute,
  TrailingUploadExactTableV11Static,
  TrailingUploadExactTableV11Conflict,
  TrailingUploadExactTableSRV,
  TrailingUploadExactTableSRVLateOverlap,
  TrailingUploadPerCopySplit,
  CrossListRestStateAndHoist,
  CrossListHoistConflict,
  CrossListBarrierReadAfterWrite,
  CrossListHoistReexecute,
  RootCbvReflectionClampSlab,
  RootCbvReflectionClampConflict,
  InterleavedTableSlicesCoalesce,
  TrailingUploadNonStickySplit,
  CrossListImmediateHoistBridge,
  CrossListImmediateHoistConflict,
  CrossEclSingleListHoistMerge,
  CrossEclHoistConflict,
  CrossEclImplicitCommonAcquire,
  CrossEclHoistReexecute,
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
    "re-executing a closed list after creating a CBV on its deferred upload target (no hoist on second run)",
    "alternating DSV-on and DSV-off PSOs and OMSetRenderTargets DSV toggles (DSV first, single pass)",
    "alternating DSV-off and DSV-on PSOs and OMSetRenderTargets DSV toggles (retroactive DSV promotion)",
    "retroactive DSV promotion fails closed when DSV dimensions are smaller than the open pass",
    "depth-bounds test recomputes samples after OMSetRenderTargets switches DSV",
    "distinct 2D texture array slices overlap independently while repeated slice draws preserve order",
    "trailing VB upload into disjoint placed-buffer 64 KiB granule hoists past v1.0 CBV+SRV tables",
    "trailing upload into aliased placed buffer at same 64 KiB granule refuses hoist",
    "trailing upload into disjoint slice of DEFAULT CBV slab hoists via exact v1.0 CBV table VA check",
    "late v1.0 CBV overlapping DEFAULT slab after Close refuses hoist via exact table VA check",
    "re-executing a closed list after overwriting v1.0 CBV table to overlap DEFAULT slab refuses hoist on run 2",
    "trailing upload into disjoint slice of DEFAULT CBV slab hoists immediately past v1.1 static CBV table",
    "trailing upload overlapping bound v1.1 static CBV table slice refuses record-time exact hoist",
    "trailing upload into disjoint slice of DEFAULT SRV slab hoists via exact v1.0 SRV table VA check",
    "late v1.0 SRV overlapping DEFAULT slab after Close refuses hoist via exact table VA check",
    "refused trailing copy seals earlier deferred-hoist copy without cancelling it or skipping tail blit",
    "three lists with target rest-state round-trips and placed hoisted uploads merge into one render pass",
    "cross-list WAR conflict prevents list 2 trailing upload from hoisting ahead of list 1 render pass",
    "trailing RENDER_TARGET to PIXEL_SHADER_RESOURCE barrier orders cross-list SRV sampling on another target",
    "re-executing a merged 2-list chain after overwriting list 1 v1.0 CBV slot refuses cross-list hoist on run 2",
    "root-CBV reflection clamp hoists disjoint copy inside the same 64 KiB placed slab",
    "root-CBV reflection clamp refuses overlapping copy after switching to a wider CBV PSO without rebinding root CBV",
    "over 4096 interleaved CBV and SRV descriptor-table allocations coalesce without turning opaque",
    "non-sticky per-copy split hoists independent copy after an earlier refused copy while blocking WAW on tail copy",
    "three lists with target rest-state round-trips and immediate hoisted uploads merge into one render pass",
    "cross-list WAR conflict prevents list 2 immediate hoisted upload from hoisting ahead of list 1 render pass",
    "three ExecuteCommandLists(1) + Signal + GetCompletedValue() submissions with hoisted uploads merge into one pass",
    "cross-ExecuteCommandLists(1) WAR conflict prevents list 2 upload from hoisting ahead of list 1 render pass",
    "cross-ExecuteCommandLists(1) implicit-decay COMMON acquires merge without trailing rest-state barriers",
    "re-executing two ExecuteCommandLists(1) lists after overwriting list 1 v1.0 CBV slot refuses hoist on run 2"};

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
  auto vs = compiler.compile(hlsl, "vs", "vs", defines), vs_depth = compiler.compile(hlsl, "vs_depth", "vs", defines),
       vs_vb = compiler.compile(hlsl, "vs_vb", "vs", defines), ps = compiler.compile(hlsl, "ps", "ps", defines),
       write = compiler.compile(hlsl, "write", "ps", defines),
       read_srv = compiler.compile(hlsl, "read_srv", "ps", defines), ps_vb = compiler.compile(hlsl, "ps_vb", "ps", defines),
       ps_cbv = compiler.compile(hlsl, "ps_cbv", "ps", defines), ps_srv = compiler.compile(hlsl, "ps_srv", "ps", defines),
       ps_tex = compiler.compile(hlsl, "ps_tex", "ps", defines), copy = compiler.compile(hlsl, "copy", "cs", defines),
       fill = compiler.compile(hlsl, "fill", "cs", defines),
       ps_cbv_wide = compiler.compile(hlsl_wide_cbv, "ps_cbv_wide", "ps", defines);
  if (!expect(!vs.empty() && !vs_depth.empty() && !vs_vb.empty() && !ps.empty() && !write.empty() && !read_srv.empty() &&
                  !ps_vb.empty() && !ps_cbv.empty() && !ps_srv.empty() && !ps_tex.empty() && !copy.empty() &&
                  !fill.empty() && !ps_cbv_wide.empty(),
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
  parameters[0].Constants.Num32BitValues = 4;
  parameters[2].Descriptor.ShaderRegister = 1;
  parameters[4].Descriptor.ShaderRegister = 1;
  auto roots = root_signature(
      device.Get(),
      {UINT(std::size(parameters)), parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  CHECK(roots ? S_OK : E_FAIL);
  ComPtr<ID3D12PipelineState> writing, writing_masked, reading, reading_vb, reading_cbv, reading_cbv_wide, copying,
      filling, drawing, drawing_depth, drawing_nodepth, drawing_depth_bounds;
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
  {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC dsv_desc = desc;
    dsv_desc.VS = bytecode(vs_depth);
    dsv_desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
    dsv_desc.DepthStencilState.DepthEnable = FALSE;
    dsv_desc.DepthStencilState.StencilEnable = FALSE;
    CHECK(device->CreateGraphicsPipelineState(&dsv_desc, IID_PPV_ARGS(&drawing_nodepth)));
    dsv_desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    dsv_desc.DepthStencilState.DepthEnable = TRUE;
    dsv_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    dsv_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    CHECK(device->CreateGraphicsPipelineState(&dsv_desc, IID_PPV_ARGS(&drawing_depth)));
  }
  {
    ComPtr<ID3D12Device2> device2;
    D3D12_FEATURE_DATA_D3D12_OPTIONS2 options2{};
    if (SUCCEEDED(device.As(&device2)) &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &options2, sizeof(options2))) &&
        options2.DepthBoundsTestSupported) {
      struct {
        PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> rs;
        PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
        PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
        PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
        PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1> depth;
        PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depth_format;
        PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
        PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
        PsoSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
      } stream{};
      stream.rs.data = roots.Get();
      stream.vs.data = bytecode(vs_depth);
      stream.ps.data = bytecode(ps);
      stream.blend.data.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      stream.depth.data.DepthEnable = TRUE;
      stream.depth.data.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
      stream.depth.data.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
      stream.depth.data.DepthBoundsTestEnable = TRUE;
      stream.depth_format.data = DXGI_FORMAT_D32_FLOAT;
      stream.targets.data.RTFormats[0] = DXGI_FORMAT_R32_UINT;
      stream.targets.data.NumRenderTargets = 1;
      stream.topology.data = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      stream.rasterizer.data = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
      stream.rasterizer.data.DepthClipEnable = TRUE;
      D3D12_PIPELINE_STATE_STREAM_DESC stream_desc{sizeof(stream), &stream};
      CHECK(device2->CreatePipelineState(&stream_desc, IID_PPV_ARGS(&drawing_depth_bounds)));
    }
  }
  desc.PS = bytecode(read_srv);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&reading)));
  desc.PS = bytecode(ps_cbv);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&reading_cbv)));
  desc.PS = bytecode(ps_cbv_wide);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&reading_cbv_wide)));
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
  table_params_v10[0].Constants = {0, 0, 4};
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
  table_params_v11[0].Constants = {0, 0, 4};
  table_params_v11[1].DescriptorTable = {1, &cbv_range_v11};
  table_params_v11[2].DescriptorTable = {1, &srv_range_v11};
  auto roots_table_v11 = root_signature1(
      device.Get(),
      {UINT(std::size(table_params_v11)), table_params_v11, 0, nullptr,
       D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  CHECK(roots_table_v10 && roots_table_v11 ? S_OK : E_FAIL);
  D3D12_DESCRIPTOR_RANGE tex_srv_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0};
  D3D12_ROOT_PARAMETER tex_srv_params[2] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
  };
  tex_srv_params[0].Constants = {0, 0, 4};
  tex_srv_params[1].DescriptorTable = {1, &tex_srv_range};
  auto roots_tex_srv = root_signature(
      device.Get(),
      {UINT(std::size(tex_srv_params)), tex_srv_params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  CHECK(roots_tex_srv ? S_OK : E_FAIL);
  ComPtr<ID3D12PipelineState> reading_cbv_table_v10, reading_vb_table_v10, reading_vb_depth_table_v10,
      reading_cbv_table_v11, reading_vb_table_v11, reading_vb_depth_table_v11, reading_srv_table_v10, reading_tex_srv;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC table_cbv_desc = desc;
  table_cbv_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  table_cbv_desc.PS = bytecode(ps_cbv);
  table_cbv_desc.pRootSignature = roots_table_v10.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_cbv_desc, IID_PPV_ARGS(&reading_cbv_table_v10)));
  table_cbv_desc.pRootSignature = roots_table_v11.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_cbv_desc, IID_PPV_ARGS(&reading_cbv_table_v11)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC table_srv_desc = table_cbv_desc;
  table_srv_desc.PS = bytecode(ps_srv);
  table_srv_desc.pRootSignature = roots_table_v10.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_srv_desc, IID_PPV_ARGS(&reading_srv_table_v10)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC tex_srv_pso_desc = table_cbv_desc;
  tex_srv_pso_desc.PS = bytecode(ps_tex);
  tex_srv_pso_desc.pRootSignature = roots_tex_srv.Get();
  CHECK(device->CreateGraphicsPipelineState(&tex_srv_pso_desc, IID_PPV_ARGS(&reading_tex_srv)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC table_vb_desc = vb_desc;
  table_vb_desc.pRootSignature = roots_table_v10.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_vb_desc, IID_PPV_ARGS(&reading_vb_table_v10)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC table_vb_depth_desc = table_vb_desc;
  table_vb_depth_desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  table_vb_depth_desc.DepthStencilState.DepthEnable = TRUE;
  table_vb_depth_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  table_vb_depth_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  CHECK(device->CreateGraphicsPipelineState(&table_vb_depth_desc, IID_PPV_ARGS(&reading_vb_depth_table_v10)));
  table_vb_desc.pRootSignature = roots_table_v11.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_vb_desc, IID_PPV_ARGS(&reading_vb_table_v11)));
  table_vb_depth_desc.pRootSignature = roots_table_v11.Get();
  CHECK(device->CreateGraphicsPipelineState(&table_vb_depth_desc, IID_PPV_ARGS(&reading_vb_depth_table_v11)));

  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  // list 0, list 1, setup/readback list 2, and list 3 (third list for 3-list chains)
  ComPtr<ID3D12CommandAllocator> allocators[4];
  ComPtr<ID3D12GraphicsCommandList> lists[4];
  for (UINT i = 0; i < 4; i++) {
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
  // submits each list in its own ExecuteCommandLists(1) + Signal + one-shot GetCompletedValue() poll
  auto run_one_by_one = [&](UINT count, ID3D12CommandList *const *ran) {
    HRESULT hr;
    for (UINT i = 0; i < count; i++) {
      queue->ExecuteCommandLists(1, ran + i);
      if (FAILED(hr = queue->Signal(fence.Get(), ++signaled)))
        return hr;
      (void)fence->GetCompletedValue();
    }
    if (FAILED(hr = fence->SetEventOnCompletion(signaled, nullptr)))
      return hr;
    if (fence->GetCompletedValue() < signaled)
      return E_FAIL;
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
      UINT constants[] = {i, bench_work, 0, 0};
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
  D3D12_RESOURCE_DESC color_simul_desc = color_desc;
  color_simul_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
  ComPtr<ID3D12Resource> color, color_alt, color_simul;
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &color_desc,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&color)));
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &color_desc,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&color_alt)));
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &color_simul_desc,
                                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&color_simul)));
  ComPtr<ID3D12DescriptorHeap> rtv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3};
  CHECK(device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtv_heap)));
  const UINT rtv_heap_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_alt{rtv.ptr + rtv_heap_step};
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_simul{rtv.ptr + 2 * rtv_heap_step};
  device->CreateRenderTargetView(color.Get(), nullptr, rtv);
  device->CreateRenderTargetView(color_alt.Get(), nullptr, rtv_alt);
  device->CreateRenderTargetView(color_simul.Get(), nullptr, rtv_simul);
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
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  CHECK(device->CreateDescriptorHeap(&cbv_srv_heap_desc, IID_PPV_ARGS(&cbv_srv_heap)));
  const UINT cbv_srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto table_cpu = [&](UINT slot) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{cbv_srv_heap->GetCPUDescriptorHandleForHeapStart().ptr + slot * cbv_srv_step};
  };
  auto table_gpu = [&](UINT slot) {
    return D3D12_GPU_DESCRIPTOR_HANDLE{cbv_srv_heap->GetGPUDescriptorHandleForHeapStart().ptr + slot * cbv_srv_step};
  };
  auto table_upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 7 * slice_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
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

  // placed 64 KiB buffers in one DEFAULT heap (two disjoint granules plus an alias at offset 0), a DEFAULT CBV slab
  // with kEverHadCBV set, an UPLOAD-heap CBV buffer, and a conflicting VB for per-copy deferred-hoist split testing
  D3D12_HEAP_DESC placed_granule_heap_desc{
      128 * 1024, properties, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
  ComPtr<ID3D12Heap> placed_granule_heap;
  CHECK(device->CreateHeap(&placed_granule_heap_desc, IID_PPV_ARGS(&placed_granule_heap)));
  ComPtr<ID3D12Resource> placed_cb_a, placed_alias_a, placed_vb_b;
  CHECK(device->CreatePlacedResource(placed_granule_heap.Get(), 0, &cb_placed_desc, D3D12_RESOURCE_STATE_COMMON,
                                     nullptr, IID_PPV_ARGS(&placed_cb_a)));
  CHECK(device->CreatePlacedResource(placed_granule_heap.Get(), 0, &cb_placed_desc, D3D12_RESOURCE_STATE_COMMON,
                                     nullptr, IID_PPV_ARGS(&placed_alias_a)));
  CHECK(device->CreatePlacedResource(placed_granule_heap.Get(), 65536, &cb_placed_desc, D3D12_RESOURCE_STATE_COMMON,
                                     nullptr, IID_PPV_ARGS(&placed_vb_b)));
  auto exact_cb_slab = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 2 * slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  auto exact_srv_slab = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 2 * slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  auto upload_cb_buf = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, slice_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto split_vb_conflict = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slice_bytes, D3D12_RESOURCE_STATE_COMMON);
  CHECK(exact_cb_slab && exact_srv_slab && upload_cb_buf && split_vb_conflict ? S_OK : E_FAIL);
  {
    D3D12_CONSTANT_BUFFER_VIEW_DESC placed_cbv_desc{placed_cb_a->GetGPUVirtualAddress(), UINT(slice_bytes)};
    device->CreateConstantBufferView(&placed_cbv_desc, table_cpu(4));
    D3D12_CONSTANT_BUFFER_VIEW_DESC slab0_cbv{exact_cb_slab->GetGPUVirtualAddress(), UINT(slice_bytes)};
    device->CreateConstantBufferView(&slab0_cbv, table_cpu(5));
    D3D12_CONSTANT_BUFFER_VIEW_DESC slab1_cbv{exact_cb_slab->GetGPUVirtualAddress() + slice_bytes, UINT(slice_bytes)};
    device->CreateConstantBufferView(&slab1_cbv, table_cpu(6));
    D3D12_CONSTANT_BUFFER_VIEW_DESC upload_cbv{upload_cb_buf->GetGPUVirtualAddress(), UINT(slice_bytes)};
    device->CreateConstantBufferView(&upload_cbv, table_cpu(7));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_slab0{};
    srv_slab0.Format = DXGI_FORMAT_UNKNOWN;
    srv_slab0.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv_slab0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_slab0.Buffer = {0, 1, sizeof(UINT), D3D12_BUFFER_SRV_FLAG_NONE};
    device->CreateShaderResourceView(exact_srv_slab.Get(), &srv_slab0, table_cpu(10));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_slab1 = srv_slab0;
    srv_slab1.Buffer.FirstElement = slice_bytes / sizeof(UINT);
    device->CreateShaderResourceView(exact_srv_slab.Get(), &srv_slab1, table_cpu(11));
    D3D12_SHADER_RESOURCE_VIEW_DESC color_srv{};
    color_srv.Format = DXGI_FORMAT_R32_UINT;
    color_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    color_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    color_srv.Texture2D = {0, 1, 0, 0.0f};
    device->CreateShaderResourceView(color.Get(), &color_srv, table_cpu(14));
  }
  // shader-visible ring heap with >4096 interleaved CBV/SRV descriptors for slice coalescing verification
  constexpr UINT ring_pairs = 2500;
  constexpr UINT ring_descriptors = ring_pairs * 2;
  ComPtr<ID3D12DescriptorHeap> ring_heap;
  D3D12_DESCRIPTOR_HEAP_DESC ring_heap_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ring_descriptors, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  CHECK(device->CreateDescriptorHeap(&ring_heap_desc, IID_PPV_ARGS(&ring_heap)));
  auto ring_cpu = [&](UINT slot) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{ring_heap->GetCPUDescriptorHandleForHeapStart().ptr + slot * cbv_srv_step};
  };
  auto ring_gpu = [&](UINT slot) {
    return D3D12_GPU_DESCRIPTOR_HANDLE{ring_heap->GetGPUDescriptorHandleForHeapStart().ptr + slot * cbv_srv_step};
  };
  {
    D3D12_CONSTANT_BUFFER_VIEW_DESC ring_cbv{exact_cb_slab->GetGPUVirtualAddress(), UINT(slice_bytes)};
    D3D12_SHADER_RESOURCE_VIEW_DESC ring_srv{};
    ring_srv.Format = DXGI_FORMAT_UNKNOWN;
    ring_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    ring_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    ring_srv.Buffer = {0, 1, sizeof(UINT), D3D12_BUFFER_SRV_FLAG_NONE};
    for (UINT i = 0; i < ring_pairs; i++) {
      device->CreateConstantBufferView(&ring_cbv, ring_cpu(2 * i));
      device->CreateShaderResourceView(exact_srv_slab.Get(), &ring_srv, ring_cpu(2 * i + 1));
    }
  }
  bool placed_cb_a_ready = false, placed_vb_b_ready = false, exact_slab_ready = false, exact_srv_ready = false,
       split_vb_ready = false;

  // six disjoint 64 KiB placed DEFAULT buffers (3 VBs + 3 upload destinations) for cross-list bridge + hoist tests
  D3D12_HEAP_DESC cross_heap_desc{
      6 * 65536, properties, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
  ComPtr<ID3D12Heap> cross_heap;
  CHECK(device->CreateHeap(&cross_heap_desc, IID_PPV_ARGS(&cross_heap)));
  ComPtr<ID3D12Resource> cross_vb[3], cross_dst[3];
  for (UINT i = 0; i < 3; i++) {
    CHECK(device->CreatePlacedResource(cross_heap.Get(), UINT64(i) * 65536, &cb_placed_desc,
                                       D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&cross_vb[i])));
    CHECK(device->CreatePlacedResource(cross_heap.Get(), UINT64(i + 3) * 65536, &cb_placed_desc,
                                       D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&cross_dst[i])));
  }
  bool cross_buffers_ready = false;

  // depth targets for DSV toggle coalescing and fail-closed promotion cases, plus a 6-slice 2D array for subresource
  // overlap verification
  D3D12_CLEAR_VALUE depth_clear{};
  depth_clear.Format = DXGI_FORMAT_D32_FLOAT;
  depth_clear.DepthStencil.Depth = 1.0f;
  depth_clear.DepthStencil.Stencil = 0;
  D3D12_RESOURCE_DESC depth_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, DXGI_FORMAT_D32_FLOAT,
                                 {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
  D3D12_RESOURCE_DESC small_depth_desc = depth_desc;
  small_depth_desc.Width = size / 2;
  small_depth_desc.Height = size / 2;
  ComPtr<ID3D12Resource> depth, depth_b, small_depth;
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &depth_desc,
                                        D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear, IID_PPV_ARGS(&depth)));
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &depth_desc,
                                        D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear, IID_PPV_ARGS(&depth_b)));
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &small_depth_desc,
                                        D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear, IID_PPV_ARGS(&small_depth)));
  ComPtr<ID3D12DescriptorHeap> dsv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 3};
  CHECK(device->CreateDescriptorHeap(&dsv_heap_desc, IID_PPV_ARGS(&dsv_heap)));
  const UINT dsv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
  D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle{dsv_heap->GetCPUDescriptorHandleForHeapStart().ptr};
  D3D12_CPU_DESCRIPTOR_HANDLE small_dsv_handle{dsv_heap->GetCPUDescriptorHandleForHeapStart().ptr + dsv_step};
  D3D12_CPU_DESCRIPTOR_HANDLE dsv_b_handle{dsv_heap->GetCPUDescriptorHandleForHeapStart().ptr + 2 * dsv_step};
  device->CreateDepthStencilView(depth.Get(), nullptr, dsv_handle);
  device->CreateDepthStencilView(small_depth.Get(), nullptr, small_dsv_handle);
  device->CreateDepthStencilView(depth_b.Get(), nullptr, dsv_b_handle);

  constexpr UINT array_slices = 6;
  D3D12_RESOURCE_DESC array_desc = color_desc;
  array_desc.DepthOrArraySize = array_slices;
  ComPtr<ID3D12Resource> array_tex;
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &array_desc,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&array_tex)));
  ComPtr<ID3D12DescriptorHeap> array_rtv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC array_rtv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, array_slices};
  CHECK(device->CreateDescriptorHeap(&array_rtv_heap_desc, IID_PPV_ARGS(&array_rtv_heap)));
  const UINT rtv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  D3D12_CPU_DESCRIPTOR_HANDLE array_rtvs[array_slices];
  for (UINT s = 0; s < array_slices; s++) {
    array_rtvs[s] = {array_rtv_heap->GetCPUDescriptorHandleForHeapStart().ptr + s * rtv_step};
    D3D12_RENDER_TARGET_VIEW_DESC slice_rtv{};
    slice_rtv.Format = DXGI_FORMAT_R32_UINT;
    slice_rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    slice_rtv.Texture2DArray.MipSlice = 0;
    slice_rtv.Texture2DArray.FirstArraySlice = s;
    slice_rtv.Texture2DArray.ArraySize = 1;
    device->CreateRenderTargetView(array_tex.Get(), &slice_rtv, array_rtvs[s]);
  }

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint, depth_footprint, small_depth_footprint;
  UINT64 image_bytes, depth_image_bytes, small_depth_image_bytes;
  device->GetCopyableFootprints(&color_desc, 0, 1, 0, &footprint, nullptr, nullptr, &image_bytes);
  device->GetCopyableFootprints(&depth_desc, 0, 1, 0, &depth_footprint, nullptr, nullptr, &depth_image_bytes);
  device->GetCopyableFootprints(&small_depth_desc, 0, 1, 0, &small_depth_footprint, nullptr, nullptr,
                                &small_depth_image_bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK,
                         std::max({image_bytes, depth_image_bytes, small_depth_image_bytes, bytes}),
                         D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(readback ? S_OK : E_FAIL);

  auto float_bits = [](float f) {
    UINT bits = 0;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
  };
  auto constants = [&](ID3D12GraphicsCommandList *list, bool graphics, UINT value, UINT iterations,
                       UINT depth_bits = 0) {
    UINT values[] = {value, iterations, 0, depth_bits};
    if (graphics)
      list->SetGraphicsRoot32BitConstants(0, UINT(std::size(values)), values, 0);
    else
      list->SetComputeRoot32BitConstants(0, UINT(std::size(values)), values, 0);
  };
  auto draw_depth = [&](ID3D12GraphicsCommandList *list, ID3D12PipelineState *pipeline,
                        const D3D12_CPU_DESCRIPTOR_HANDLE *bound_dsv, UINT value, float z, D3D12_RECT scissor,
                        float vp_size = float(size)) {
    list->SetPipelineState(pipeline);
    list->OMSetRenderTargets(1, &rtv, FALSE, bound_dsv);
    D3D12_VIEWPORT viewport{0, 0, vp_size, vp_size, 0, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constants(list, true, value, 0, float_bits(z));
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto draw_slice = [&](ID3D12GraphicsCommandList *list, UINT slice, UINT value, UINT iterations) {
    list->SetPipelineState(drawing.Get());
    list->OMSetRenderTargets(1, &array_rtvs[slice], FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constants(list, true, value, iterations);
    list->DrawInstanced(3, 1, 0, 0);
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
                           UINT cbv_slot, D3D12_GPU_VIRTUAL_ADDRESS vb_va, UINT iterations, D3D12_RECT scissor,
                           const D3D12_CPU_DESCRIPTOR_HANDLE *bound_dsv = nullptr,
                           const D3D12_CPU_DESCRIPTOR_HANDLE *bound_rtv = nullptr) {
    ID3D12DescriptorHeap *heaps[] = {cbv_srv_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(rs);
    list->SetPipelineState(pso);
    list->SetGraphicsRootDescriptorTable(1, table_gpu(cbv_slot));
    list->SetGraphicsRootDescriptorTable(2, table_gpu(1));
    D3D12_VERTEX_BUFFER_VIEW view{vb_va, UINT(slice_bytes), sizeof(UINT)};
    list->IASetVertexBuffers(0, 1, &view);
    list->OMSetRenderTargets(1, bound_rtv ? bound_rtv : &rtv, FALSE, bound_dsv);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constants(list, true, 0, iterations);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto draw_tex_srv = [&](ID3D12GraphicsCommandList *list, D3D12_CPU_DESCRIPTOR_HANDLE target_rtv, UINT srv_slot,
                          UINT iterations) {
    ID3D12DescriptorHeap *heaps[] = {cbv_srv_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(roots_tex_srv.Get());
    list->SetPipelineState(reading_tex_srv.Get());
    list->SetGraphicsRootDescriptorTable(1, table_gpu(srv_slot));
    list->OMSetRenderTargets(1, &target_rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constants(list, true, 0, iterations);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto draw_table_srv = [&](ID3D12GraphicsCommandList *list, UINT srv_slot, UINT iterations, D3D12_RECT scissor) {
    ID3D12DescriptorHeap *heaps[] = {cbv_srv_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(roots_table_v10.Get());
    list->SetPipelineState(reading_srv_table_v10.Get());
    list->SetGraphicsRootDescriptorTable(1, table_gpu(0));
    list->SetGraphicsRootDescriptorTable(2, table_gpu(srv_slot));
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
    else if (!strcmp(trace_case, "dsv-toggle-dsv-first"))
      first_case = DsvToggleDsvFirst, last_case = DsvToggleDsvFirst + 1;
    else if (!strcmp(trace_case, "dsv-toggle-no-dsv-first"))
      first_case = DsvToggleNoDsvFirst, last_case = DsvToggleNoDsvFirst + 1;
    else if (!strcmp(trace_case, "dsv-promotion-fail-closed"))
      first_case = DsvPromotionFailClosed, last_case = DsvPromotionFailClosed + 1;
    else if (!strcmp(trace_case, "placed-granule"))
      first_case = TrailingUploadPlacedGranule, last_case = TrailingUploadPlacedGranule + 1;
    else if (!strcmp(trace_case, "placed-alias-conflict"))
      first_case = TrailingUploadPlacedAliasConflict, last_case = TrailingUploadPlacedAliasConflict + 1;
    else if (!strcmp(trace_case, "exact-table-cbv"))
      first_case = TrailingUploadExactTableCBV, last_case = TrailingUploadExactTableCBV + 1;
    else if (!strcmp(trace_case, "exact-table-late-overlap"))
      first_case = TrailingUploadExactTableLateOverlap, last_case = TrailingUploadExactTableLateOverlap + 1;
    else if (!strcmp(trace_case, "exact-table-reexecute"))
      first_case = TrailingUploadExactTableReexecute, last_case = TrailingUploadExactTableReexecute + 1;
    else if (!strcmp(trace_case, "exact-table-v11-static"))
      first_case = TrailingUploadExactTableV11Static, last_case = TrailingUploadExactTableV11Static + 1;
    else if (!strcmp(trace_case, "exact-table-v11-conflict"))
      first_case = TrailingUploadExactTableV11Conflict, last_case = TrailingUploadExactTableV11Conflict + 1;
    else if (!strcmp(trace_case, "exact-table-srv"))
      first_case = TrailingUploadExactTableSRV, last_case = TrailingUploadExactTableSRV + 1;
    else if (!strcmp(trace_case, "exact-table-srv-late-overlap"))
      first_case = TrailingUploadExactTableSRVLateOverlap, last_case = TrailingUploadExactTableSRVLateOverlap + 1;
    else if (!strcmp(trace_case, "per-copy-split"))
      first_case = TrailingUploadPerCopySplit, last_case = TrailingUploadPerCopySplit + 1;
    else if (!strcmp(trace_case, "cross-list-rest-hoist"))
      first_case = CrossListRestStateAndHoist, last_case = CrossListRestStateAndHoist + 1;
    else if (!strcmp(trace_case, "cross-list-hoist-conflict"))
      first_case = CrossListHoistConflict, last_case = CrossListHoistConflict + 1;
    else if (!strcmp(trace_case, "cross-list-barrier-srv"))
      first_case = CrossListBarrierReadAfterWrite, last_case = CrossListBarrierReadAfterWrite + 1;
    else if (!strcmp(trace_case, "cross-list-hoist-reexecute"))
      first_case = CrossListHoistReexecute, last_case = CrossListHoistReexecute + 1;
    else if (!strcmp(trace_case, "root-cbv-reflection-slab"))
      first_case = RootCbvReflectionClampSlab, last_case = RootCbvReflectionClampSlab + 1;
    else if (!strcmp(trace_case, "root-cbv-reflection-conflict"))
      first_case = RootCbvReflectionClampConflict, last_case = RootCbvReflectionClampConflict + 1;
    else if (!strcmp(trace_case, "interleaved-table-slices"))
      first_case = InterleavedTableSlicesCoalesce, last_case = InterleavedTableSlicesCoalesce + 1;
    else if (!strcmp(trace_case, "non-sticky-split"))
      first_case = TrailingUploadNonStickySplit, last_case = TrailingUploadNonStickySplit + 1;
    else if (!strcmp(trace_case, "cross-list-immediate-bridge"))
      first_case = CrossListImmediateHoistBridge, last_case = CrossListImmediateHoistBridge + 1;
    else if (!strcmp(trace_case, "cross-list-immediate-conflict"))
      first_case = CrossListImmediateHoistConflict, last_case = CrossListImmediateHoistConflict + 1;
    else if (!strcmp(trace_case, "cross-ecl-hoist-merge"))
      first_case = CrossEclSingleListHoistMerge, last_case = CrossEclSingleListHoistMerge + 1;
    else if (!strcmp(trace_case, "cross-ecl-hoist-conflict"))
      first_case = CrossEclHoistConflict, last_case = CrossEclHoistConflict + 1;
    else if (!strcmp(trace_case, "cross-ecl-implicit-common"))
      first_case = CrossEclImplicitCommonAcquire, last_case = CrossEclImplicitCommonAcquire + 1;
    else if (!strcmp(trace_case, "cross-ecl-hoist-reexecute"))
      first_case = CrossEclHoistReexecute, last_case = CrossEclHoistReexecute + 1;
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
      } else if (c >= TrailingUploadV11StaticTable && c <= TrailingUploadV10Reexecute) {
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
      } else if (c == DsvPromotionFailClosed) {
        CHECK(begin(2));
        auto setup = lists[2].Get();
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        setup->ClearDepthStencilView(small_dsv_handle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c == DsvSwitchDepthBounds) {
        ComPtr<ID3D12GraphicsCommandList1> list0_1;
        if (!drawing_depth_bounds || FAILED(lists[0].As(&list0_1))) {
          if (r == 0)
            printf("note: skipping depth-bounds DSV switch check (depth bounds test unsupported)\n");
          break;
        }
        CHECK(begin(2));
        auto setup = lists[2].Get();
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        setup->ClearDepthStencilView(dsv_handle, D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, 0, nullptr);
        setup->ClearDepthStencilView(dsv_b_handle, D3D12_CLEAR_FLAG_DEPTH, 0.75f, 0, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c == ArraySliceOverlap) {
        CHECK(begin(2));
        auto setup = lists[2].Get();
        const float zero[4] = {};
        for (UINT s = 0; s < array_slices; s++)
          setup->ClearRenderTargetView(array_rtvs[s], zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c >= TrailingUploadPlacedGranule && c <= TrailingUploadPerCopySplit) {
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

        BYTE *mapped_cb;
        CHECK(upload_cb_buf->Map(0, nullptr, (void **)&mapped_cb));
        memset(mapped_cb, 0, slice_bytes);
        UINT upload_cb_val = value + 1;
        memcpy(mapped_cb, &upload_cb_val, sizeof(upload_cb_val));
        upload_cb_buf->Unmap(0, nullptr);

        CHECK(begin(2));
        auto setup = lists[2].Get();
        if (c == TrailingUploadPlacedGranule || c == TrailingUploadPlacedAliasConflict) {
          if (placed_cb_a_ready)
            transition(setup, placed_cb_a.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(placed_cb_a.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, placed_cb_a.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          placed_cb_a_ready = true;
          if (c == TrailingUploadPlacedGranule) {
            if (placed_vb_b_ready)
              transition(setup, placed_vb_b.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                         D3D12_RESOURCE_STATE_COPY_DEST);
            setup->CopyBufferRegion(placed_vb_b.Get(), 0, table_upload.Get(), 1 * slice_bytes, slice_bytes);
            transition(setup, placed_vb_b.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            placed_vb_b_ready = true;
          }
        } else if (c == TrailingUploadExactTableCBV || c == TrailingUploadExactTableLateOverlap ||
                   c == TrailingUploadExactTableReexecute || c == TrailingUploadExactTableV11Static ||
                   c == TrailingUploadExactTableV11Conflict) {
          if (exact_slab_ready)
            transition(setup, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(exact_cb_slab.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          const UINT slice1_src = (c == TrailingUploadExactTableCBV || c == TrailingUploadExactTableV11Static) ? 1 : 0;
          setup->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), slice1_src * slice_bytes,
                                  slice_bytes);
          transition(setup, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          exact_slab_ready = true;
          D3D12_CONSTANT_BUFFER_VIEW_DESC upload_cbv{upload_cb_buf->GetGPUVirtualAddress(), UINT(slice_bytes)};
          if (c == TrailingUploadExactTableLateOverlap)
            device->CreateConstantBufferView(&upload_cbv, table_cpu(8));
          else if (c == TrailingUploadExactTableReexecute)
            device->CreateConstantBufferView(&upload_cbv, table_cpu(9));
        } else if (c == TrailingUploadExactTableSRV || c == TrailingUploadExactTableSRVLateOverlap) {
          if (exact_srv_ready)
            transition(setup, exact_srv_slab.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(exact_srv_slab.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          setup->CopyBufferRegion(exact_srv_slab.Get(), slice_bytes, table_upload.Get(),
                                  (c == TrailingUploadExactTableSRV ? 1 : 0) * slice_bytes, slice_bytes);
          transition(setup, exact_srv_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
          exact_srv_ready = true;
          if (c == TrailingUploadExactTableSRVLateOverlap) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv_slab0{};
            srv_slab0.Format = DXGI_FORMAT_UNKNOWN;
            srv_slab0.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srv_slab0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv_slab0.Buffer = {0, 1, sizeof(UINT), D3D12_BUFFER_SRV_FLAG_NONE};
            device->CreateShaderResourceView(exact_srv_slab.Get(), &srv_slab0, table_cpu(12));
          }
        } else if (c == TrailingUploadPerCopySplit) {
          if (cb_table_ready)
            transition(setup, cb_table_buf.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(cb_table_buf.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, cb_table_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          cb_table_ready = true;
          if (pure_v10_ready)
            transition(setup, pure_vb_v10.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(pure_vb_v10.Get(), 0, table_upload.Get(), 1 * slice_bytes, slice_bytes);
          transition(setup, pure_vb_v10.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          pure_v10_ready = true;
          if (split_vb_ready)
            transition(setup, split_vb_conflict.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(split_vb_conflict.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, split_vb_conflict.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          split_vb_ready = true;
        }
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c >= CrossListRestStateAndHoist && c <= CrossListHoistReexecute) {
        BYTE *mapped_up;
        CHECK(table_upload->Map(0, nullptr, (void **)&mapped_up));
        memset(mapped_up, 0, 7 * slice_bytes);
        auto write_table_slice = [&](UINT idx, UINT v) {
          UINT verts[3] = {v, v, v};
          memcpy(mapped_up + idx * slice_bytes, verts, sizeof(verts));
        };
        write_table_slice(0, value + 1);
        write_table_slice(1, value + 2);
        write_table_slice(2, value + 3);
        write_table_slice(3, value + 99);
        write_table_slice(4, value + 21);
        write_table_slice(5, value + 22);
        write_table_slice(6, value + 23);
        table_upload->Unmap(0, nullptr);

        BYTE *mapped_cb;
        CHECK(upload_cb_buf->Map(0, nullptr, (void **)&mapped_cb));
        memset(mapped_cb, 0, slice_bytes);
        UINT upload_cb_val = value + 1;
        memcpy(mapped_cb, &upload_cb_val, sizeof(upload_cb_val));
        upload_cb_buf->Unmap(0, nullptr);

        CHECK(begin(2));
        auto setup = lists[2].Get();
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        if (c == CrossListBarrierReadAfterWrite) {
          setup->ClearRenderTargetView(rtv_alt, zero, 0, nullptr);
        } else {
          for (UINT i = 0; i < 3; i++) {
            if (cross_buffers_ready) {
              transition(setup, cross_vb[i].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                         D3D12_RESOURCE_STATE_COPY_DEST);
              transition(setup, cross_dst[i].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                         D3D12_RESOURCE_STATE_COPY_DEST);
            }
            setup->CopyBufferRegion(cross_vb[i].Get(), 0, table_upload.Get(), i * slice_bytes, slice_bytes);
            setup->CopyBufferRegion(cross_dst[i].Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
            transition(setup, cross_vb[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            transition(setup, cross_dst[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          }
          cross_buffers_ready = true;
          if (c == CrossListRestStateAndHoist) {
            setup->ClearDepthStencilView(dsv_handle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            transition(setup, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
          } else if (c == CrossListHoistReexecute) {
            if (exact_slab_ready)
              transition(setup, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                         D3D12_RESOURCE_STATE_COPY_DEST);
            setup->CopyBufferRegion(exact_cb_slab.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
            setup->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 0 * slice_bytes, slice_bytes);
            transition(setup, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            exact_slab_ready = true;
            D3D12_CONSTANT_BUFFER_VIEW_DESC upload_cbv{upload_cb_buf->GetGPUVirtualAddress(), UINT(slice_bytes)};
            device->CreateConstantBufferView(&upload_cbv, table_cpu(13));
          }
          transition(setup, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
        }
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c == RootCbvReflectionClampSlab || c == RootCbvReflectionClampConflict) {
        BYTE *mapped_up;
        CHECK(cb_upload->Map(0, nullptr, (void **)&mapped_up));
        memset(mapped_up, 0, 6 * slice_bytes);
        UINT vals[3] = {value + 1, value + 2, value + 99};
        for (UINT i = 0; i < 3; i++)
          memcpy(mapped_up + i * slice_bytes, &vals[i], sizeof(vals[i]));
        cb_upload->Unmap(0, nullptr);
        CHECK(begin(2));
        auto setup = lists[2].Get();
        setup->CopyBufferRegion(cb_placed.Get(), 0, cb_upload.Get(), 0 * slice_bytes, slice_bytes);
        setup->CopyBufferRegion(cb_placed.Get(), slice_bytes, cb_upload.Get(), 0 * slice_bytes, slice_bytes);
        transition(setup, cb_placed.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c == InterleavedTableSlicesCoalesce || c == TrailingUploadNonStickySplit) {
        BYTE *mapped_up;
        CHECK(table_upload->Map(0, nullptr, (void **)&mapped_up));
        memset(mapped_up, 0, 7 * slice_bytes);
        auto write_table_slice = [&](UINT idx, UINT v) {
          UINT verts[3] = {v, v, v};
          memcpy(mapped_up + idx * slice_bytes, verts, sizeof(verts));
        };
        write_table_slice(0, value + 1);
        write_table_slice(1, value + 2);
        write_table_slice(2, value + 20);
        write_table_slice(3, value + 98);
        write_table_slice(4, value + 99);
        table_upload->Unmap(0, nullptr);
        CHECK(begin(2));
        auto setup = lists[2].Get();
        if (c == InterleavedTableSlicesCoalesce) {
          if (exact_slab_ready)
            transition(setup, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(exact_cb_slab.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          setup->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 1 * slice_bytes, slice_bytes);
          transition(setup, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          exact_slab_ready = true;
          if (exact_srv_ready)
            transition(setup, exact_srv_slab.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(exact_srv_slab.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, exact_srv_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
          exact_srv_ready = true;
        } else {
          if (cb_table_ready)
            transition(setup, cb_table_buf.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(cb_table_buf.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, cb_table_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          cb_table_ready = true;
          if (pure_v11_ready)
            transition(setup, pure_vb_v11.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(pure_vb_v11.Get(), 0, table_upload.Get(), 1 * slice_bytes, slice_bytes);
          transition(setup, pure_vb_v11.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          pure_v11_ready = true;
          if (pure_v10_ready)
            transition(setup, pure_vb_v10.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(pure_vb_v10.Get(), 0, table_upload.Get(), 1 * slice_bytes, slice_bytes);
          transition(setup, pure_vb_v10.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          pure_v10_ready = true;
          if (split_vb_ready)
            transition(setup, split_vb_conflict.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(split_vb_conflict.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, split_vb_conflict.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          split_vb_ready = true;
        }
        const float zero[4] = {};
        setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), setup));
      } else if (c >= CrossListImmediateHoistBridge && c <= CrossEclHoistReexecute) {
        BYTE *mapped_up;
        CHECK(table_upload->Map(0, nullptr, (void **)&mapped_up));
        memset(mapped_up, 0, 7 * slice_bytes);
        auto write_table_slice = [&](UINT idx, UINT v) {
          UINT verts[3] = {v, v, v};
          memcpy(mapped_up + idx * slice_bytes, verts, sizeof(verts));
        };
        write_table_slice(0, value + 1);
        write_table_slice(1, value + 2);
        write_table_slice(2, value + 3);
        write_table_slice(3, value + 99);
        write_table_slice(4, value + 21);
        write_table_slice(5, value + 22);
        write_table_slice(6, value + 23);
        table_upload->Unmap(0, nullptr);

        BYTE *mapped_cb;
        CHECK(upload_cb_buf->Map(0, nullptr, (void **)&mapped_cb));
        memset(mapped_cb, 0, slice_bytes);
        UINT upload_cb_val = value + 1;
        memcpy(mapped_cb, &upload_cb_val, sizeof(upload_cb_val));
        upload_cb_buf->Unmap(0, nullptr);

        CHECK(begin(2));
        auto setup = lists[2].Get();
        const float zero[4] = {};
        if (c == CrossEclImplicitCommonAcquire) {
          transition(setup, color_simul.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
          setup->ClearRenderTargetView(rtv_simul, zero, 0, nullptr);
        } else {
          setup->ClearRenderTargetView(rtv, zero, 0, nullptr);
        }
        for (UINT i = 0; i < 3; i++) {
          if (cross_buffers_ready) {
            transition(setup, cross_vb[i].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
            transition(setup, cross_dst[i].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          }
          setup->CopyBufferRegion(cross_vb[i].Get(), 0, table_upload.Get(), i * slice_bytes, slice_bytes);
          setup->CopyBufferRegion(cross_dst[i].Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, cross_vb[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          transition(setup, cross_dst[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        }
        cross_buffers_ready = true;
        if (c == CrossListImmediateHoistBridge || c == CrossEclSingleListHoistMerge ||
            c == CrossEclImplicitCommonAcquire) {
          setup->ClearDepthStencilView(dsv_handle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
          if (c != CrossEclImplicitCommonAcquire)
            transition(setup, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
        } else if (c == CrossEclHoistReexecute) {
          if (exact_slab_ready)
            transition(setup, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_DEST);
          setup->CopyBufferRegion(exact_cb_slab.Get(), 0, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          setup->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 0 * slice_bytes, slice_bytes);
          transition(setup, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          exact_slab_ready = true;
          D3D12_CONSTANT_BUFFER_VIEW_DESC upload_cbv{upload_cb_buf->GetGPUVirtualAddress(), UINT(slice_bytes)};
          device->CreateConstantBufferView(&upload_cbv, table_cpu(13));
        }
        if (c != CrossEclImplicitCommonAcquire)
          transition(setup, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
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
      } else if (c == DsvToggleDsvFirst) {
        // DSV-first pass kept alive across DSV-disabled PSOs and OMSetRenderTargets DSV=nullptr / &dsv toggles
        const float zero[4] = {};
        first->ClearRenderTargetView(rtv, zero, 0, nullptr);
        first->ClearDepthStencilView(dsv_handle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        draw_depth(first, drawing_depth.Get(), &dsv_handle, value + 1, 0.5f, {0, 0, LONG(size / 2), LONG(size)});
        draw_depth(first, drawing_nodepth.Get(), nullptr, value + 2, 0.25f, {0, 0, LONG(size / 2), LONG(size / 2)});
        draw_depth(first, drawing_depth.Get(), &dsv_handle, value + 99, 0.75f, {0, 0, LONG(size / 2), LONG(size / 2)});
        draw_depth(first, drawing_depth.Get(), &dsv_handle, value + 3, 0.25f,
                   {LONG(size / 2), 0, LONG(size), LONG(size / 2)});
        draw_depth(first, drawing_nodepth.Get(), &dsv_handle, value + 4, 0.125f,
                   {LONG(size / 2), LONG(size / 2), LONG(size), LONG(size)});
      } else if (c == DsvToggleNoDsvFirst) {
        // no-DSV-first pass retroactively promotes DSV in place, folds pending depth clear, and patches Draw 1's PSO
        const float zero[4] = {};
        first->ClearRenderTargetView(rtv, zero, 0, nullptr);
        first->ClearDepthStencilView(dsv_handle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        draw_depth(first, drawing_nodepth.Get(), nullptr, value + 1, 0.125f, {0, 0, LONG(size), LONG(size)});
        draw_depth(first, drawing_depth.Get(), &dsv_handle, value + 2, 0.5f, {0, 0, LONG(size / 2), LONG(size)});
        draw_depth(first, drawing_nodepth.Get(), nullptr, value + 3, 0.25f,
                   {0, LONG(size / 2), LONG(size / 2), LONG(size)});
        draw_depth(first, drawing_depth.Get(), &dsv_handle, value + 99, 0.75f,
                   {0, LONG(size / 2), LONG(size / 2), LONG(size)});
        draw_depth(first, drawing_depth.Get(), &dsv_handle, value + 4, 0.25f,
                   {LONG(size / 2), 0, LONG(size), LONG(size / 2)});
      } else if (c == DsvPromotionFailClosed) {
        // smaller DSV than open pass dimensions must fail closed and split into 2 render passes
        draw_depth(first, drawing_nodepth.Get(), nullptr, value + 1, 0.125f, {0, 0, LONG(size), LONG(size)});
        draw_depth(first, drawing_depth.Get(), &small_dsv_handle, value + 2, 0.5f,
                   {0, 0, LONG(size / 2), LONG(size / 2)}, float(size / 2));
      } else if (c == DsvSwitchDepthBounds) {
        // switching from depth A (0.25, in [0.1, 0.4]) to depth B (0.75, out of [0.1, 0.4]) without depth writes
        // must recompute emulated depth-bounds samples for B instead of reusing A's samples
        ComPtr<ID3D12GraphicsCommandList1> list0_1;
        CHECK(lists[0].As(&list0_1));
        list0_1->OMSetDepthBounds(0.1f, 0.4f);
        draw_depth(first, drawing_depth_bounds.Get(), &dsv_handle, value + 1, 0.5f,
                   {0, 0, LONG(size / 2), LONG(size)});
        draw_depth(first, drawing_depth_bounds.Get(), &dsv_b_handle, value + 99, 0.5f,
                   {LONG(size / 2), 0, LONG(size), LONG(size / 2)});
        list0_1->OMSetDepthBounds(0.6f, 0.9f);
        draw_depth(first, drawing_depth_bounds.Get(), &dsv_b_handle, value + 2, 0.5f,
                   {LONG(size / 2), LONG(size / 2), LONG(size), LONG(size)});
      } else if (c == ArraySliceOverlap) {
        // distinct slices of a 2D texture array do not trigger false Shared overlap, while repeated draws to slice 2
        // still serialize so the quick draw overwrites the slow draw
        draw_slice(first, 2, value + 100, work);
        for (UINT s : {0u, 1u, 3u, 4u, 5u})
          draw_slice(first, s, value + 1 + s, 0);
        draw_slice(first, 2, value + 200, 0);
      } else if (c == TrailingUploadPlacedGranule) {
        // placed_cb_a (granule 0) has a CBV; disjoint placed_vb_b (granule 1) in the same DEFAULT heap does not, so a
        // trailing CopyBufferRegion into placed_vb_b hoists cleanly and continues in 1 render pass
        draw_table_cbv(first, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 4, 0,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, placed_vb_b.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(placed_vb_b.Get(), 0, table_upload.Get(), 2 * slice_bytes, slice_bytes);
        transition(first, placed_vb_b.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_table_v10.Get(), 4, placed_vb_b->GetGPUVirtualAddress(),
                      0, {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadPlacedAliasConflict) {
        // placed_alias_a shares granule 0 and GPU VA with placed_cb_a; overwriting placed_alias_a while list 1's slow
        // draw reads placed_cb_a through a v1.0 CBV table must refuse hoisting and preserve pre-copy pixels
        draw_table_cbv(first, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 4, work,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, placed_alias_a.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(placed_alias_a.Get(), 0, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(first, placed_alias_a.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        draw_table_cbv(second, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 4, 0,
                       {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadExactTableCBV) {
        // exact_cb_slab already has kEverHadCBV, while list 1's v1.0 CBV table binds upload_cb_buf (disjoint VA);
        // exact table VA verification approves hoisting the trailing upload into exact_cb_slab slice 1
        draw_table_cbv(first, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 7, 0,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 2 * slice_bytes, slice_bytes);
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_cbv(second, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 6, 0,
                       {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadExactTableLateOverlap) {
        // slot 8 holds upload_cb_buf at record time, then is overwritten after Close() to point to exact_cb_slab slice
        // 1; exact table VA verification at ExecuteCommandLists must detect overlap and refuse hoisting
        draw_table_cbv(first, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 8, work,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_cbv(second, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 8, 0,
                       {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadExactTableReexecute) {
        // recorded once while exact_cb_slab already has kEverHadCBV and slot 9 points to upload_cb_buf; run 1 hoists
        // via exact VA check, then slot 9 is overwritten to overlap exact_cb_slab slice 1 so run 2 refuses hoisting
        draw_table_cbv(first, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 9, work,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_table_v10.Get(), 9,
                      exact_cb_slab->GetGPUVirtualAddress() + slice_bytes, 0,
                      {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadExactTableV11Static) {
        // v1.1 static CBV table binds disjoint slice 0 (slot 5) of exact_cb_slab; record-time exact VA check approves
        // immediate hoisting of the trailing copy into slice 1 so list 2 continues in 1 render pass
        draw_table_cbv(first, roots_table_v11.Get(), reading_cbv_table_v11.Get(), 5, 0,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 2 * slice_bytes, slice_bytes);
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_cbv(second, roots_table_v11.Get(), reading_cbv_table_v11.Get(), 6, 0,
                       {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadExactTableV11Conflict) {
        // v1.1 static CBV table binds slice 1 (slot 6) of exact_cb_slab; record-time exact VA check must detect
        // overlap with the trailing copy into slice 1 and refuse hoisting so list 1 sees pre-copy pixels
        draw_table_cbv(first, roots_table_v11.Get(), reading_cbv_table_v11.Get(), 6, work,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_cbv(second, roots_table_v11.Get(), reading_cbv_table_v11.Get(), 6, 0,
                       {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadExactTableSRV) {
        // exact_srv_slab already has kEverHadSRV; list 1 binds structured SRV slice 0 (slot 10), disjoint from the
        // trailing copy into slice 1, so exact SRVBuffer VA decoding approves hoisting into 1 render pass
        draw_table_srv(first, 10, 0, {0, 0, LONG(size / 2), LONG(size)});
        transition(first, exact_srv_slab.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(exact_srv_slab.Get(), slice_bytes, table_upload.Get(), 2 * slice_bytes, slice_bytes);
        transition(first, exact_srv_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        draw_table_srv(second, 11, 0, {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadExactTableSRVLateOverlap) {
        // slot 12 holds structured SRV slice 0 at record time, then is overwritten after Close() to point to slice 1;
        // exact SRVBuffer VA decoding at ExecuteCommandLists must detect overlap and refuse hoisting
        draw_table_srv(first, 12, work, {0, 0, LONG(size / 2), LONG(size)});
        transition(first, exact_srv_slab.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(exact_srv_slab.Get(), slice_bytes, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(first, exact_srv_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        draw_table_srv(second, 12, 0, {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadPerCopySplit) {
        // list 1 slow-draws split_vb_conflict with v1.0 CBV+SRV tables bound, then emits a hoistable deferred copy to
        // pure_vb_v10 followed by a refused copy to split_vb_conflict; the refused copy seals the deferred blit into
        // its own pass and runs in a separate tail blit that Ends() never skips
        draw_table_vb(first, roots_table_v10.Get(), reading_vb_table_v10.Get(), 0,
                      split_vb_conflict->GetGPUVirtualAddress(), work, {0, 0, LONG(size / 2), LONG(size)});
        transition(first, pure_vb_v10.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(pure_vb_v10.Get(), 0, table_upload.Get(), 2 * slice_bytes, slice_bytes);
        transition(first, pure_vb_v10.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(first, split_vb_conflict.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(split_vb_conflict.Get(), 0, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(first, split_vb_conflict.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_table_v10.Get(), 0,
                      split_vb_conflict->GetGPUVirtualAddress(), 0,
                      {LONG(size / 2), 0, LONG(size), LONG(size / 2)});
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_table_v10.Get(), 0, pure_vb_v10->GetGPUVirtualAddress(),
                      0, {LONG(size / 2), LONG(size / 2), LONG(size), LONG(size)});
      } else if (c == CrossListRestStateAndHoist || c == CrossEclSingleListHoistMerge) {
        // three lists each acquire color+depth from COMMON, draw with a placed VB + v1.0 CBV table (UPLOAD CBV),
        // copy into a disjoint placed buffer, and restore color+depth to COMMON -> bridges and batches into 1 pass
        CHECK(begin(3));
        ID3D12GraphicsCommandList *chain_lists[3] = {first, second, lists[3].Get()};
        const LONG band_x[4] = {0, LONG(size / 3), LONG((2 * size) / 3), LONG(size)};
        for (UINT k = 0; k < 3; k++) {
          auto *cl = chain_lists[k];
          transition(cl, color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
          transition(cl, depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
          draw_table_vb(cl, roots_table_v10.Get(), reading_vb_depth_table_v10.Get(), 7,
                        cross_vb[k]->GetGPUVirtualAddress(), 0, {band_x[k], 0, band_x[k + 1], LONG(size)},
                        &dsv_handle);
          transition(cl, cross_dst[k].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                     D3D12_RESOURCE_STATE_COPY_DEST);
          cl->CopyBufferRegion(cross_dst[k].Get(), 0, table_upload.Get(), (4 + k) * slice_bytes, slice_bytes);
          transition(cl, cross_dst[k].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          transition(cl, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
          transition(cl, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
        }
        CHECK(lists[3]->Close());
      } else if (c == CrossListHoistConflict || c == CrossEclHoistConflict) {
        // list 0 slowly reads cross_vb[0] as VB; list 1 overwrites cross_vb[0] in its trailing CopyBufferRegion ->
        // list 1's blit must not hoist ahead of list 0's render pass (2 render passes, exact pre-copy pixels)
        transition(first, color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        draw_table_vb(first, roots_table_v10.Get(), reading_vb_table_v10.Get(), 7,
                      cross_vb[0]->GetGPUVirtualAddress(), work, {0, 0, LONG(size / 2), LONG(size)});
        transition(first, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);

        transition(second, color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_table_v10.Get(), 7,
                      cross_vb[1]->GetGPUVirtualAddress(), 0, {LONG(size / 2), 0, LONG(size), LONG(size)});
        transition(second, cross_vb[0].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        second->CopyBufferRegion(cross_vb[0].Get(), 0, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(second, cross_vb[0].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(second, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
      } else if (c == CrossListBarrierReadAfterWrite) {
        // list 0 slowly draws to color and transitions RENDER_TARGET -> PIXEL_SHADER_RESOURCE; list 1 samples color
        // into color_alt (different target) and must wait for list 0's trailing barrier
        draw(first, drawing.Get(), value, work);
        transition(first, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        draw_tex_srv(second, rtv_alt, 14, 0);
        transition(second, color.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      } else if (c == CrossListHoistReexecute || c == CrossEclHoistReexecute) {
        // list 0 slowly reads v1.0 CBV slot 13 (initially upload_cb_buf); list 1 copies into exact_cb_slab slice 1.
        // run 1 merges into 1 render pass, then slot 13 is rewritten to exact_cb_slab slice 1 so run 2 splits into 2
        transition(first, color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        draw_table_cbv(first, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 13, work,
                       {0, 0, LONG(size / 2), LONG(size)});
        transition(first, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);

        transition(second, color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_table_v10.Get(), 7,
                      cross_vb[1]->GetGPUVirtualAddress(), 0, {LONG(size / 2), 0, LONG(size), LONG(size)});
        transition(second, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        second->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(second, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(second, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
      } else if (c == RootCbvReflectionClampSlab) {
        // draw 1 binds root CBV at cb_placed + 0 with a 16-byte reflected cbuffer; copy into disjoint slot
        // cb_placed + slice_bytes inside the same 64 KiB placed slab hoists without splitting the render pass
        draw_cbv(first, cb_placed->GetGPUVirtualAddress(), 0, {0, 0, LONG(size / 2), LONG(size)});
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(cb_placed.Get(), slice_bytes, cb_upload.Get(), 1 * slice_bytes, slice_bytes);
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_cbv(first, cb_placed->GetGPUVirtualAddress() + slice_bytes, 0,
                 {LONG(size / 2), 0, LONG(size), LONG(size)});
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COMMON);
      } else if (c == RootCbvReflectionClampConflict) {
        // draw 1a binds root CBV at cb_placed + 0 with reading_cbv (16B); draw 1b switches to reading_cbv_wide (272B,
        // reading offset 256) without rebinding the root CBV -> RecordPassRootBuffers must widen the tracked range so
        // the copy to cb_placed + slice_bytes refuses hoisting and slow draw 1b preserves pre-copy data
        draw_cbv(first, cb_placed->GetGPUVirtualAddress(), 0, {0, 0, 1, 1});
        first->SetPipelineState(reading_cbv_wide.Get());
        D3D12_RECT left_rect{0, 0, LONG(size / 2), LONG(size)};
        first->RSSetScissorRects(1, &left_rect);
        constants(first, true, 0, work);
        first->DrawInstanced(3, 1, 0, 0);
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(cb_placed.Get(), slice_bytes, cb_upload.Get(), 2 * slice_bytes, slice_bytes);
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        first->SetPipelineState(reading_cbv_wide.Get());
        first->SetGraphicsRootConstantBufferView(4, cb_placed->GetGPUVirtualAddress());
        D3D12_RECT right_rect{LONG(size / 2), 0, LONG(size), LONG(size)};
        first->RSSetScissorRects(1, &right_rect);
        constants(first, true, 0, 0);
        first->DrawInstanced(3, 1, 0, 0);
        transition(first, cb_placed.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COMMON);
      } else if (c == InterleavedTableSlicesCoalesce) {
        // 2500 draws binding 5000 interleaved CBV/SRV ring-heap descriptors coalesce into one mixed slice (< 65536
        // cap), so the trailing copy into disjoint exact_cb_slab slice 1 still hoists and merges into 1 render pass
        ID3D12DescriptorHeap *heaps[] = {ring_heap.Get()};
        first->SetDescriptorHeaps(1, heaps);
        first->SetGraphicsRootSignature(roots_table_v10.Get());
        first->SetPipelineState(reading_cbv_table_v10.Get());
        first->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
        first->RSSetViewports(1, &viewport);
        constants(first, true, 0, 0);
        D3D12_RECT tiny_rect{0, 0, 1, 1};
        D3D12_RECT left_rect{0, 0, LONG(size / 2), LONG(size)};
        first->RSSetScissorRects(1, &tiny_rect);
        for (UINT i = 0; i < ring_pairs; i++) {
          if (i + 1 == ring_pairs)
            first->RSSetScissorRects(1, &left_rect);
          first->SetGraphicsRootDescriptorTable(1, ring_gpu(2 * i));
          first->SetGraphicsRootDescriptorTable(2, ring_gpu(2 * i + 1));
          first->DrawInstanced(3, 1, 0, 0);
        }
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 2 * slice_bytes, slice_bytes);
        transition(first, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_cbv(second, roots_table_v10.Get(), reading_cbv_table_v10.Get(), 6, 0,
                       {LONG(size / 2), 0, LONG(size), LONG(size)});
      } else if (c == TrailingUploadNonStickySplit) {
        // refused copy 1 (default->default split_vb_conflict -> pure_vb_v11, value + 1) opens the tail blit without
        // touching pure_vb_v11 in the render pass; independent copy 2 (pure_vb_v10, value + 20) still hoists ahead of
        // the pass, while WAW copy 3 (pure_vb_v11, value + 99) overlaps copy 1's tail dst and must stay in the tail
        // blit after copy 1 so pure_vb_v11 ends up holding value + 99 instead of value + 1
        draw_table_vb(first, roots_table_v10.Get(), reading_vb_table_v10.Get(), 0,
                      split_vb_conflict->GetGPUVirtualAddress(), work, {0, 0, LONG(size / 2), LONG(size)});
        transition(first, split_vb_conflict.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(first, pure_vb_v11.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(pure_vb_v11.Get(), 0, split_vb_conflict.Get(), 0, slice_bytes);
        transition(first, pure_vb_v10.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(pure_vb_v10.Get(), 0, table_upload.Get(), 2 * slice_bytes, slice_bytes);
        first->CopyBufferRegion(pure_vb_v11.Get(), 0, table_upload.Get(), 4 * slice_bytes, slice_bytes);
        transition(first, pure_vb_v10.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(first, pure_vb_v11.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(first, split_vb_conflict.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_table_v10.Get(), 0,
                      pure_vb_v11->GetGPUVirtualAddress(), 0,
                      {LONG(size / 2), 0, LONG(size), LONG(size / 2)});
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_table_v10.Get(), 0, pure_vb_v10->GetGPUVirtualAddress(),
                      0, {LONG(size / 2), LONG(size / 2), LONG(size), LONG(size)});
      } else if (c == CrossListImmediateHoistBridge) {
        // three lists using v1.1 static tables (Immediate hoist -> pre_blit) with target rest-state round-trips must
        // preserve leading_target_acquire and batch all pre_blits onto list 0 so all three merge into 1 render pass
        CHECK(begin(3));
        ID3D12GraphicsCommandList *chain_lists[3] = {first, second, lists[3].Get()};
        const LONG band_x[4] = {0, LONG(size / 3), LONG((2 * size) / 3), LONG(size)};
        for (UINT k = 0; k < 3; k++) {
          auto *cl = chain_lists[k];
          transition(cl, color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
          transition(cl, depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
          draw_table_vb(cl, roots_table_v11.Get(), reading_vb_depth_table_v11.Get(), 7,
                        cross_vb[k]->GetGPUVirtualAddress(), 0, {band_x[k], 0, band_x[k + 1], LONG(size)},
                        &dsv_handle);
          transition(cl, cross_dst[k].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                     D3D12_RESOURCE_STATE_COPY_DEST);
          cl->CopyBufferRegion(cross_dst[k].Get(), 0, table_upload.Get(), (4 + k) * slice_bytes, slice_bytes);
          transition(cl, cross_dst[k].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          transition(cl, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
          transition(cl, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
        }
        CHECK(lists[3]->Close());
      } else if (c == CrossListImmediateHoistConflict) {
        // list 0 slowly reads cross_vb[0]; list 1 uses v1.1 static tables (Immediate hoist -> pre_blit) and copies
        // into cross_vb[0] -> cross-list dst_ranges check must refuse hoisting ahead of list 0 (2 render passes)
        transition(first, color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        draw_table_vb(first, roots_table_v11.Get(), reading_vb_table_v11.Get(), 7,
                      cross_vb[0]->GetGPUVirtualAddress(), work, {0, 0, LONG(size / 2), LONG(size)});
        transition(first, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);

        transition(second, color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        draw_table_vb(second, roots_table_v11.Get(), reading_vb_table_v11.Get(), 7,
                      cross_vb[1]->GetGPUVirtualAddress(), 0, {LONG(size / 2), 0, LONG(size), LONG(size)});
        transition(second, cross_vb[0].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        second->CopyBufferRegion(cross_vb[0].Get(), 0, table_upload.Get(), 3 * slice_bytes, slice_bytes);
        transition(second, cross_vb[0].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(second, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
      } else if (c == CrossEclImplicitCommonAcquire) {
        // color_simul (ALLOW_SIMULTANEOUS_ACCESS) decays from RENDER_TARGET to COMMON after ExecuteCommandLists per
        // D3D12 implicit-decay rules; the DSV acquire checks runtime tolerance for redundant COMMON -> DEPTH_WRITE
        // transitions on an already-active writable DSV (DSV textures cannot be simultaneous-access)
        transition(first, color_simul.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        draw_table_vb(first, roots_table_v10.Get(), reading_vb_depth_table_v10.Get(), 7,
                      cross_vb[0]->GetGPUVirtualAddress(), 0, {0, 0, LONG(size / 2), LONG(size)}, &dsv_handle,
                      &rtv_simul);
        transition(first, cross_dst[0].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        first->CopyBufferRegion(cross_dst[0].Get(), 0, table_upload.Get(), 4 * slice_bytes, slice_bytes);
        transition(first, cross_dst[0].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);

        transition(second, color_simul.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        transition(second, depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        draw_table_vb(second, roots_table_v10.Get(), reading_vb_depth_table_v10.Get(), 7,
                      cross_vb[1]->GetGPUVirtualAddress(), 0, {LONG(size / 2), 0, LONG(size), LONG(size)}, &dsv_handle,
                      &rtv_simul);
        transition(second, cross_dst[1].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        second->CopyBufferRegion(cross_dst[1].Get(), 0, table_upload.Get(), 5 * slice_bytes, slice_bytes);
        transition(second, cross_dst[1].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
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
      } else if (c == TrailingUploadExactTableLateOverlap) {
        // overwrite slot 8 after Close() so it overlaps exact_cb_slab slice 1 at ExecuteCommandLists()
        D3D12_CONSTANT_BUFFER_VIEW_DESC late_cbv{
            exact_cb_slab->GetGPUVirtualAddress() + slice_bytes, UINT(slice_bytes)};
        device->CreateConstantBufferView(&late_cbv, table_cpu(8));
      } else if (c == TrailingUploadExactTableSRVLateOverlap) {
        // overwrite slot 12 after Close() so its structured SRV overlaps exact_srv_slab slice 1 at ExecuteCommandLists
        D3D12_SHADER_RESOURCE_VIEW_DESC late_srv{};
        late_srv.Format = DXGI_FORMAT_UNKNOWN;
        late_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        late_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        late_srv.Buffer = {slice_bytes / sizeof(UINT), 1, sizeof(UINT), D3D12_BUFFER_SRV_FLAG_NONE};
        device->CreateShaderResourceView(exact_srv_slab.Get(), &late_srv, table_cpu(12));
      }
      // the calls follow each other, the queue's thread given the second before the GPU ends the first
      if (c == Calls || c == CallsDispatchThenDraw || c == CallsReadThenWrite) {
        queue->ExecuteCommandLists(1, ran);
        CHECK(run(1, ran + 1));
      } else if (c == MidPassUpload || c == MidPassUploadCoalesce || c == MidPassUploadRootCBV ||
                 c == DsvToggleDsvFirst || c == DsvToggleNoDsvFirst || c == DsvPromotionFailClosed ||
                 c == DsvSwitchDepthBounds || c == ArraySliceOverlap || c == RootCbvReflectionClampSlab ||
                 c == RootCbvReflectionClampConflict) {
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
      } else if (c == TrailingUploadExactTableReexecute) {
        // run 1: exact_cb_slab already has kEverHadCBV, slot 9 points to upload_cb_buf -> exact VA fallback hoists
        CHECK(run(2, ran));
        // restore exact_cb_slab slice 1 to pre-copy value and overwrite slot 9 to overlap exact_cb_slab slice 1
        CHECK(begin(2));
        auto reset_list = lists[2].Get();
        transition(reset_list, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        reset_list->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 0 * slice_bytes,
                                     slice_bytes);
        transition(reset_list, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        const float zero[4] = {};
        reset_list->ClearRenderTargetView(rtv, zero, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), reset_list));
        D3D12_CONSTANT_BUFFER_VIEW_DESC overlap_cbv{
            exact_cb_slab->GetGPUVirtualAddress() + slice_bytes, UINT(slice_bytes)};
        device->CreateConstantBufferView(&overlap_cbv, table_cpu(9));
        // run 2: re-execute the exact same closed lists -> exact VA fallback detects overlap and refuses hoist
        CHECK(run(2, ran));
      } else if (c == CrossListRestStateAndHoist || c == CrossListImmediateHoistBridge) {
        ID3D12CommandList *ran3[] = {first, second, lists[3].Get()};
        CHECK(run(3, ran3));
      } else if (c == CrossEclSingleListHoistMerge) {
        ID3D12CommandList *ran3[] = {first, second, lists[3].Get()};
        CHECK(run_one_by_one(3, ran3));
      } else if (c == CrossEclHoistConflict || c == CrossEclImplicitCommonAcquire) {
        CHECK(run_one_by_one(2, ran));
      } else if (c == CrossListHoistReexecute || c == CrossEclHoistReexecute) {
        // run 1: slot 13 points to upload_cb_buf -> cross-list hoist merges into 1 render pass
        CHECK(c == CrossEclHoistReexecute ? run_one_by_one(2, ran) : run(2, ran));
        // restore exact_cb_slab slice 1 to pre-copy value, clear color, and rewrite slot 13 to overlap slice 1
        CHECK(begin(2));
        auto reset_list = lists[2].Get();
        transition(reset_list, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                   D3D12_RESOURCE_STATE_COPY_DEST);
        reset_list->CopyBufferRegion(exact_cb_slab.Get(), slice_bytes, table_upload.Get(), 0 * slice_bytes,
                                     slice_bytes);
        transition(reset_list, exact_cb_slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        transition(reset_list, color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float zero[4] = {};
        reset_list->ClearRenderTargetView(rtv, zero, 0, nullptr);
        transition(reset_list, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
        CHECK(submit(device.Get(), queue.Get(), reset_list));
        D3D12_CONSTANT_BUFFER_VIEW_DESC overlap_cbv{
            exact_cb_slab->GetGPUVirtualAddress() + slice_bytes, UINT(slice_bytes)};
        device->CreateConstantBufferView(&overlap_cbv, table_cpu(13));
        // run 2: re-execute the exact same closed lists -> must refuse cross-list hoist and preserve pre-copy pixels
        CHECK(c == CrossEclHoistReexecute ? run_one_by_one(2, ran) : run(2, ran));
      } else {
        CHECK(run(2, ran));
      }
      if (c == ArraySliceOverlap) {
        for (UINT s = 0; s < array_slices; s++) {
          CHECK(forget(readback.Get()));
          CHECK(begin(2));
          auto back = lists[2].Get();
          transition(back, array_tex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
          D3D12_TEXTURE_COPY_LOCATION src{array_tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          src.SubresourceIndex = s;
          D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
          dst.PlacedFootprint = footprint;
          back->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
          transition(back, array_tex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
          CHECK(submit(device.Get(), queue.Get(), back));
          BYTE *mapped;
          CHECK(readback->Map(0, nullptr, (void **)&mapped));
          const UINT want = s == 2 ? value + 200 : value + 1 + s;
          UINT wrong = 0, got_first = 0;
          for (UINT e = 0; e < elements; e++) {
            UINT got, x = e % size, y = e / size;
            memcpy(&got, mapped + y * footprint.Footprint.RowPitch + x * sizeof(UINT), sizeof(UINT));
            if (got != want && !wrong++)
              got_first = got;
          }
          readback->Unmap(0, nullptr);
          expect(!wrong, "repeat %u slice %u: %u of %u wrong, the first %u, want %u", r, s, wrong, elements, got_first,
                 want);
        }
        continue;
      }
      CHECK(forget(readback.Get()));
      CHECK(begin(2));
      auto back = lists[2].Get();
      const bool reads_color = c == Draw || c == CallsDispatchThenDraw || c == CallsReadThenWrite || c >= MidPassUpload;
      if (reads_color) {
        ID3D12Resource *src_tex = c == CrossListBarrierReadAfterWrite ? color_alt.Get()
                                  : c == CrossEclImplicitCommonAcquire ? color_simul.Get()
                                                                       : color.Get();
        const bool color_was_common =
            c == CrossListRestStateAndHoist || c == CrossListHoistConflict || c == CrossListHoistReexecute ||
            c == CrossListImmediateHoistBridge || c == CrossListImmediateHoistConflict ||
            c == CrossEclSingleListHoistMerge || c == CrossEclHoistConflict || c == CrossEclImplicitCommonAcquire ||
            c == CrossEclHoistReexecute;
        transition(back, src_tex,
                   color_was_common ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{src_tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = footprint;
        back->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(back, src_tex, D3D12_RESOURCE_STATE_COPY_SOURCE,
                   c == CrossEclImplicitCommonAcquire ? D3D12_RESOURCE_STATE_COMMON
                                                      : D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (c == CrossListRestStateAndHoist || c == CrossListImmediateHoistBridge || c == CrossEclSingleListHoistMerge)
          transition(back, depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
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
        else if (c == DsvToggleDsvFirst)
          want = x < size / 2 ? (y < size / 2 ? value + 2 : value + 1) : (y < size / 2 ? value + 3 : value + 4);
        else if (c == DsvToggleNoDsvFirst)
          want = x < size / 2 ? (y < size / 2 ? value + 2 : value + 3) : (y < size / 2 ? value + 4 : value + 1);
        else if (c == DsvPromotionFailClosed)
          want = (x < size / 2 && y < size / 2) ? value + 2 : value + 1;
        else if (c == DsvSwitchDepthBounds)
          want = x < size / 2 ? value + 1 : (y < size / 2 ? 0u : value + 2);
        else if (c == TrailingUploadPlacedGranule || c == TrailingUploadExactTableCBV ||
                 c == TrailingUploadExactTableV11Static || c == TrailingUploadExactTableSRV)
          want = x < size / 2 ? value + 1 : value + 20;
        else if (c == TrailingUploadPlacedAliasConflict || c == TrailingUploadExactTableLateOverlap ||
                 c == TrailingUploadExactTableReexecute || c == TrailingUploadExactTableV11Conflict ||
                 c == TrailingUploadExactTableSRVLateOverlap)
          want = x < size / 2 ? value + 1 : value + 99;
        else if (c == TrailingUploadPerCopySplit || c == TrailingUploadNonStickySplit)
          want = x < size / 2 ? value + 1 : (y < size / 2 ? value + 99 : value + 20);
        else if (c == CrossListRestStateAndHoist || c == CrossListImmediateHoistBridge ||
                 c == CrossEclSingleListHoistMerge)
          want = x < size / 3 ? value + 1 : (x < (2 * size) / 3 ? value + 2 : value + 3);
        else if (c == CrossListHoistConflict || c == CrossListHoistReexecute || c == CrossListImmediateHoistConflict ||
                 c == RootCbvReflectionClampSlab || c == CrossEclHoistConflict || c == CrossEclImplicitCommonAcquire ||
                 c == CrossEclHoistReexecute)
          want = x < size / 2 ? value + 1 : value + 2;
        else if (c == RootCbvReflectionClampConflict)
          want = x < size / 2 ? value + 1 : value + 99;
        else if (c == InterleavedTableSlicesCoalesce)
          want = x < size / 2 ? value + 1 : value + 20;
        else if (c == CrossListBarrierReadAfterWrite)
          want = value + 1;
        auto offset = reads_color ? y * footprint.Footprint.RowPitch + x * sizeof(UINT) : e * sizeof(UINT);
        memcpy(&got, mapped + offset, sizeof(UINT));
        if (got != want && !wrong++)
          got_first = got, want_first = want;
      }
      readback->Unmap(0, nullptr);
      expect(!wrong, "repeat %u: %u of %u wrong, the first %u, want %u", r, wrong, elements, got_first, want_first);
      if (c == DsvToggleDsvFirst || c == DsvToggleNoDsvFirst || c == DsvPromotionFailClosed) {
        ID3D12Resource *depth_src = c == DsvPromotionFailClosed ? small_depth.Get() : depth.Get();
        const auto &dfp = c == DsvPromotionFailClosed ? small_depth_footprint : depth_footprint;
        const UINT dw = c == DsvPromotionFailClosed ? size / 2 : size;
        const UINT dh = dw;
        CHECK(forget(readback.Get()));
        CHECK(begin(2));
        auto dback = lists[2].Get();
        transition(dback, depth_src, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dsrc{depth_src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION ddst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        ddst.PlacedFootprint = dfp;
        dback->CopyTextureRegion(&ddst, 0, 0, 0, &dsrc, nullptr);
        transition(dback, depth_src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        CHECK(submit(device.Get(), queue.Get(), dback));
        BYTE *dmapped;
        CHECK(readback->Map(0, nullptr, (void **)&dmapped));
        UINT dwrong = 0;
        float dgot_first = 0.0f, dwant_first = 0.0f;
        for (UINT y = 0; y < dh; y++) {
          for (UINT x = 0; x < dw; x++) {
            float got = 0.0f;
            memcpy(&got, dmapped + y * dfp.Footprint.RowPitch + x * sizeof(float), sizeof(float));
            float want = 0.5f;
            if (c != DsvPromotionFailClosed)
              want = x < size / 2 ? 0.5f : (y < size / 2 ? 0.25f : 1.0f);
            if (got != want && !dwrong++)
              dgot_first = got, dwant_first = want;
          }
        }
        readback->Unmap(0, nullptr);
        expect(!dwrong, "repeat %u depth: %u of %u wrong, the first %g, want %g", r, dwrong, dw * dh, dgot_first,
               dwant_first);
      }
      if (c == CrossListRestStateAndHoist || c == CrossListHoistConflict || c == CrossListImmediateHoistBridge ||
          c == CrossListImmediateHoistConflict || c == CrossEclSingleListHoistMerge || c == CrossEclHoistConflict ||
          c == CrossEclImplicitCommonAcquire) {
        CHECK(forget(readback.Get()));
        CHECK(begin(2));
        auto bback = lists[2].Get();
        const bool reads_dsts = c == CrossListRestStateAndHoist || c == CrossListImmediateHoistBridge ||
                                c == CrossEclSingleListHoistMerge || c == CrossEclImplicitCommonAcquire;
        const UINT dst_count = c == CrossEclImplicitCommonAcquire ? 2 : 3;
        if (reads_dsts) {
          for (UINT k = 0; k < dst_count; k++) {
            transition(bback, cross_dst[k].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                       D3D12_RESOURCE_STATE_COPY_SOURCE);
            bback->CopyBufferRegion(readback.Get(), k * slice_bytes, cross_dst[k].Get(), 0, slice_bytes);
            transition(bback, cross_dst[k].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                       D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
          }
        } else {
          transition(bback, cross_vb[0].Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
          bback->CopyBufferRegion(readback.Get(), 0, cross_vb[0].Get(), 0, slice_bytes);
          transition(bback, cross_vb[0].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        }
        CHECK(submit(device.Get(), queue.Get(), bback));
        BYTE *bmapped;
        CHECK(readback->Map(0, nullptr, (void **)&bmapped));
        if (reads_dsts) {
          for (UINT k = 0; k < dst_count; k++) {
            UINT got = 0;
            memcpy(&got, bmapped + k * slice_bytes, sizeof(got));
            expect(got == value + 21 + k, "repeat %u hoisted dst %u: got %u, want %u", r, k, got, value + 21 + k);
          }
        } else {
          UINT got = 0;
          memcpy(&got, bmapped, sizeof(got));
          expect(got == value + 99, "repeat %u post-copy vb: got %u, want %u", r, got, value + 99);
        }
        readback->Unmap(0, nullptr);
      }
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
          bool requires_batch_continue = false;
        };
        const bool batch_continue_on = env_string("MULLION_D3D12_BATCH_SUBMIT") != "0" &&
                                       env_string("MULLION_D3D12_BATCH_CONTINUE_PASS") != "0";
        const TraceCheck checks[] = {
            {"trace-coalesce", 1},
            {"trace-coalesce-conflict", 5},
            {"trace-root-cbv", 1},
            {"trace-root-cbv-conflict", 4},
            {"trace-v11-static-table", 1},
            {"trace-v10-table", 1},
            {"trace-v10-late-cbv", 2},
            {"trace-v10-reexecute", 3},
            {"trace-dsv-toggle-dsv-first", 1},
            {"trace-dsv-toggle-no-dsv-first", 1},
            {"trace-dsv-promotion-fail-closed", 2},
            {"trace-placed-granule", 1},
            {"trace-placed-alias-conflict", 2},
            {"trace-exact-table-cbv", 1},
            {"trace-exact-table-late-overlap", 2},
            {"trace-exact-table-reexecute", 3},
            {"trace-exact-table-v11-static", 1},
            {"trace-exact-table-v11-conflict", 2},
            {"trace-exact-table-srv", 1},
            {"trace-exact-table-srv-late-overlap", 2},
            {"trace-per-copy-split", 2},
            {"trace-cross-list-rest-hoist", 1},
            {"trace-cross-list-hoist-conflict", 2},
            {"trace-cross-list-barrier-srv", 2},
            {"trace-cross-list-hoist-reexecute", 3},
            {"trace-root-cbv-reflection-slab", 1},
            {"trace-root-cbv-reflection-conflict", 2},
            {"trace-interleaved-table-slices", 1},
            {"trace-non-sticky-split", 2},
            {"trace-cross-list-immediate-bridge", 1},
            {"trace-cross-list-immediate-conflict", 2},
            {"trace-cross-ecl-hoist-merge", 1, true},
            {"trace-cross-ecl-hoist-conflict", 2, true},
            {"trace-cross-ecl-implicit-common", 1, true},
            {"trace-cross-ecl-hoist-reexecute", 3, true},
        };
        for (const auto &tc : checks) {
          if (tc.requires_batch_continue && !batch_continue_on)
            continue;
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
            if (!strcmp(tc.arg, "trace-non-sticky-split")) {
              expect(log.find("hoist_trace") != std::string::npos, "hoist_trace line missing under MULLION_TRACE_PASS=heavy");
              expect(log.find("def=1") != std::string::npos || log.find("imm=1") != std::string::npos,
                     "expected independent copy after refused copy to hoist");
              expect(log.find("r_tail=1") != std::string::npos, "expected WAW tail copy to record r_tail=1");
            }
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
