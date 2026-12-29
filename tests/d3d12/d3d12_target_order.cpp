// contract: a committed render target or depth buffer made without D3D12_HEAP_FLAG_CREATE_NOT_ZEROED starts zeroed
// ("By default, committed resources and heaps are almost always zeroed upon creation", D3D12_HEAP_FLAGS), and what is
// written to it after that stays: the zeros come before all work on the texture, in the order the queue executes
// command lists (ID3D12CommandQueue::ExecuteCommandLists), which need not be the order they were recorded in. a list
// that is never executed does nothing. three cases, each on a texture made after one of the same description, full of
// other values, was released, whose memory a driver may give it:
// - a list that reads the texture is recorded before the list that clears it, and executed after: it reads the clear
// - a list that reads the texture is recorded and dropped, then one recorded after it is executed: it reads zeros
// - one list clears one plane, or one mip, and reads both: the cleared one holds its clear, the other zeros
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_heap_flags
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-executecommandlists
#include "d3d12_test.hpp"

static constexpr UINT width = 512, height = 256, subs = 2, rounds = 4;
static const float old_color[4] = {1, 1, 0, 1}, new_color[4] = {0, 1, 1, 0};
static constexpr UINT old_stencil = 0xff, new_stencil = 0x5a;

int
main() {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1}, dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), dsv = dsvs->GetCPUDescriptorHandleForHeapStart();

  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  const char *cases[] = {"recorded before the clear, executed after it", "after a list never executed",
                         "one of two subresources cleared"};
  // a color target of two mips, and a depth buffer, whose stencil is its second subresource
  for (const bool is_depth : {false, true}) {
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, UINT16(is_depth ? 1 : 2),
                                   is_depth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                   is_depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                                            : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    const auto state = is_depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[subs];
    UINT64 total;
    device->GetCopyableFootprints(&desc, 0, subs, 0, footprints, nullptr, nullptr, &total);
    // clears a subresource to the old or the new value
    auto clear = [&](ID3D12GraphicsCommandList *list, ID3D12Resource *texture, UINT sub, bool fresh) {
      if (is_depth) {
        device->CreateDepthStencilView(texture, nullptr, dsv);
        list->ClearDepthStencilView(dsv, sub ? D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAG_DEPTH, fresh ? 0.5f : 1,
                                    fresh ? new_stencil : old_stencil, 0, nullptr);
      } else {
        D3D12_RENDER_TARGET_VIEW_DESC view{desc.Format, D3D12_RTV_DIMENSION_TEXTURE2D};
        view.Texture2D.MipSlice = sub;
        device->CreateRenderTargetView(texture, &view, rtv);
        list->ClearRenderTargetView(rtv, fresh ? new_color : old_color, 0, nullptr);
      }
    };
    auto read = [&](ID3D12GraphicsCommandList *list, ID3D12Resource *texture, ID3D12Resource *readback) {
      transition(list, texture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
      for (UINT sub = 0; sub < subs; sub++) {
        D3D12_TEXTURE_COPY_LOCATION dst{readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
            src{texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.PlacedFootprint = footprints[sub];
        src.SubresourceIndex = sub;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      }
      transition(list, texture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    };
    auto make = [&](ComPtr<ID3D12Resource> &texture) {
      return device->CreateCommittedResource(
          &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&texture)
      );
    };
    for (UINT round = 0; round < rounds; round++)
      for (UINT which = 0; which < std::size(cases); which++) {
        step("%s, %s, round %u", is_depth ? "depth buffer" : "render target", cases[which], round);
        ComPtr<ID3D12CommandAllocator> allocators[2];
        ComPtr<ID3D12GraphicsCommandList> lists[2];
        for (UINT i = 0; i < 2; i++) {
          CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[i])));
          CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].Get(), nullptr,
                                          IID_PPV_ARGS(&lists[i])));
        }
        {
          ComPtr<ID3D12Resource> released;
          CHECK(make(released));
          for (UINT sub = 0; sub < subs; sub++)
            clear(lists[0].Get(), released.Get(), sub, false);
          CHECK(submit(device.Get(), queue.Get(), lists[0].Get()));
          CHECK(allocators[0]->Reset());
          CHECK(lists[0]->Reset(allocators[0].Get(), nullptr));
        }
        ComPtr<ID3D12Resource> texture;
        CHECK(make(texture));
        auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
        CHECK(forget(readback.Get()));
        // what each subresource is cleared to before it is read, if it is
        bool cleared[subs] = {};
        if (which < 2)
          read(lists[0].Get(), texture.Get(), readback.Get());
        if (which == 0) {
          for (UINT sub = 0; sub < subs; sub++)
            clear(lists[1].Get(), texture.Get(), sub, cleared[sub] = true);
          CHECK(submit(device.Get(), queue.Get(), lists[1].Get()));
          CHECK(submit(device.Get(), queue.Get(), lists[0].Get()));
        } else {
          CHECK(lists[0]->Close());
          if (which == 2) {
            const UINT sub = round % subs;
            clear(lists[1].Get(), texture.Get(), sub, cleared[sub] = true);
          }
          read(lists[1].Get(), texture.Get(), readback.Get());
          CHECK(submit(device.Get(), queue.Get(), lists[1].Get()));
        }
        const uint8_t *bytes;
        CHECK(readback->Map(0, nullptr, (void **)&bytes));
        for (UINT sub = 0; sub < subs; sub++) {
          const auto &fp = footprints[sub];
          const bool stencil = is_depth && sub;
          const float half = 0.5f;
          uint32_t want = 0, wrong = 0, first = 0;
          if (cleared[sub] && stencil)
            want = new_stencil;
          else if (cleared[sub] && is_depth)
            memcpy(&want, &half, 4);
          else if (cleared[sub])
            want = 0x00ffff00; // new_color as RGBA8
          for (UINT y = 0; y < fp.Footprint.Height; y++)
            for (UINT x = 0; x < fp.Footprint.Width; x++) {
              uint32_t got = 0;
              memcpy(&got, bytes + fp.Offset + y * fp.Footprint.RowPitch + x * (stencil ? 1 : 4), stencil ? 1 : 4);
              if (got != want && !wrong++)
                first = got;
            }
          expect(!wrong, "subresource %u: %u texels wrong, the first is %08x, want %08x", sub, wrong, first, want);
        }
        readback->Unmap(0, nullptr);
      }
  }
  return verdict();
}
