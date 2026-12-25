// contract: at every draw each stage finds the raster scale, the depth ranges and the table of vertex buffers of the
// state the draw is made with, whatever changed since they were last bound and in whichever order, and a draw binds
// none that its pipeline doesn't read or that the pass has already (PassBindings in d3d11_context_impl.cpp, with
// mullion_binding_set.hpp). the context's part, what outdates an input and what a draw reads, is modelled here
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <utility>
#include <vector>
#include "../../src/mullion/mullion_binding_set.hpp"
#include "pass_bindings.hpp"

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

struct VertexBuffer {
  int id = 0;
};

template <> struct mullion::redundant_binding_trait<VertexBuffer> {
  static bool
  is_redundant(const VertexBuffer &left, const VertexBuffer &right) {
    return left.id == right.id;
  }
};

using mullion::PassBindings;

enum class Kind { None, Ordinary, Geometry, Tessellation };
enum class Pixel { Plain, WritesDepth, Blends };

struct Ranges {
  int viewport = 0, factor = 0;
  bool operator==(const Ranges &) const = default;
};
using Table = std::vector<int>;

struct Context {
  // the application's state
  Kind kind = Kind::Ordinary;
  Pixel pixel = Pixel::Plain;
  int viewport = 1, factor = 1;
  uint32_t slots = 0b1;
  mullion::BindingSet<VertexBuffer, 32> buffers;

  PassBindings bindings;
  bool in_pass = false, viewport_dirty = true, factor_dirty = true;
  Kind bound_kind = Kind::None;

  // what Metal has bound in the pass, 0 or empty for nothing, and how often it was
  int vertex_scale = 0, mesh_scale = 0;
  Ranges ranges;
  Table vertex_table, object_table;
  struct Binds {
    int vertex_scale = 0, mesh_scale = 0, ranges = 0, tables = 0;
    bool operator==(const Binds &) const = default;
  };

  void
  SetViewport(int id) {
    viewport = id;
    viewport_dirty = true;
  }
  void
  SetFactor(int id) {
    factor = id;
    factor_dirty = true;
  }
  void
  SetBuffer(size_t slot, int id) {
    bool replaced = false;
    if (id)
      buffers.bind(slot, {id}, replaced);
    else
      buffers.unbind(slot);
  }
  void
  EndPass() {
    in_pass = false;
  }

  Binds
  Draw() {
    Binds binds;
    if (!in_pass) {
      in_pass = true;
      vertex_scale = mesh_scale = 0;
      ranges = {};
      vertex_table = object_table = {};
      buffers.set_dirty();
      viewport_dirty = factor_dirty = true;
      bound_kind = Kind::None;
    }
    if (std::exchange(bound_kind, kind) != kind)
      buffers.set_dirty();
    // a pipeline that blends in its shader dirties the factor as it is bound
    factor_dirty |= pixel == Pixel::Blends;

    bool ordinary = kind == Kind::Ordinary;
    Table current;
    for (uint32_t slot = 0; slot < 32; slot++)
      if (slots >> slot & 1)
        current.push_back(buffers.test_bound(slot) ? buffers[slot].id : 0);
    if (slots && bindings.TakeVertexTable(buffers, slots)) {
      (ordinary ? vertex_table : object_table) = current;
      binds.tables++;
    }

    if (viewport_dirty)
      bindings.Outdate(PassBindings::VertexRasterScale | PassBindings::MeshRasterScale | PassBindings::DepthRanges);
    if (pixel == Pixel::Blends && factor_dirty)
      bindings.Outdate(PassBindings::DepthRanges);
    auto taken = bindings.Take(
        (ordinary ? PassBindings::VertexRasterScale : PassBindings::MeshRasterScale) |
        (pixel != Pixel::Plain ? PassBindings::DepthRanges : 0)
    );
    if (taken & PassBindings::VertexRasterScale)
      vertex_scale = viewport, binds.vertex_scale++;
    if (taken & PassBindings::MeshRasterScale)
      mesh_scale = viewport, binds.mesh_scale++;
    if (taken & PassBindings::DepthRanges)
      ranges = {viewport, pixel == Pixel::Blends ? factor : 0}, binds.ranges++;
    viewport_dirty = factor_dirty = false;

    // what the draw reads
    EXPECT((ordinary ? vertex_scale : mesh_scale) == viewport);
    if (pixel != Pixel::Plain)
      EXPECT(ranges.viewport == viewport);
    if (pixel == Pixel::Blends)
      EXPECT(ranges.factor == factor);
    if (slots)
      EXPECT((ordinary ? vertex_table : object_table) == current);
    // and nothing else is bound
    EXPECT(!(ordinary ? binds.mesh_scale : binds.vertex_scale));
    EXPECT(pixel != Pixel::Plain || !binds.ranges);
    return binds;
  }
};

