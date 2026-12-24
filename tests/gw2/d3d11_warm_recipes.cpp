// the recipes MULLION_WARM keeps (d3d11_gw2_warm.hpp), without a GPU or Wine: that a stored page gives back what was
// put in it, that a recipe is kept once, that a page of another converter, macOS or device and a damaged one give
// nothing, nor one that is whole and holds what no pipeline is made of, which recipes stay and go first at the cap, and
// when their shaders go. builds for the host:
//   gcc -c src/util/sha1/sha1.c -o sha1.o && g++ -std=c++20 -Isrc/d3d11 -Isrc/util tests/gw2/d3d11_warm_recipes.cpp
//     src/util/sha1/sha1_util.cpp sha1.o -o d3d11_warm_recipes && ./d3d11_warm_recipes
#include "d3d11_gw2_warm.hpp"
#include <cstdio>
#include <map>
#include <string>

using namespace mullion;
using namespace mullion::warm;

static unsigned failures = 0, checks = 0;

static void
expect(bool ok, const std::string &what) {
  checks++;
  if (!ok && failures++ < 32)
    printf("wrong: %s\n", what.c_str());
}

static Sha1Digest
Digest(uint32_t value) {
  return Sha1HashState::compute(&value, sizeof(value));
}

// one that differs from those of other numbers in its vertex shader
static Recipe
Numbered(uint32_t number) {
  Recipe recipe;
  recipe.vertex = Digest(number);
  recipe.vertex_variant = Digest(~number);
  recipe.formats = {80};
  recipe.sample_count = 1;
  return recipe;
}

// every field its own value, or one in its range
static Recipe
Full() {
  Recipe r;
  uint32_t next = 1000;
  r.vertex = Digest(next++);
  r.pixel = Digest(next++);
  auto &layout = r.layout.emplace();
  for (int i = 0; i < 3; i++) {
    auto &e = layout.emplace_back();
    e = {.index = 29u + i, .slot = 31u - i, .step_function = i % 2u};
    for (auto field : {&e.offset, &e.format, &e.step_rate})
      *field = next++;
  }
  r.blends.clear();
  r.blends.push_back({1, 0, 19, 18, 5, 17, 16, 4, 15, 14});
  r.blends.push_back({0, 1, 2, 3, 1, 4, 5, 2, 6, 7});
  r.alpha_to_coverage = 1;
  r.independent_blend = 1;
  r.topology_class = 3;
  r.formats = {next++, 0xfffffffe};
  for (auto field :
       {&r.depth_stencil_format, &r.depth_unorm24,  &r.omit_stencil,   &r.rasterization,    &r.sample_count,
        &r.strip_topology,       &r.index_format,   &r.sample_mask,    &r.centered_samples, &r.single_raster_sample,
        &r.paired_samples,       &r.clip_distances, &r.gs_passthrough, &r.input_primitive,  &r.pass_through,
        &r.quad_lines,           &r.diamond_lines,  &r.depth_bias,     &r.forced_samples,   &r.pipeline_statistics,
        &r.minmax_filtering})
    *field = next++;
  r.vertex_variant = Digest(next++);
  r.pixel_variant = Digest(next++);
  return r;
}

