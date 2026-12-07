// contract: a patch drawn from the device's tessellation templates (air_tessellation.metal's tess_template) has the
// reference tessellator's triangles (D3D11.3 11.7), each its three domain locations in clockwise order, in whatever
// order they come (11.7.9): a patch whose factors all have the same points is tessellated alike whatever their
// fractions, which place its points, so one template of each domain and points a side draws every such patch. its
// meshlets keep the template's limits, and every corner names one of the meshlet's vertices. this runs the templates
// the device makes (src/mullion/mullion_tessellation_templates.cpp), from every uniform factor of every partitioning,
// whole and not, and checks that a patch of unequal points is drawn from none. then it runs the hull stage's
// workloads and the mesh stage's groups as the GPU does, a lane at a time, for patches of mixed edge factors and
// uniform ones: a patch whose edges' points differ from its inside's is ring 0's frames as workloads and its interior
// from the interior template of its inside's points, and every group's triangles together are the reference's.
#include "tessellation_limits.hpp"
#include <random>
#include "../tessellator.hpp"
#include "mullion_tessellation_templates.hpp"
#include <cstring>
#include <set>
// last: it names Metal's address spaces away
#include "metal_stdlib"

namespace mullion::tessellation {
namespace {
#include "air_tessellation.metal"
}
}

using namespace tessellator;
using Corner = std::array<uint32_t, 2>;
using Primitive = std::vector<Corner>;

static Corner
corner(float2 at) {
  Corner c;
  memcpy(&c[0], &at.x, 4);
  memcpy(&c[1], &at.y, 4);
  return c;
}

static Primitive
primitive(Primitive p) {
  return std::min({p, Primitive{p[1], p[2], p[0]}, Primitive{p[2], p[0], p[1]}});
}

static std::multiset<Primitive>
expected(Domain domain, Partitioning partitioning, const float (&factors)[6]) {
  std::multiset<Primitive> out;
  auto corners = reference::corners(domain, partitioning, factors, 3);
  for (size_t i = 0; i + 3 <= corners.size(); i += 3) {
    Primitive p;
    for (int c = 0; c < 3; c++) {
      Corner at;
      memcpy(&at[0], &corners[i + c].u, 4);
      memcpy(&at[1], &corners[i + c].v, 4);
      p.push_back(at);
    }
    out.insert(primitive(p));
  }
  return out;
}

