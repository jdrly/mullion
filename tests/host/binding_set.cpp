// contract: a slot's hazard mark is its current element's, so that a walk of the marked slots finds every bound view
// that can overlap an output, and no other (mullion_binding_set.hpp)
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "../../src/mullion/mullion_binding_set.hpp"

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  std::printf("failed: line %d: %s\n", __LINE__, #what), std::exit(1)

struct View {
  int id = 0;
};

template <> struct mullion::redundant_binding_trait<View> {
  static bool
  is_redundant(const View &left, const View &right) {
    return left.id == right.id;
  }
};

using Set = mullion::BindingSet<View, 128>;

static bool
bind(Set &set, size_t slot, int id, bool hazard) {
  bool replaced = false;
  set.bind(slot, {id}, replaced, hazard);
  return replaced;
}

static std::vector<size_t>
hazards(const Set &set) {
  std::vector<size_t> slots;
  for (auto it = set.hazard_begin(); it != set.hazard_end(); ++it)
    slots.push_back((*it).first);
  return slots;
}

int
main() {
  using Slots = std::vector<size_t>;
  Set set;
  EXPECT(bind(set, 3, 1, false) && bind(set, 100, 2, true));
  EXPECT(hazards(set) == Slots({100}));
  // replaced without an unbind between
  EXPECT(bind(set, 3, 3, true));
  EXPECT(hazards(set) == Slots({3, 100}));
  EXPECT(bind(set, 100, 4, false));
  EXPECT(hazards(set) == Slots({3}));
  EXPECT(!bind(set, 3, 3, true));
  EXPECT(hazards(set) == Slots({3}));
  EXPECT(set.unbind(3) && hazards(set).empty());
  EXPECT(set.test_bound(100) && !set.test_bound(3));
}
