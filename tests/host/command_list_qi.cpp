#include <cassert>
#include <cstdint>
#include <initializer_list>

static unsigned comparisons;
struct Guid {
  uint64_t low, high;

  bool operator==(const Guid &other) const {
    ++comparisons;
    return low == other.low && high == other.high;
  }
};
using REFIID = const Guid &;
namespace iid {
constexpr Guid IUnknown{1, 1}, ID3D12Object{2, 2}, ID3D12DeviceChild{3, 3}, ID3D12CommandList{4, 4},
    ID3D12GraphicsCommandList{5, 5}, ID3D12GraphicsCommandList1{6, 6}, ID3D12GraphicsCommandList2{7, 7},
    ID3D12GraphicsCommandList3{8, 8}, ID3D12GraphicsCommandList4{9, 9}, ID3D12GraphicsCommandList5{10, 10},
    ID3D12GraphicsCommandList6{11, 11}, ID3D12GraphicsCommandList7{12, 12}, ID3D12GraphicsCommandList8{13, 13},
    ID3D12GraphicsCommandList9{14, 14}, IMTLD3D12CommandListExt{15, 15};
}
#define __uuidof(type) iid::type
#define WARN(...)
#define FAIL(hr) (hr)
enum { S_OK, E_POINTER, E_NOINTERFACE };
struct IMTLD3D12CommandListExt {};

struct MTLD3D12DeviceChild {
  unsigned refs = 1, fallbacks = 0;
  void AddRef() { ++refs; }
  unsigned Release() { return --refs; }
  int QueryInterface(REFIID, void **out) {
    assert(!*out);
    ++fallbacks;
    return E_NOINTERFACE;
  }
};

struct List : MTLD3D12DeviceChild {
  IMTLD3D12CommandListExt upscale_ext_;
  bool logQueryInterfaceError(REFIID, REFIID) { return false; }
  List *ref(List *list) {
    list->AddRef();
    return list;
  }

  int
#include "query.inc"
};

int
main() {
  List list;
  assert(list.QueryInterface(iid::ID3D12GraphicsCommandList, nullptr) == E_POINTER);
  assert(list.refs == 1 && list.fallbacks == 0);

  auto check = [&](Guid id, void *expected, unsigned checks = 0) {
    void *out = nullptr;
    comparisons = 0;
    assert(list.QueryInterface(id, &out) == S_OK);
    assert(!checks || comparisons == checks);
    assert(out == expected && list.refs == 2 && list.fallbacks == 0);
    assert(list.Release() == 1);
  };

  check(iid::ID3D12GraphicsCommandList, &list, 1);
  check(iid::ID3D12GraphicsCommandList6, &list, 2);
  check(iid::IMTLD3D12CommandListExt, &list.upscale_ext_);
  for (Guid id : {iid::IUnknown, iid::ID3D12Object, iid::ID3D12DeviceChild, iid::ID3D12CommandList,
                  iid::ID3D12GraphicsCommandList1, iid::ID3D12GraphicsCommandList2, iid::ID3D12GraphicsCommandList3,
                  iid::ID3D12GraphicsCommandList4, iid::ID3D12GraphicsCommandList5, iid::ID3D12GraphicsCommandList7,
                  iid::ID3D12GraphicsCommandList8, iid::ID3D12GraphicsCommandList9})
    check(id, &list);

  for (Guid unknown : {Guid{5, 6}, Guid{10, 11}}) {
    void *out = &list;
    list.fallbacks = 0;
    assert(list.QueryInterface(unknown, &out) == E_NOINTERFACE);
    assert(!out && list.refs == 1 && list.fallbacks == 1);
  }
}