int
main() {
  namespace t = mullion::tessellation;
  auto &words = mullion::TessellationTemplates();
  const uint *templates = words.data();
  unsigned failures = 0, patches = 0;
  size_t triangles = 0, vertices = 0, meshlets = 0;
  auto fail = [&](const char *what, Domain domain, Partitioning partitioning, float factor, size_t got, size_t want) {
    if (failures++ < 8)
      printf("%s, %s, factor %g: %s: %zu, want %zu\n", domain_names[domain], partitioning_names[partitioning], factor,
             what, got, want);
  };
  if (words.size() < size_t(t::template_meshlets) || words[0] != uint(t::template_version)) {
    printf("failed: no templates\n");
    return 1;
  }
  for (Domain domain : {reference::triangle, reference::quad})
    for (Partitioning partitioning :
         {reference::integer, reference::pow2, reference::fractional_odd, reference::fractional_even})
      for (int step = 4; step <= 64 * 4; step++) {
        // whole factors and fractions of them, up to 64
        float factor = step / 4.0f + (step % 4 == 3 ? 0.37f : 0.0f);
        bool quad = domain == reference::quad;
        t::quad_patch quad_patch;
        t::tri_patch tri_patch;
        auto p = t::partitioning(int(partitioning));
        bool made = quad ? t::make_patch(quad_patch, p, factor, factor, factor, factor, factor, factor)
                         : t::make_patch(tri_patch, p, factor, factor, factor, factor);
        if (!made)
          continue;
        int n = quad ? t::template_points(quad_patch) : t::template_points(tri_patch);
        t::tess_template drawn = t::template_of(templates, quad, n);
        // every such patch has a template: its factors have the same points
        if (!n || !drawn.count) {
          fail("a uniform patch drawn from no template", domain, partitioning, factor, n, 1);
          continue;
        }
        std::multiset<Primitive> got;
        for (int m = 0; m < drawn.count; m++) {
          t::tess_meshlet meshlet = t::meshlet_of(templates, drawn.first + m);
          if (meshlet.vertex_count > uint(t::template_vertices) || meshlet.triangle_count > uint(t::template_primitives))
            fail("a meshlet's size", domain, partitioning, factor, meshlet.vertex_count, t::template_vertices);
          std::vector<Corner> at;
          for (uint v = 0; v < meshlet.vertex_count; v++) {
            uint code = templates[meshlet.vertices + v];
            at.push_back(corner(quad ? t::template_point(quad_patch, code) : t::template_point(tri_patch, code)));
          }
          for (uint i = 0; i < meshlet.triangle_count; i++) {
            uint word = templates[meshlet.triangles + i];
            Primitive p;
            for (int c = 0; c < 3; c++) {
              uint v = word >> (8 * c) & 0xff;
              if (v >= at.size()) {
                fail("a corner past the meshlet's vertices", domain, partitioning, factor, v, at.size());
                v = 0;
              }
              p.push_back(at[v]);
            }
            got.insert(primitive(p));
          }
          vertices += meshlet.vertex_count;
          meshlets++;
        }
        float factors[6] = {factor, factor, factor, factor, factor, factor};
        auto want = expected(domain, partitioning, factors);
        if (got != want)
          fail("triangles", domain, partitioning, factor, got.size(), want.size());
        triangles += got.size();
        patches++;
      }
  // the stages, as the GPU runs them, of patches of mixed edge factors and uniform ones
  size_t mixed_triangles = 0, interior_patches = 0;
  std::mt19937 random(7);
  for (Domain domain : {reference::triangle, reference::quad})
    for (Partitioning partitioning :
         {reference::integer, reference::pow2, reference::fractional_odd, reference::fractional_even}) {
      using namespace mullion::dxbc;
      bool quad = domain == reference::quad;
      auto sb_domain = microsoft::D3D11_SB_TESSELLATOR_DOMAIN(domain + 1);
      auto sb_partitioning = microsoft::D3D11_SB_TESSELLATOR_PARTITIONING(partitioning + 1);
      int capacity = get_max_potential_workload_count(get_integer_factor(64, sb_partitioning), sb_domain, sb_partitioning);
      int limit = tessellation_group_size(
          get_integer_factor(64, sb_partitioning), sb_domain, microsoft::D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, 48
      );
      limit = int(uint(limit) | 0x80000000u);
      for (int trial = 0; trial < 400; trial++) {
        std::uniform_real_distribution<float> any(1.0f, 64.0f);
        float inside = any(random), edges[4];
        for (float &edge : edges)
          edge = trial % 4 == 0 ? inside : any(random);
        std::vector<t::tess_workload> workloads(capacity);
        std::vector<int> groups(capacity + 1, -1);
        int next[5] = {};
        auto data = (int *)workloads.data();
        if (quad)
          t::generate_workload_quad(0, next, data, capacity, groups.data(), limit, int(partitioning), inside, inside,
                                    edges[0], edges[1], edges[2], edges[3], templates);
        else
          t::generate_workload_triangle(0, next, data, capacity, groups.data(), limit, int(partitioning), inside, edges[0],
                                        edges[1], edges[2], templates);
        std::multiset<Primitive> got;
        bool interior = false;
        for (int g = 0; g < next[1]; g++) {
          int first = groups[g] & 0xffff, end = uint(groups[g]) >> 16;
          interior = interior || (t::is_template(first, end) && ((t::tess_record *)data)[0].interior);
          std::vector<Corner> at;
          while (true) {
            auto location = t::get_group_location(first, end, at.size(), int4(0, 0, 0, 0), data, templates);
            if (!location.active)
              break;
            at.push_back(corner(location.uv));
          }
          metal::recorder lanes;
          t::Mesh mesh{&lanes};
          for (int lane = 0; lane < 32; lane++)
            t::generateGroupTriangle(first, end, data, mesh, nullptr, lane, templates);
          for (uint n = 0; n < lanes.primitives; n++) {
            Primitive p;
            for (int c = 0; c < 3; c++) {
              uint index = n * 3 + c < lanes.indices.size() ? lanes.indices[n * 3 + c] : ~0u;
              p.push_back(index < at.size() ? at[index] : Corner{});
            }
            got.insert(primitive(p));
          }
        }
        float factors[6] = {edges[0], edges[1], edges[2], quad ? edges[3] : inside, inside, inside};
        auto want = expected(domain, partitioning, factors);
        if (got != want)
          fail(interior ? "a patch of mixed edges' triangles" : "a patch's triangles", domain, partitioning, inside,
               got.size(), want.size());
        mixed_triangles += want.size();
        interior_patches += interior;
      }
    }
  if (!interior_patches)
    fail("patches drawn from an interior template", reference::quad, reference::integer, 0, 0, 1);

  // a patch whose edges have points unlike its inside's is drawn from no template
  t::quad_patch uneven;
  if (t::make_patch(uneven, t::partitioning::integer, 8, 8, 8, 9, 8, 8) && t::template_points(uneven))
    fail("a template of unequal points", reference::quad, reference::integer, 9, 1, 0);

  // when templates are enabled, InputMesh already reserves room for a template meshlet (128v / 256p): check that
  // tessellation_templates_fit keeps the combined InputMesh within mesh_size_limit and that
  // tessellation_group_size_with_templates raises smaller group limits to pack into that same room
  {
    using namespace mullion::dxbc;
    using namespace microsoft;
    auto check_limit = [&](const char *what, size_t got, size_t want) {
      if (got != want)
        fail(what, reference::quad, reference::integer, 0, got, want);
    };
    // 192 B vertices at max factor 17: base group is 40v/80p, raised to 128v/256p (25600 B <= 32768 B)
    uint32_t base17 = tessellation_group_size(
        17, D3D11_SB_TESSELLATOR_DOMAIN_QUAD, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, 192
    );
    check_limit("base group vertices at factor 17", base17 & 0xffff, 40);
    check_limit("base group primitives at factor 17", base17 >> 16, 80);
    bool fit17 = tessellation_templates_fit(
        base17, D3D11_SB_TESSELLATOR_DOMAIN_QUAD, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, 192
    );
    check_limit("templates fit at factor 17, 192 B", fit17, 1);
    uint32_t raised17 = tessellation_group_size_with_templates(base17, fit17);
    check_limit("raised group vertices at factor 17", raised17 & 0xffff, tessellation_template_vertices);
    check_limit("raised group primitives at factor 17", raised17 >> 16, tessellation_template_primitives);
    // 236 B vertices at factor 64: base (134v/168p) and template (128v/256p) each fit 32 KB alone, but their combined
    // InputMesh (134v/256p = 33120 B) exceeds 32768 B, so templates must be refused
    uint32_t base64 = tessellation_group_size(
        64, D3D11_SB_TESSELLATOR_DOMAIN_QUAD, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, 236
    );
    check_limit("base group vertices at factor 64, 236 B", base64 & 0xffff, 134);
    check_limit("base group primitives at factor 64, 236 B", base64 >> 16, 168);
    bool fit64 = tessellation_templates_fit(
        base64, D3D11_SB_TESSELLATOR_DOMAIN_QUAD, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, 236
    );
    check_limit("templates refused when combined InputMesh exceeds 32 KB", fit64, 0);
    check_limit(
        "group limit unchanged when templates refused", tessellation_group_size_with_templates(base64, fit64), base64
    );
    // boundary at 248 B (32768 B exact) vs 252 B (33280 B)
    uint32_t base1_248 = tessellation_group_size(
        1, D3D11_SB_TESSELLATOR_DOMAIN_TRI, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CCW, 248
    );
    check_limit(
        "templates fit at 248 B (32768 B exact)",
        tessellation_templates_fit(
            base1_248, D3D11_SB_TESSELLATOR_DOMAIN_TRI, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CCW, 248
        ),
        1
    );
    uint32_t base1_252 = tessellation_group_size(
        1, D3D11_SB_TESSELLATOR_DOMAIN_TRI, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CCW, 252
    );
    check_limit(
        "templates refused at 252 B (33280 B)",
        tessellation_templates_fit(
            base1_252, D3D11_SB_TESSELLATOR_DOMAIN_TRI, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CCW, 252
        ),
        0
    );
    // sweep domains, primitives, factors and vertex sizes for mesh_size and bit-31 invariants
    for (auto sb_domain :
         {D3D11_SB_TESSELLATOR_DOMAIN_ISOLINE, D3D11_SB_TESSELLATOR_DOMAIN_TRI, D3D11_SB_TESSELLATOR_DOMAIN_QUAD})
      for (auto sb_prim : {D3D11_SB_TESSELLATOR_OUTPUT_POINT, D3D11_SB_TESSELLATOR_OUTPUT_LINE,
                           D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CCW})
        for (uint32_t factor : {1u, 4u, 16u, 17u, 32u, 60u, 61u, 62u, 63u, 64u})
          for (uint32_t vsize : {16u, 48u, 128u, 192u, 232u, 236u, 240u, 248u, 252u}) {
            uint32_t base = tessellation_group_size(factor, sb_domain, sb_prim, vsize);
            bool fit = tessellation_templates_fit(base, sb_domain, sb_prim, vsize);
            if (sb_domain == D3D11_SB_TESSELLATOR_DOMAIN_ISOLINE ||
                (sb_prim != D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW &&
                 sb_prim != D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CCW)) {
              if (fit)
                fail(
                    "templates enabled for non-triangle domain or primitive", reference::quad, reference::integer,
                    factor, 1, 0
                );
              continue;
            }
            uint32_t raised = tessellation_group_size_with_templates(base, fit);
            if (!fit) {
              if (raised != base)
                fail(
                    "group limit changed without templates", reference::quad, reference::integer, factor, raised, base
                );
              continue;
            }
            uint32_t v = raised & 0xffff, p = raised >> 16;
            if ((raised & 0x80000000u) || v < tessellation_template_vertices || v > 256 ||
                p < tessellation_template_primitives || p > mesh_primitive_limit ||
                v < (base & 0xffff) || p < (base >> 16) || mesh_size(v, vsize, p) > mesh_size_limit)
              fail("raised group limit violates mesh invariants", reference::quad, reference::integer, factor,
                   mesh_size(v, vsize, p), mesh_size_limit);
          }

    // run non-template and interior-template patches at max factor 16 (192 B vertices) with the base vs raised limit:
    // verify reference triangles, < 31 workloads per group, vertex/primitive bounds, and strictly fewer groups emitted
    size_t base_non_template_groups = 0, raised_non_template_groups = 0;
    size_t base_interior_groups = 0, raised_interior_groups = 0;
    for (Partitioning partitioning :
         {reference::integer, reference::pow2, reference::fractional_odd, reference::fractional_even}) {
      auto sb_partitioning = D3D11_SB_TESSELLATOR_PARTITIONING(partitioning + 1);
      uint32_t factor_int = get_integer_factor(16.0f, sb_partitioning);
      int capacity = get_max_potential_workload_count(factor_int, D3D11_SB_TESSELLATOR_DOMAIN_QUAD, sb_partitioning);
      uint32_t base = tessellation_group_size(factor_int, D3D11_SB_TESSELLATOR_DOMAIN_QUAD,
                                              D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, 192);
      bool fit = tessellation_templates_fit(base, D3D11_SB_TESSELLATOR_DOMAIN_QUAD,
                                            D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, 192);
      uint32_t raised = tessellation_group_size_with_templates(base, fit);
      uint32_t max_v = raised & 0xffff, max_p = raised >> 16;
      // unequal inside factors (no template) and equal inside with mixed edges (interior template + ring-0 frames)
      const float patch_cases[2][6] = {
          {10.0f, 14.0f, 12.0f, 16.0f, 12.0f, 16.0f},
          {8.0f, 10.0f, 14.0f, 16.0f, 12.0f, 12.0f},
      };
      for (int c = 0; c < 2; c++) {
        const float (&f)[6] = patch_cases[c];
        auto run_patch = [&](uint32_t glimit, bool check_triangles) -> int {
          std::vector<t::tess_workload> workloads(capacity);
          std::vector<int> groups(capacity + 1, -1);
          int next[5] = {};
          auto data = (int *)workloads.data();
          t::generate_workload_quad(
              0, next, data, capacity, groups.data(), int(glimit | 0x80000000u), int(partitioning), f[4], f[5], f[0],
              f[1], f[2], f[3], templates
          );
          if (check_triangles) {
            std::multiset<Primitive> got;
            for (int g = 0; g < next[1]; g++) {
              int first = groups[g] & 0xffff, end = uint(groups[g]) >> 16;
              if (!t::is_template(first, end) && (end - first <= 0 || end - first >= 32))
                fail("workloads in a raised group", reference::quad, partitioning, f[4], end - first, 31);
              std::vector<Corner> at;
              while (true) {
                auto location = t::get_group_location(first, end, at.size(), int4(0, 0, 0, 0), data, templates);
                if (!location.active)
                  break;
                at.push_back(corner(location.uv));
              }
              if (at.size() > max_v)
                fail("vertices in a raised group", reference::quad, partitioning, f[4], at.size(), max_v);
              metal::recorder lanes;
              t::Mesh mesh{&lanes};
              for (int lane = 0; lane < 32; lane++)
                t::generateGroupTriangle(first, end, data, mesh, nullptr, lane, templates);
              if (lanes.primitives > max_p)
                fail("primitives in a raised group", reference::quad, partitioning, f[4], lanes.primitives, max_p);
              for (uint n = 0; n < lanes.primitives; n++) {
                Primitive p;
                for (int k = 0; k < 3; k++) {
                  uint index = n * 3 + k < lanes.indices.size() ? lanes.indices[n * 3 + k] : ~0u;
                  p.push_back(index < at.size() ? at[index] : Corner{});
                }
                got.insert(primitive(p));
              }
            }
            auto want = expected(reference::quad, partitioning, f);
            if (got != want)
              fail("raised group triangles", reference::quad, partitioning, f[4], got.size(), want.size());
          }
          return next[1];
        };
        int base_groups = run_patch(base, false);
        int raised_groups = run_patch(raised, true);
        if (c == 0) {
          base_non_template_groups += base_groups;
          raised_non_template_groups += raised_groups;
        } else {
          base_interior_groups += base_groups;
          raised_interior_groups += raised_groups;
        }
      }
    }
    if (raised_non_template_groups >= base_non_template_groups)
      fail("raised limit reduced non-template groups", reference::quad, reference::integer, 16,
           raised_non_template_groups, base_non_template_groups - 1);
    if (raised_interior_groups >= base_interior_groups)
      fail("raised limit reduced interior-template ring-0 groups", reference::quad, reference::integer, 16,
           raised_interior_groups, base_interior_groups - 1);

    // stripping unread domain-shader user outputs shrinks mesh_vertex_size by 16 bytes per stripped user register,
    // never strips non-user / system-value bits, never underflows, and can unlock templates / single-group packing
    check_limit("dead_outputs=0 preserves vertex size", tessellation_mesh_vertex_size(192, 0x0ffeu, 0u), 192);
    // 12 outputs (o0 SV_Position + o1..o11 user), 3 unread by PS -> 192 - 48 = 144 B
    uint32_t stripped_192 = tessellation_mesh_vertex_size(192, 0x0ffeu, (1u << 2) | (1u << 5) | (1u << 9));
    check_limit("stripping 3 user outputs from 192 B yields 144 B", stripped_192, 144);
    check_limit("128v/256p template mesh shrinks from 25600 B to 19456 B",
                mesh_size(tessellation_template_vertices, stripped_192, tessellation_template_primitives), 19456);
    // system-value bits (e.g. o0 SV_Position, o12 SV_ClipDistance) not in user_outputs are ignored
    check_limit("system-value bits in dead_outputs are never stripped",
                tessellation_mesh_vertex_size(192, 0x0ffeu, (1u << 0) | (1u << 12) | (1u << 31)), 192);
    // wide DS (256 B = o0 SV_Position + 15 user outputs) fails template fit at 256 B, fits after stripping 4 outputs
    uint32_t base_256 = tessellation_group_size(
        16, D3D11_SB_TESSELLATOR_DOMAIN_QUAD, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, 256
    );
    check_limit("256 B vertices do not fit templates",
                tessellation_templates_fit(base_256, D3D11_SB_TESSELLATOR_DOMAIN_QUAD,
                                           D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, 256),
                0);
    uint32_t stripped_256 = tessellation_mesh_vertex_size(256, 0xfffeu, (1u << 2) | (1u << 3) | (1u << 6) | (1u << 7));
    check_limit("stripping 4 user outputs from 256 B yields 192 B", stripped_256, 192);
    uint32_t base_stripped = tessellation_group_size(
        16, D3D11_SB_TESSELLATOR_DOMAIN_QUAD, D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, stripped_256
    );
    check_limit("192 B post-strip vertices fit templates",
                tessellation_templates_fit(base_stripped, D3D11_SB_TESSELLATOR_DOMAIN_QUAD,
                                           D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW, stripped_256),
                1);
    check_limit("underflow guard clamps stripped size to 0", tessellation_mesh_vertex_size(16, 0x000eu, 0x000eu), 0);
  }

  if (failures) {
    printf("failed: %u wrong\n", failures);
    return 1;
  }
  printf("passed: %zu triangles of %u patches as the reference's; %zu meshlets, %.2f vertices a triangle; %zu KB of "
         "templates; %zu triangles of 3200 patches through the stages, %zu with an interior template\n",
         triangles, patches, meshlets, double(vertices) / triangles, words.size() * 4 / 1024, mixed_triangles,
         interior_patches);
  return 0;
}
