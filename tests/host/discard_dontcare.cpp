#include "../../src/mullion/mullion_transfer_stats.hpp"
#include "../../src/util/util_switch.hpp"
#include <cassert>
#include <cstdlib>

using namespace mullion;
using UINT = unsigned;
#define STDMETHODCALLTYPE

std::string
mullion::env::getEnvVar(const char *name) {
  auto value = std::getenv(name);
  return value ? value : "";
}

const bool mullion::stats::on = env::getEnvVar("MULLION_STATS") == "1";

namespace Logger {
int lines = 0;
void info(std::string message) {
  assert(message == "Mullion: discards=1");
  ++lines;
}
}
#include "switch.inc"

enum class EncoderType { Render, Clear, Blit, Compute };
enum Load { WMTLoadActionLoad, WMTLoadActionDontCare };
enum Store { WMTStoreActionStore, WMTStoreActionDontCare, WMTStoreActionStoreAndMultisampleResolve,
             WMTStoreActionMultisampleResolve };
struct TextureAllocation {};
struct View { UINT mip_start = 0, mip_end = 1, array_start = 0, array_end = 1; };
struct Texture {
  TextureAllocation allocation;
  View fullView;
  UINT planes = 3, slices = 1;
  UINT pixelFormat() { return planes; }
  UINT depth() { return slices; }
  TextureAllocation *current() { return &allocation; }
};
UINT DepthStencilPlanarFlags(UINT format) { return format; }
struct MTL_RENDER_TARGET_DESC {
  struct Texture *Texture;
  struct View View;
  UINT DepthPlane = 0, RenderTargetArrayLength = 1;
};
struct TextureView { TextureAllocation *allocation; };
using TextureViewRef = TextureView *;
struct Attachment {
  TextureViewRef attachment = nullptr;
  Store store_action = WMTStoreActionStore;
  Load load_action = WMTLoadActionLoad;
};
struct EncoderData { EncoderType type = EncoderType::Render; };
struct RenderEncoderData : EncoderData { Attachment colors[2], depth, stencil; };
struct Allocator {
  EncoderData *encoder_last = nullptr, *encoder_current = nullptr;
  transfer::Recording transfers_{};
  void InvalidateCurrentPass() {
    encoder_last = std::exchange(encoder_current, nullptr);
    if (stats::on)
      ++transfers_[transfer::Misc];
  }
};

enum { D3D12_RESOURCE_DIMENSION_BUFFER, D3D12_RESOURCE_DIMENSION_TEXTURE3D, Texture2D };
enum { D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET = 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL = 2 };
struct D3D12_DISCARD_REGION {
  UINT FirstSubresource, NumSubresources, NumRects = 0;
  struct Rect { int left, top, right, bottom; } *pRects = nullptr;
};
struct MTLD3D12Resource {
  struct {
    UINT Dimension = Texture2D, DepthOrArraySize = 2, MipLevels = 2, Format = 1, Width = 8, Height = 8;
    UINT Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  } desc;
  auto GetDesc() { return desc; }
  struct : Texture {
    Texture *ptr() { return this; }
    explicit operator bool() const { return true; }
  } texture;
};
using ID3D12Resource = MTLD3D12Resource;
struct MTL_DXGI_FORMAT_DESC { UINT PlanarCount; };
bool MTLQueryDXGIFormat(int, UINT planes, MTL_DXGI_FORMAT_DESC &format) {
  format.PlanarCount = planes;
  return true;
}
bool SUCCEEDED(bool ok) { return ok; }

enum { D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD, D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE,
       D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS };
enum { D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD, D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE,
       D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE };
enum { D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS = 2, D3D12_RENDER_PASS_FLAG_RESUMING_PASS = 4 };
namespace sdk {
enum { D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE_LOCAL_SRV = 4,
       D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE_LOCAL_UAV };
}
struct D3D12_RENDER_PASS_BEGINNING_ACCESS { UINT Type; };
struct D3D12_RENDER_PASS_ENDING_ACCESS { UINT Type; struct { bool PreserveResolveSource; } Resolve{}; };
struct Target {
  D3D12_RENDER_PASS_BEGINNING_ACCESS BeginningAccess{};
  D3D12_RENDER_PASS_ENDING_ACCESS EndingAccess{};
};
struct DepthStencil {
  D3D12_RENDER_PASS_BEGINNING_ACCESS DepthBeginningAccess{}, StencilBeginningAccess{};
  D3D12_RENDER_PASS_ENDING_ACCESS DepthEndingAccess{}, StencilEndingAccess{};
};

struct List {
  Allocator state, *allocator_ = &state;
  List *device_ = this;
  int GetMTLDevice() { return 0; }
  bool Bundled() { return false; }
  MTLD3D12Resource resource;
  TextureView view{resource.texture.current()};
  MTL_RENDER_TARGET_DESC rtvs[1]{{&resource.texture}}, dsv{&resource.texture};
#include "list.inc"
  Load load() {
    Attachment rt{&view};
#include "load.inc"
    return rt.load_action;
  }
  void begin(Target *pRenderTargets, DepthStencil *pDepthStencil = nullptr, UINT Flags = 0) {
    UINT NumRenderTargets = pRenderTargets != nullptr;
    bool depth_stencil = pDepthStencil != nullptr;
#include "begin.inc"
  }
  void end() {
#include "end.inc"
  }
};

