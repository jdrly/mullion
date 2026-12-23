// contract: TRANSFER says what ended a render pass while recording. WriteBufferImmediate's markers count as `marker`,
// once for the markers that wait together, and copies and DEFAULT writes as `copy`; with the markers off nothing ends.
// `region` has the region copies the program records, and not one that a CopyResource or a resolve is made of. the
// command list's own functions, copied out by pass_reasons.sh
#include "../../src/mullion/mullion_transfer_stats.hpp"
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <span>
#include <utility>

using namespace mullion;

const bool mullion::stats::on = true;

static unsigned failures = 0;

static void
equal(const std::string &what, const transfer::Recording &got, uint64_t marker, uint64_t copy, uint64_t region) {
  if (got[transfer::Marker] == marker && got[transfer::CopyPass] == copy && got[transfer::Region] == region)
    return;
  failures++;
  std::printf("failed: %s: got marker=%llu copy=%llu region=%llu\n", what.c_str(),
              (unsigned long long)got[transfer::Marker], (unsigned long long)got[transfer::CopyPass],
              (unsigned long long)got[transfer::Region]);
}

#define STDMETHODCALLTYPE
#define DROP_IF_BUNDLED()
using UINT = unsigned;
using UINT64 = uint64_t;
using D3D12_GPU_VIRTUAL_ADDRESS = uint64_t;
using obj_handle_t = uint64_t;
constexpr int E_INVALIDARG = -1;
constexpr bool kRangesOn = false;
enum D3D12_WRITEBUFFERIMMEDIATE_MODE {
  D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT,
  D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN,
  D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT,
};
struct D3D12_WRITEBUFFERIMMEDIATE_PARAMETER {
  D3D12_GPU_VIRTUAL_ADDRESS Dest;
  UINT Value;
};

enum DXGI_FORMAT { DXGI_FORMAT_UNKNOWN };
enum D3D12_RESOLVE_MODE {
  D3D12_RESOLVE_MODE_AVERAGE,
  D3D12_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK,
  D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK,
};
enum D3D12_TEXTURE_COPY_TYPE { D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
struct ID3D12Resource;
struct D3D12_TEXTURE_COPY_LOCATION {
  ID3D12Resource *pResource;
  D3D12_TEXTURE_COPY_TYPE Type;
  struct {
    UINT SubresourceIndex;
  } index;
};
struct D3D12_RECT {
  long left, top, right, bottom;
};
struct D3D12_BOX {
  UINT left, top, front, right, bottom, back;
};

enum class EncoderType { Null, Render, Blit, Predicate };
enum { WMTBlitCommandNop, WMTBlitCommandCopyFromBufferToBuffer };
struct wmtcmd_base {
  int type;
  struct {
    void *ptr;
    void set(void *to) { ptr = to; }
  } next;
};
struct wmtcmd_blit_copy_from_buffer_to_buffer : wmtcmd_base {
  obj_handle_t src, dst;
  uint64_t src_offset, dst_offset, copy_length;
};
struct EncoderData {
  EncoderType type = EncoderType::Null;
  EncoderData *next = nullptr;
  virtual ~EncoderData() = default;
};
struct RenderEncoderData : EncoderData {
  bool tessellation = false;
};
struct BlitEncoderData : EncoderData {
  wmtcmd_blit_copy_from_buffer_to_buffer cmd_head{};
  wmtcmd_base *cmd_tail = nullptr;
};
struct PredicateEncoderData : EncoderData {
  void *skips = nullptr;
  EncoderData *end = nullptr;
};
using CountedPredicate = PredicateEncoderData;

struct Allocation {
  obj_handle_t handle;
  obj_handle_t buffer() { return handle; }
};
struct Buffer {
  Allocation allocation;
  Allocation *current() { return &allocation; }
};
struct Texture {
  unsigned sampleCount() { return 1; }
};
struct ID3D12Resource {};
struct MTLD3D12Resource : ID3D12Resource {
  Buffer *buffer;
  Texture *texture = nullptr;
  MTLD3D12Resource(Buffer *buffer) : buffer(buffer) {}
};

struct MTLD3D12CommandAllocatorImpl {
  std::deque<std::unique_ptr<EncoderData>> passes_;
  std::deque<wmtcmd_blit_copy_from_buffer_to_buffer> commands_;
  EncoderData first_, *encoder_current = nullptr, *encoder_last = &first_;
  size_t encoder_count_ = 0;
  transfer::Recording transfers_{};
  transfer::Event helper_reason_ = transfer::Misc;
  void *records_ = nullptr;
  obj_handle_t gpu_heap_buffer_ = 1;
  uint64_t heap_[64];