using Binds = Context::Binds;

int
main() {
  {
    // ordinary draws bind nothing of the mesh stage, nor ranges no pixel shader reads
    Context context;
    EXPECT((context.Draw() == Binds{1, 0, 0, 1}));
    EXPECT((context.Draw() == Binds{}));
    context.SetViewport(2);
    EXPECT((context.Draw() == Binds{1, 0, 0, 0}));
    // the first draw of another pipeline or stage binds them without a change of the viewport
    context.kind = Kind::Geometry;
    EXPECT((context.Draw() == Binds{0, 1, 0, 1}));
    context.pixel = Pixel::WritesDepth;
    EXPECT((context.Draw() == Binds{0, 0, 1, 0}));
    context.kind = Kind::Tessellation;
    EXPECT((context.Draw() == Binds{0, 0, 0, 1}));
    // and what the pass has for the vertex stage still holds
    context.kind = Kind::Ordinary;
    EXPECT((context.Draw() == Binds{0, 0, 0, 1}));
    // a viewport changed between is each stage's at its next draw
    context.SetViewport(3);
    context.kind = Kind::Geometry;
    EXPECT((context.Draw() == Binds{0, 1, 1, 1}));
    context.kind = Kind::Ordinary;
    context.pixel = Pixel::Plain;
    EXPECT((context.Draw() == Binds{1, 0, 0, 1}));
    // the next pass has none of it
    context.EndPass();
    context.pixel = Pixel::WritesDepth;
    EXPECT((context.Draw() == Binds{1, 0, 1, 1}));
  }
  {
    // a blend factor set while no pixel shader reads it
    Context context;
    context.pixel = Pixel::WritesDepth;
    context.Draw();
    context.SetFactor(2);
    EXPECT((context.Draw() == Binds{}));
    context.pixel = Pixel::Blends;
    EXPECT((context.Draw() == Binds{0, 0, 1, 0}));
  }
  {
    // the table outlives a change of the vertex shader, which marks no buffer, and of the layout to one of the same slots
    Context context;
    context.slots = 0b11;
    context.SetBuffer(0, 10);
    context.SetBuffer(1, 11);
    context.SetBuffer(2, 12);
    EXPECT(context.Draw().tables == 1);
    EXPECT(context.Draw().tables == 0);
    // a buffer the layout doesn't read waits for one that does
    context.SetBuffer(2, 22);
    EXPECT(context.Draw().tables == 0);
    context.slots = 0b111;
    EXPECT(context.Draw().tables == 1);
    // other slots have another order, though no buffer changed
    context.slots = 0b10;
    EXPECT(context.Draw().tables == 1);
    context.slots = 0b110;
    EXPECT(context.Draw().tables == 1);
    // a layout without slots reads no table and leaves the pass's
    context.slots = 0;
    EXPECT(context.Draw().tables == 0);
    context.slots = 0b110;
    EXPECT(context.Draw().tables == 0);
    context.SetBuffer(1, 0);
    EXPECT(context.Draw().tables == 1);
  }
  // any order of changes: Draw checks what it reads
  std::mt19937 random(628);
  auto pick = [&](uint32_t count) { return random() % count; };
  Context context;
  for (int step = 0; step < 200000; step++) {
    switch (pick(8)) {
    case 0: context.SetViewport(step + 1); break;
    case 1: context.SetFactor(step + 1); break;
    case 2: context.kind = Kind(1 + pick(3)); break;
    case 3: context.pixel = Pixel(pick(3)); break;
    case 4: context.slots = pick(16); break;
    case 5: context.SetBuffer(pick(4), pick(5)); break;
    case 6:
      if (!pick(4))
        context.EndPass();
      break;
    }
    if (pick(2))
      context.Draw();
  }
  return 0;
}