static void
regions(bool enabled) {
  List list;
  RenderEncoderData pass;
  pass.colors[0].attachment = &list.view;
  Texture sibling;
  TextureView other{sibling.current()};
  pass.colors[1].attachment = &other;
  list.state.encoder_current = &pass;
  D3D12_DISCARD_REGION::Rect rect{0, 0, 8, 8};
  D3D12_DISCARD_REGION regions[] = {{0, 3}, {1, 4}, {0, 4, 1, &rect}};
  for (auto &region : regions) {
    list.DiscardResource(&list.resource, &region);
    assert(list.state.encoder_current == &pass && list.load() == WMTLoadActionLoad);
  }
  rect.right = 4;
  list.DiscardResource(&list.resource, &regions[2]);
  assert(list.state.encoder_current == &pass && list.load() == WMTLoadActionLoad);
  D3D12_DISCARD_REGION whole{0, 4};
  list.DiscardResource(&list.resource, &whole);
  assert(list.state.encoder_current == (enabled ? nullptr : &pass));
  assert(pass.colors[0].store_action == (enabled ? WMTStoreActionDontCare : WMTStoreActionStore));
  assert(pass.colors[1].store_action == WMTStoreActionStore);
  assert(list.load() == (enabled ? WMTLoadActionDontCare : WMTLoadActionLoad));
  transfer::Recording expected{};
  if (stats::on) {
    expected[transfer::Discards] = expected[transfer::RT] = 5;
    expected[transfer::Full] = 2;
    expected[transfer::Partial] = 3;
    expected[transfer::Misc] = enabled;
  }
  assert(list.state.transfers_ == expected);
}

static void
planes(bool enabled) {
  for (unsigned preserve = 0; preserve < 4; ++preserve) {
    List list;
    list.resource.desc.Format = 2;
    D3D12_DISCARD_REGION one_plane{0, 4};
    list.DiscardResource(&list.resource, &one_plane);
    assert(list.load() == WMTLoadActionLoad);
    DepthStencil ds;
    if (preserve & 1) {
      ds.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
      ds.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
    }
    if (preserve & 2) {
      ds.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
      ds.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
    }
    list.begin(nullptr, &ds);
    bool discard = enabled && !preserve;
    assert(list.load() == (discard ? WMTLoadActionDontCare : WMTLoadActionLoad));
    RenderEncoderData pass;
    pass.depth.attachment = pass.stencil.attachment = &list.view;
    list.state.encoder_current = &pass;
    list.end();
    assert(pass.depth.store_action == (discard ? WMTStoreActionDontCare : WMTStoreActionStore));
    assert(pass.stencil.store_action == pass.depth.store_action);
  }
}

static void
views(bool enabled) {
  enum Case { Whole, Slice, Mip, PartialDepth, Offset, Suspend, Resume };
  for (auto test : {Whole, Slice, Mip, PartialDepth, Offset, Suspend, Resume}) {
    List list;
    Target target;
    auto &texture = list.resource.texture;
    if (test == Slice)
      texture.fullView.array_end = 2;
    if (test == Mip)
      texture.fullView.mip_end = 2;
    if (test == PartialDepth)
      texture.slices = 2;
    if (test == Offset)
      list.rtvs[0].DepthPlane = 1;
    UINT flags = test == Suspend ? D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS :
                 test == Resume ? D3D12_RENDER_PASS_FLAG_RESUMING_PASS : 0;
    list.begin(&target, nullptr, flags);
    bool discard = enabled && test == Whole;
    assert(list.load() == (discard ? WMTLoadActionDontCare : WMTLoadActionLoad));
    RenderEncoderData pass;
    pass.colors[0].attachment = pass.colors[1].attachment = &list.view;
    list.state.encoder_last = &pass;
    list.end();
    for (auto &color : pass.colors)
      assert(color.store_action == (discard ? WMTStoreActionDontCare : WMTStoreActionStore));
  }
}

int
main(int argc, char **argv) {
  assert(argc == 2);
  bool enabled = *argv[1] == '1';
  regions(enabled);
  planes(enabled);
  views(enabled);
  for (auto type : {EncoderType::Clear, EncoderType::Blit, EncoderType::Render}) {
    List list;
    list.DiscardResource(&list.resource, nullptr);
    assert(list.load() == (enabled ? WMTLoadActionDontCare : WMTLoadActionLoad));
    RenderEncoderData between;
    between.type = type;
    if (type == EncoderType::Blit)
      list.state.encoder_current = &between;
    else
      list.state.encoder_last = &between;
    assert(list.load() == WMTLoadActionLoad);
  }
  for (bool preserve : {false, true}) {
    List list;
    Target target{{D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE},
                  {D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE, {preserve}}};
    list.begin(&target);
    assert(list.load() == WMTLoadActionLoad);
    RenderEncoderData pass;
    pass.colors[0] = {&list.view, WMTStoreActionStoreAndMultisampleResolve};
    list.state.encoder_last = &pass;
    list.end();
    assert(pass.colors[0].store_action == (enabled && !preserve ? WMTStoreActionMultisampleResolve
                                                               : WMTStoreActionStoreAndMultisampleResolve));
  }
  assert(Logger::lines == int(enabled));
}