  void FinishTessellation(RenderEncoderData *) {}
  void RecordGPUHeap(void *, size_t, const char *) {}
  std::pair<void *, uint64_t> AllocateGPUHeap(size_t, size_t) { return {heap_, 0}; }
  template <typename Pass>
  Pass *
  AllocatePass() {
    passes_.push_back(std::make_unique<Pass>());
    encoder_current = passes_.back().get();
    return static_cast<Pass *>(encoder_current);
  }
  template <typename Command>
  Command &
  EncodeBlitCommand() {
    auto &command = commands_.emplace_back();
    static_cast<BlitEncoderData *>(encoder_current)->cmd_tail = &command;
    return command;
  }
  void
#include "invalidate.inc"
};

struct MTLD3D12GraphicsCommandListImpl {
  struct Device {
    bool immediate_markers = true;
  } device, *device_ = &device;
  struct : std::unique_ptr<MTLD3D12CommandAllocatorImpl> {
    using unique_ptr::operator=;
    MTLD3D12CommandAllocatorImpl *ptr() { return get(); }
  } allocator_;
  MTLD3D12GraphicsCommandListImpl() { allocator_ = std::make_unique<MTLD3D12CommandAllocatorImpl>(); }
  std::deque<int> discarded_;
  struct Region {
    int skips;
  } *predication_region_ = nullptr;
  int recording_error_ = 0;
  Allocation target{2};
  struct Hoisted {
    MTLD3D12GraphicsCommandListImpl *list;
  };

  Allocation *LookupBuffer(D3D12_GPU_VIRTUAL_ADDRESS va, uint64_t *offset) { return *offset = va, &target; }
  bool PreCopy(Hoisted &, ID3D12Resource *, UINT, ID3D12Resource *, UINT) { return PreBlit(transfer::CopyPass); }
  bool BufferCopyInRange(ID3D12Resource *, UINT64, ID3D12Resource *, UINT64, UINT64) { return true; }
  template <typename... Args> bool ViewInRange(Args...) { return true; }
  static constexpr int kImmediate = 0;

#include "predicated.inc"
  bool
#include "preblit.inc"
  void
#include "region.inc"
  void
#include "copy.inc"
  // the real one's reasons and count
  void
  CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION *, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION *,
                    const D3D12_BOX *) {
    PredicatedPasses predicated(this, transfer::CopyPass);
    PreBlit(transfer::CopyPass);
    CountRegion(predicated);
  }
  void
#include "resolve.inc"
  void
#include "immediate.inc"
#include "marker.inc"
  void
#include "markers.inc"
  void
#include "write.inc"

  // a render pass with work in it
  void
  Draw() {
    allocator_->InvalidateCurrentPass();
    allocator_->AllocatePass<RenderEncoderData>()->type = EncoderType::Render;
  }
};

int
main() {
  using List = MTLD3D12GraphicsCommandListImpl;
  const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER values[] = {{16, 1}, {20, 2}};
  const D3D12_WRITEBUFFERIMMEDIATE_MODE markers[] = {D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN,
                                                     D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT};
  Buffer upload{{3}}, vertices{{4}};
  MTLD3D12Resource from(&upload), to(&vertices);

  {
    List list;
    for (unsigned pass = 0; pass < 3; pass++) {
      list.Draw();
      list.WriteBufferImmediate(2, values, markers);
      list.WriteMarkers(); // ResourceBarrier's and Close's
    }
    equal("markers end a pass as markers", list.allocator_->transfers_, 3, 0, 0);
    if (list.allocator_->commands_.size() != 6)
      failures++, std::printf("failed: six markers are written, got %zu\n", list.allocator_->commands_.size());
  }
  {
    List list;
    list.device.immediate_markers = false;
    list.Draw();
    list.WriteBufferImmediate(2, values, markers);
    list.WriteMarkers();
    equal("markers left out end no pass", list.allocator_->transfers_, 0, 0, 0);
    list.WriteBufferImmediate(1, values, nullptr);
    equal("a DEFAULT write is still written, as a copy", list.allocator_->transfers_, 0, 1, 0);
  }
  {
    List list;
    list.Draw();
    list.CopyBufferRegion(&to, 0, &from, 0, 64);
    equal("a region copy counts", list.allocator_->transfers_, 0, 1, 1);
    list.CopyBufferRegion(&to, 64, &from, 64, 64);
    equal("and each one of a pass", list.allocator_->transfers_, 0, 1, 2);
    {
      List::PredicatedPasses outer(&list, transfer::CopyPass);
      list.CopyBufferRegion(&to, 0, &from, 0, 64);
    }
    equal("one that another call is made of doesn't", list.allocator_->transfers_, 0, 1, 2);
    Texture one, other;
    from.texture = &one, to.texture = &other;
    list.ResolveSubresourceRegion(&to, 0, 0, 0, &from, 0, nullptr, DXGI_FORMAT_UNKNOWN, D3D12_RESOLVE_MODE_AVERAGE);
    equal("a resolve of a source with one sample doesn't", list.allocator_->transfers_, 0, 1, 2);
    list.CopyTextureRegion(nullptr, 0, 0, 0, nullptr, nullptr);
    equal("and a copy after it does", list.allocator_->transfers_, 0, 1, 3);
  }

  std::printf(failures ? "%u failed\n" : "passed\n", failures);
  return failures ? 1 : 0;
}
