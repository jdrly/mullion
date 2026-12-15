#include "../../src/util/util_switch.hpp"
#include <cassert>
#include <cstdlib>
#include <span>

using namespace mullion;

std::string
mullion::env::getEnvVar(const char *name) {
  auto value = std::getenv(name);
  return value ? value : "";
}

#include "switch.inc"

static unsigned logs;
namespace Logger {
void
info(const std::string &message) {
  assert(message == "Mullion: skipReadBarriers=1");
  logs++;
}
}

enum {
  D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
  D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
  D3D12_RESOURCE_BARRIER_TYPE_UAV,
};
enum {
  D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY = 1,
  D3D12_RESOURCE_BARRIER_FLAG_END_ONLY = 2,
  D3D12_RESOURCE_STATE_COMMON = 0,
  D3D12_RESOURCE_STATE_PRESENT = 0,
  D3D12_RESOURCE_STATE_RENDER_TARGET = 4,
  D3D12_RESOURCE_STATE_UNORDERED_ACCESS = 8,
  D3D12_RESOURCE_STATE_DEPTH_WRITE = 0x10,
  D3D12_RESOURCE_STATE_DEPTH_READ = 0x20,
  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE = 0x40,
  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE = 0x80,
  D3D12_RESOURCE_STATE_STREAM_OUT = 0x100,
  D3D12_RESOURCE_STATE_COPY_DEST = 0x400,
  D3D12_RESOURCE_STATE_RESOLVE_DEST = 0x1000,
  D3D12_RESOURCE_STATE_RESOLVE_SOURCE = 0x2000,
  D3D12_RESOURCE_STATE_GENERIC_READ = 0xac3,
  D3D12_RESOURCE_STATE_VIDEO_DECODE_READ = 0x10000,
  D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE = 0x20000,
  D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ = 0x40000,
  D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE = 0x80000,
  D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ = 0x200000,
  D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE = 0x400000,
  D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE = 0x800000,
  D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE = 0x1000000,
};

struct Barrier {
  int Type, Flags;
  struct {
    int StateBefore, StateAfter;
  } Transition;
};

enum Result { Skip, SkipWithVertexWait, Pixels, Vertices };

static Result
order(std::initializer_list<Barrier> batch) {
  auto barriers = batch.begin();
  auto Count = batch.size();
  bool vertex_order_ = false;
  Result result = Skip;
  auto OrderingPoint = [&](bool vertices) {
    assert(result == Skip);
    result = vertices ? Vertices : Pixels;
  };
#include "order.inc"
  return vertex_order_ ? SkipWithVertexWait : result;
}

int
main(int argc, char **) {
  bool enabled = argc == 2;
  constexpr auto pixel = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  constexpr auto other = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  auto transition = [](int before, int after, int flags = 0) {
    return Barrier{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, flags, {before, after}};
  };
  auto read = transition(pixel, other);
  auto begin = transition(D3D12_RESOURCE_STATE_DEPTH_READ, pixel, D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY);
  assert(order({}) == Pixels);
  assert(order({read}) == (enabled ? SkipWithVertexWait : Vertices));
  assert(order({begin}) == (enabled ? Skip : Pixels));
  assert(order({read, begin}) == (enabled ? SkipWithVertexWait : Vertices));
  assert(order({read, transition(D3D12_RESOURCE_STATE_COPY_DEST, other, D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)}) ==
         Vertices);
  assert(order({transition(pixel | other, pixel), read}) == (enabled ? SkipWithVertexWait : Vertices));
  assert(order({read, transition(D3D12_RESOURCE_STATE_COPY_DEST, pixel)}) == Vertices);
  for (int write : {D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_STREAM_OUT,
                    D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE,
                    D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE}) {
    assert(order({transition(write, pixel)}) == Pixels);
    auto result = order({transition(pixel, write)});
    assert(result == Pixels || result == Vertices);
    assert(order({transition(write | pixel, other)}) == Vertices);
    assert(order({transition(pixel, write | other)}) == Vertices);
  }
  assert(order({transition(D3D12_RESOURCE_STATE_COMMON, pixel)}) == Pixels);
  assert(order({transition(pixel, D3D12_RESOURCE_STATE_PRESENT)}) == Vertices);
  assert(order({transition(other, pixel, D3D12_RESOURCE_BARRIER_FLAG_END_ONLY)}) == Pixels);
  for (int type : {D3D12_RESOURCE_BARRIER_TYPE_UAV, D3D12_RESOURCE_BARRIER_TYPE_ALIASING})
    assert(order({read, {type, 0, {pixel, other}}}) == Vertices);
  assert(logs == unsigned(enabled));
}
