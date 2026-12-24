// contract: a D3D11 render pass attaches the depth-stencil planes its first draw uses, and beside them only those that
// keep the pass count what it is with every plane attached: a clear folds into the pass after it, and passes of the
// same targets merge (mullion_pass_planes.hpp)
#include "../../src/mullion/mullion_pass_planes.hpp"
#include <cstdio>
#include <cstdlib>

using mullion::PassPlanes;

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

static constexpr uint32_t kNone = 0, kDepth = 1, kStencil = 2, kBoth = 3;
static int color, other_color, depth, shadow;
static const PassPlanes::Targets kScene{{&color}, 1, &depth, 0};
static const PassPlanes::Targets kOther{{&other_color}, 1, &depth, 0};
static const PassPlanes::Targets kDepthOnly{{}, 0, &depth, 0};

int
main() {
  {
    PassPlanes planes;
    // only what is used, of what the view has
    EXPECT(planes.Begin(kScene, kNone, kBoth) == kNone);
    EXPECT(planes.Begin(kOther, kDepth, kBoth) == kDepth);
    EXPECT(planes.Begin(kScene, kStencil, kBoth) == kStencil);
    EXPECT(planes.Begin(kOther, kBoth, kDepth) == kDepth);
    // without a depth-stencil view
    EXPECT(planes.Begin({{&color}, 1}, kBoth, kNone) == kNone);
    // a pass has an attachment
    EXPECT(planes.Begin(kDepthOnly, kNone, kBoth) == kDepth);
    // a null view in a slot is no color target
    planes.Separate();
    EXPECT(planes.Begin({{}, 1, &depth, 0}, kNone, kBoth) == kDepth);
  }
  {
    PassPlanes planes;
    // the first pass of a cleared view attaches what was cleared, whatever it uses, and the next ones don't
    planes.Clear(&depth, 0, kDepth, kBoth);
    planes.Clear(&depth, 0, kStencil, kBoth);
    EXPECT(planes.Begin(kScene, kNone, kBoth) == kBoth);
    EXPECT(planes.Begin(kOther, kNone, kBoth) == kNone);
    planes.Clear(&depth, 0, kStencil, kBoth);
    EXPECT(planes.Begin(kScene, kDepth, kBoth) == kBoth);
    planes.Clear(&depth, 0, kDepth, kBoth);
    EXPECT(planes.Begin(kOther, kNone, kBoth) == kDepth);
    // passes of other views between leave it for the first that can take it
    planes.Clear(&shadow, 1, kDepth, kDepth);
    planes.Clear(&shadow, 2, kDepth, kDepth);
    EXPECT(planes.Begin(kScene, kNone, kBoth) == kNone);
    EXPECT(planes.Begin({{&color}, 1, &shadow, 3}, kNone, kDepth) == kNone);
    EXPECT(planes.Begin({{&color}, 1, &shadow, 2}, kNone, kDepth) == kDepth);
    EXPECT(planes.Begin({{&other_color}, 1, &shadow, 1}, kNone, kDepth) == kDepth);
  }
  {
    PassPlanes planes;
    // the same targets again keep the planes of the pass before, which it may merge with
    EXPECT(planes.Begin(kScene, kBoth, kBoth) == kBoth);
    EXPECT(planes.Begin(kScene, kDepth, kBoth) == kBoth);
    EXPECT(planes.Begin(kOther, kDepth, kBoth) == kDepth);
    EXPECT(planes.Begin(kScene, kDepth, kBoth) == kDepth);
    // one that ended for a plane it hadn't attached goes on with both
    EXPECT(planes.Begin(kScene, kStencil, kBoth) == kBoth);
    planes.Separate();
    EXPECT(planes.Begin(kScene, kDepth, kBoth) == kDepth);
    // a clear still folds past a copy
    planes.Clear(&depth, 0, kBoth, kBoth);
    planes.Separate();
    EXPECT(planes.Begin(kScene, kNone, kBoth) == kBoth);
  }
  {
    PassPlanes planes;
    // nothing folds or merges across a commit
    planes.Clear(&depth, 0, kBoth, kBoth);
    EXPECT(planes.Begin(kOther, kNone, kBoth) == kBoth);
    planes.Clear(&depth, 0, kBoth, kBoth);
    planes.Restart(false);
    EXPECT(planes.Begin(kOther, kNone, kBoth) == kNone);
    // a clear of another list may come before: each view's first pass attaches all planes
    planes.Restart(true);
    EXPECT(planes.Begin(kScene, kDepth, kBoth) == kBoth);
    EXPECT(planes.Begin(kOther, kDepth, kBoth) == kDepth);
    EXPECT(planes.Begin({{&color}, 1, &shadow, 0}, kNone, kDepth) == kDepth);
    planes.Restart(true);
    planes.Clear(&depth, 0, kDepth, kBoth);
    EXPECT(planes.Begin(kScene, kNone, kBoth) == kBoth);
  }
}