using Pages = std::map<uint32_t, std::vector<uint8_t>>;
constexpr Stamp kStamp{0x0141'1234'5678'9abc, 320, 5};

static void
Store(RecipeBook &book, Pages &pages) {
  for (auto &[page, bytes] : book.TakeChanged())
    pages[page] = bytes;
}

static RecipeBook
Open(const Pages &pages, const Stamp &stamp = kStamp) {
  RecipeBook book(stamp);
  for (auto &[page, bytes] : pages)
    book.Load(page, bytes);
  book.Begin();
  return book;
}

static void
Modes() {
  expect(ParseMode("all") == Mode::all, "all");
  expect(ParseMode("cache") == Mode::cache, "cache");
  for (auto value : {"", "0", "1", "off", "functions", "ALL", "all ", "cached"})
    expect(ParseMode(value) == Mode::off, std::string("off for \"") + value + "\"");
}

static void
RoundTrip() {
  Pages pages;
  auto full = Full(), bare = Numbered(1);
  bare.formats.clear();
  auto book = Open(pages);
  expect(book.Plan().empty(), "nothing to make in a first session");
  expect(book.Used(full, 20) && book.Used(bare, 10), "both are kept");
  Store(book, pages);
  expect(pages.size() == 1, "two recipes are a page");
  expect(book.TakeChanged().empty(), "a page is stored once for a change");
  auto plan = Open(pages).Plan();
  expect(plan.size() == 2 && plan[0] == bare && plan[1] == full, "each field comes back, the first used first");
  // no layout is not an empty one, and no pixel shader not one of zeros
  auto none = Numbered(2), empty = none, zero = none;
  empty.layout.emplace();
  zero.pixel.emplace();
  expect(
      RecipeKey(none) != RecipeKey(empty) && RecipeKey(none) != RecipeKey(zero), "what is not there has its own key"
  );
}

static void
Once() {
  Pages pages;
  auto book = Open(pages);
  auto recipe = Full();
  for (int i = 0; i < 3; i++)
    book.Used(recipe, 5);
  expect(book.size() == 1, "a recipe is kept once");
  Store(book, pages);
  book.Used(recipe, 5);
  expect(book.TakeChanged().empty(), "using it again in a session changes nothing");
  // another build may convert the same shaders to other variants
  recipe.pixel_variant = Digest(7);
  book.Used(recipe, 5);
  Store(book, pages);
  auto next = Open(pages);
  expect(next.size() == 1 && next.Plan()[0] == recipe, "the variants last seen are kept");
  // the same page in two places, as two processes could leave it
  auto twice = Open(pages);
  RecipeBook other(kStamp);
  other.Begin();
  for (uint32_t i = 0; i < kPageRecipes; i++)
    other.Used(Numbered(i), 0);
  other.Used(recipe, 5);
  Store(other, pages);
  auto both = Pages{{0, pages[0]}, {1, pages[1]}};
  Store(twice, both);
  RecipeBook merged(kStamp);
  RecipeBook single(kStamp);
  single.Begin();
  single.Used(recipe, 5);
  both[0] = single.TakeChanged()[0].second;
  expect(merged.Load(0, both[0]) && merged.Load(1, both[1]) && merged.size() == 1, "one stored twice is one");
}

static void
Stale() {
  Pages pages;
  auto book = Open(pages);
  book.Used(Full(), 0);
  Store(book, pages);
  auto other = [&](auto change) {
    auto stamp = kStamp;
    change(stamp);
    RecipeBook opened(stamp);
    bool loaded = opened.Load(0, pages[0]);
    opened.Begin();
    return !loaded && opened.Plan().empty() && opened.session() == 1;
  };
  expect(!other([](Stamp &) {}), "its own stamp opens it");
  expect(other([](Stamp &s) { s.version++; }), "another converter or macOS finds none");
  expect(other([](Stamp &s) { s.version ^= 1ull << 48; }), "another AIRCONV_VERSION finds none");
  expect(other([](Stamp &s) { s.metal_version = 310; }), "another Metal version finds none");
  expect(other([](Stamp &s) { s.shader_flags ^= 1; }), "other shader flags find none");
}

static void
Damaged() {
  Pages pages;
  auto book = Open(pages);
  for (uint32_t i = 0; i < kPageRecipes + 3; i++)
    book.Used(Numbered(i), i);
  Store(book, pages);
  auto whole = pages[1];
  for (size_t i = 0; i < whole.size(); i++) {
    auto bytes = whole;
    bytes[i] ^= 0x40;
    expect(!RecipeBook(kStamp).Load(1, bytes), "a byte changed at " + std::to_string(i));
    expect(!RecipeBook(kStamp).Load(1, std::span(whole).first(i)), "cut at " + std::to_string(i));
  }
  expect(!RecipeBook(kStamp).Load(0, whole), "a page in another's place");
  expect(!RecipeBook(kStamp).Load(kPages, whole), "a page past the last");
  // counts that are not true, under a digest that is
  for (size_t at = 0; at + 4 <= whole.size() - sizeof(Sha1Digest); at += 4) {
    auto bytes = whole;
    std::fill_n(bytes.begin() + at, 4, 0xff);
    auto digest = Sha1HashState::compute(bytes.data(), bytes.size() - sizeof(Sha1Digest));
    std::copy(std::begin(digest.data), std::end(digest.data), bytes.end() - sizeof(digest));
    RecipeBook(kStamp).Load(1, bytes); // the sanitizers judge
    checks++;
  }
  // the others are not lost with it, and it is stored whole again
  pages[1][10] ^= 1;
  auto next = Open(pages);
  expect(next.size() == kPageRecipes, "only the damaged page is lost");
  next.Used(Numbered(kPageRecipes), 0);
  Store(next, pages);
  expect(Open(pages).size() == kPageRecipes + 1, "its place is used again");
}

// a whole page whose digest is right and one of whose fields is not
static void
OutOfRange() {
  auto good = Full();
  auto recipe = good;
  RecipeBook book(kStamp);
  book.Begin();
  expect(book.Used(good, 0), "a recipe in range is kept");
  const auto page = book.TakeChanged()[0].second;
  auto identity = [](const Recipe &recipe) {
    detail::Writer writer;
    detail::Identity(writer, recipe);
    return writer.bytes;
  };
  const auto held = identity(good);
  const auto at = std::search(page.begin(), page.end(), held.begin(), held.end()) - page.begin();
  expect(size_t(at) < page.size(), "the recipe is found in its page");
  auto loads = [&] {
    auto bytes = page;
    auto other = identity(recipe);
    std::copy(other.begin(), other.end(), bytes.begin() + at);
    auto digest = Sha1HashState::compute(bytes.data(), bytes.size() - sizeof(Sha1Digest));
    std::copy(std::begin(digest.data), std::end(digest.data), bytes.end() - sizeof(digest));
    RecipeBook opened(kStamp);
    bool loaded = opened.Load(0, bytes);
    expect(opened.size() == loaded, "a page is taken whole or not at all");
    return loaded;
  };
  // `past`: the first value a field may not have
  auto bounded = [&](const std::string &name, uint32_t &field, uint32_t past) {
    const auto was = field;
    field = past - 1;
    expect(loads(), name + " may be " + std::to_string(past - 1));
    for (uint32_t value : {past, UINT32_MAX}) {
      field = value;
      expect(!loads(), name + " may not be " + std::to_string(value));
      RecipeBook other(kStamp);
      other.Begin();
      expect(!other.Used(recipe, 0) && other.TakeChanged().empty(), name + " out of range is not stored");
    }
    field = was;
  };
  for (auto &e : *recipe.layout) {
    bounded("index", e.index, 32);
    bounded("slot", e.slot, 32);
    bounded("step_function", e.step_function, 2);
  }
  for (auto &t : recipe.blends) {
    bounded("blend", t.blend, 2);
    bounded("logic", t.logic, 2);
    bounded("source", t.source, 20);
    bounded("destination", t.destination, 20);
    bounded("source_alpha", t.source_alpha, 20);
    bounded("destination_alpha", t.destination_alpha, 20);
    bounded("operation", t.operation, 6);
    bounded("operation_alpha", t.operation_alpha, 6);
    bounded("logic_operation", t.logic_operation, 16);
    bounded("write_mask", t.write_mask, 16);
  }
  bounded("alpha_to_coverage", recipe.alpha_to_coverage, 2);
  bounded("independent_blend", recipe.independent_blend, 2);
  bounded("topology_class", recipe.topology_class, 4);
  expect(recipe == good && loads(), "the fields are as they were");
}

// only what a recipe can tell of a pipeline is recorded
static void
Pipelines() {
  struct Desc {
    const void *VertexShader, *HullShader, *DomainShader, *GeometryShader, *PixelShader, *SOLayout;
  };
  int there;
  auto with = [&](auto... member) {
    Desc desc{};
    ((desc.*member = &there), ...);
    return Recordable(desc);
  };
  expect(with(&Desc::VertexShader) && with(&Desc::VertexShader, &Desc::PixelShader), "vertex and pixel shaders are");
  expect(!with() && !with(&Desc::PixelShader), "one without a vertex shader is not");
  for (auto member : {&Desc::HullShader, &Desc::DomainShader, &Desc::GeometryShader, &Desc::SOLayout})
    expect(!with(&Desc::VertexShader, &Desc::PixelShader, member), "one with another stage is not");
}

static void
Order() {
  Pages pages;
  // what each session uses. a higher number is used sooner in it
  for (auto &session : std::vector<std::vector<uint32_t>>{{0, 1, 3}, {1, 2}, {0, 1}}) {
    auto book = Open(pages);
    for (auto number : session)
      book.Used(Numbered(number), 100 - number);
    Store(book, pages);
  }
  auto book = Open(pages);
  expect(book.session() == 4, "sessions are counted");
  auto numbers = [&](size_t most) {
    std::string text;
    for (auto &recipe : book.Plan(most))
      for (uint32_t i = 0; i < 4; i++)
        if (recipe == Numbered(i))
          text += char('0' + i);
    return text;
  };
  expect(numbers(1) == "1", "of two used last, the one used in more sessions");
  expect(numbers(2) == "10", "those used last, the soonest in a session first");
  expect(numbers(3) == "210", "then the one used in the session before");
  expect(numbers(4) == "3210", "then the rest");
}

static void
Cap() {
  static_assert(kRecipeCap == 16384);
  Pages pages;
  auto book = Open(pages);
  // 9000 is of 8999's shader
  auto at = [](uint32_t i) {
    auto recipe = Numbered(i == 9000 ? 8999 : i);
    recipe.sample_mask = i == 9000;
    return recipe;
  };
  for (uint32_t i = 0; i < kRecipeCap; i++)
    if (!book.Used(at(i), i))
      expect(false, "there is room for " + std::to_string(i));
  expect(!book.Used(Numbered(kRecipeCap), 0), "one more of the same session is not kept");
  expect(book.size() == kRecipeCap && !book.TakeUnused(), "and none goes for it");
  Store(book, pages);
  expect(pages.size() == kPages, "they fill the pages");

  // all but three are used once more
  auto second = Open(pages);
  expect(second.Plan().size() == kRecipeCap, "as many are made ahead");
  for (uint32_t i = 0; i < kRecipeCap; i++)
    if (i != 5 && i != 7000 && i != 9000)
      second.Used(at(i), i);
  Store(second, pages);
  auto third = Open(pages);
  // one of the shader of 5, whose place it takes
  auto same = Numbered(5);
  same.sample_mask = 1;
  expect(third.Used(same, 0), "a new one takes the place of 5");
  expect(third.Used(Numbered(kRecipeCap), 0), "a new one takes the place of 7000");
  expect(third.Used(Numbered(kRecipeCap + 1), 0), "and another that of 9000");
  expect(third.size() == kRecipeCap, "no more than the cap");
  Store(third, pages);
  auto last = Open(pages);
  bool gone = true, there = false;
  for (auto &recipe : last.Plan()) {
    gone = gone && recipe != at(5) && recipe != at(7000) && recipe != at(9000);
    there = there || recipe == same;
  }
  expect(last.size() == kRecipeCap && gone && there, "those not used longest went");

  // the shaders of 5 and 9000 have other recipes
  auto list = third.TakeUnused();
  expect(list && !third.TakeUnused(), "what no recipe is of any more is listed once for a change");
  auto open = [&](const Pages &pages, const std::vector<uint8_t> &list, const Stamp &stamp = kStamp) {
    RecipeBook book(stamp);
    for (auto &[page, bytes] : pages)
      book.Load(page, bytes);
    book.LoadUnused(list);
    return book;
  };
  auto listed = open({}, *list).Begin();
  expect(listed.size() == 1 && listed[0] == Digest(7000), "only a shader no recipe is of is");
  auto fourth = open(pages, *list);
  auto deleted = fourth.Begin();
  expect(deleted.size() == 1 && deleted[0] == Digest(7000), "a shader goes in the session after its last recipe");
  auto cleared = fourth.TakeUnused();
  expect(cleared && open({}, *cleared).Begin().empty(), "and once");

  // the session its last recipe goes in makes another pipeline of it: it stays
  uint32_t free = 0;
  for (auto &recipe : fourth.Plan())
    if (recipe != Numbered(0) && recipe != Numbered(1) && fourth.Used(recipe, 0))
      free++;
  expect(free == kRecipeCap - 2, "two may go");
  expect(fourth.Used(Numbered(20000), 0), "one goes");
  auto before = *fourth.TakeUnused();
  expect(open({}, before).Begin().size() == 1, "its shader is listed");
  auto back = Numbered(0);
  if (open({}, before).Begin()[0] == Digest(1))
    back = Numbered(1);
  back.sample_mask = 1;
  expect(fourth.Used(back, 0), "a new recipe is of it");
  Store(fourth, pages);
  for (auto &shader : open(pages, before).Begin())
    expect(shader != back.vertex, "a shader listed and used again is not deleted");
  for (auto &shader : open({}, *fourth.TakeUnused()).Begin())
    expect(shader != back.vertex, "nor listed again");

  // a list that is damaged, another's or a page deletes nothing
  for (size_t i = 0; i < before.size(); i++) {
    auto bytes = before;
    bytes[i] ^= 0x40;
    expect(open({}, bytes).Begin().empty(), "a list with a byte changed at " + std::to_string(i));
    expect(open({}, {before.begin(), before.begin() + i}).Begin().empty(), "a list cut at " + std::to_string(i));
  }
  auto other = kStamp;
  other.shader_flags ^= 1;
  expect(open({}, before, other).Begin().empty(), "a list of another stamp");
  expect(open({}, pages[0]).Begin().empty() && !RecipeBook(kStamp).Load(0, before), "a page is no list, nor it a page");
}

int
main() {
  Modes();
  RoundTrip();
  Once();
  Stale();
  Damaged();
  OutOfRange();
  Pipelines();
  Order();
  Cap();
  printf("%s: %u of %u checks wrong\n", failures ? "failed" : "passed", failures, checks);
  return failures != 0;
}
