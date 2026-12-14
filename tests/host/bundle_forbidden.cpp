#include <atomic>
#include <cassert>
#include <functional>
#include <string>
#include <vector>

using UINT = unsigned;
enum { Direct, Compute, Copy, D3D12_COMMAND_LIST_TYPE_BUNDLE };
enum class DirtyState { Viewport, ScissorRect };
constexpr UINT D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE = 16;
using D3D12_VIEWPORT = int;
struct List;
using MTLD3D12GraphicsCommandListImpl = List;
using ID3D12GraphicsCommandList = List;

unsigned frame = 17;
unsigned PresentsSoFar() { return frame; }
std::vector<std::string> warnings;
void WARN(const char *prefix, const char *name, const char *field, unsigned value) {
  warnings.push_back(std::string(prefix) + name + field + std::to_string(value));
}

struct List {
  int type_;
  std::vector<std::function<void(List *)>> bundle_;
  std::vector<std::string> executed;
  UINT num_viewports = 0;
  D3D12_VIEWPORT viewports[16]{};
  struct {
    void set(DirtyState, DirtyState) {}
  } dirty_state_;

  void checkCall(std::string name, auto call) {
    auto before = warnings.size();
    call();
    if (Bundled()) {
      assert(executed.empty() && bundle_.empty());
      if (frame == 17) {
        assert(warnings.size() == before + 1);
        assert(warnings.back() == "MULLION-BUNDLE-DROPPED call=" + name + " frame=17");
        return;
      }
    } else {
      assert(executed == std::vector{name});
      executed.clear();
    }
    assert(warnings.size() == before);
  }

#include "list.inc"
};

int main() {
  List draws{D3D12_COMMAND_LIST_TYPE_BUNDLE};
  draws.DrawInstanced(3, 1, 0, 0);
  draws.SetGraphicsRoot32BitConstant(0, 9, 0);
  draws.Dispatch(1, 1, 1);
  assert(draws.bundle_.size() == 3 && draws.executed.empty() && warnings.empty());
  for (int type : {Direct, Compute, Copy}) {
    List list{type};
    list.check();
    assert(list.bundle_.empty());
  }
  D3D12_VIEWPORT viewport = 7;
  List direct{Direct};
  direct.RSSetViewports(1, &viewport);
  assert(direct.num_viewports == 1 && direct.viewports[0] == viewport);
  direct.ExecuteBundle(&draws);
  assert((direct.executed == std::vector<std::string>{"DrawInstanced", "SetGraphicsRoot32BitConstant", "Dispatch"}));
  assert(warnings.empty());
  for (; frame <= 18; ++frame) {
    List bundle{D3D12_COMMAND_LIST_TYPE_BUNDLE};
    bundle.RSSetViewports(1, &viewport);
    assert(bundle.num_viewports == 0 && bundle.viewports[0] == 0);
    bundle.ExecuteBundle(&draws);
    assert(bundle.bundle_.empty());
    bundle.check();
    assert(warnings.size() == 34);
    assert(warnings[0] == "MULLION-BUNDLE-DROPPED call=RSSetViewports frame=17");
    assert(warnings[1] == "MULLION-BUNDLE-DROPPED call=ExecuteBundle frame=17");
  }
}
