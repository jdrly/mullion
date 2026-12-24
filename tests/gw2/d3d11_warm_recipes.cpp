// the recipes MULLION_WARM keeps (d3d11_gw2_warm.hpp), without a GPU or Wine: that a stored page gives back what was
// put in it, that a recipe is kept once, that a page of another converter, macOS or device and a damaged one give
// nothing, and which recipes stay and go first at the cap. builds for the host:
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

// every field its own value
static Recipe
Full() {
  Recipe r;
  uint32_t next = 1000;
  r.vertex = Digest(next++);
  r.pixel = Digest(next++);
  auto &layout = r.layout.emplace();
  for (int i = 0; i < 3; i++) {
    auto &e = layout.emplace_back();
    for (auto field : {&e.index, &e.slot, &e.offset, &e.format, &e.step_function, &e.step_rate})
      *field = next++;
  }
  r.blends.clear();
  for (int i = 0; i < 2; i++) {
    auto &t = r.blends.emplace_back();
    for (auto field :
         {&t.blend, &t.logic, &t.source, &t.destination, &t.operation, &t.source_alpha, &t.destination_alpha,
          &t.operation_alpha, &t.logic_operation, &t.write_mask})
      *field = next++;
  }
  r.formats = {next++, 0xfffffffe};
  for (auto field :
       {&r.alpha_to_coverage, &r.independent_blend, &r.depth_stencil_format, &r.depth_unorm24,
        &r.omit_stencil,      &r.topology_class,    &r.rasterization,        &r.sample_count,
        &r.strip_topology,    &r.index_format,      &r.sample_mask,          &r.centered_samples,
        &r.single_raster_sample, &r.paired_samples, &r.clip_distances,       &r.gs_passthrough,
        &r.input_primitive,   &r.pass_through,      &r.quad_lines,           &r.diamond_lines,
        &r.depth_bias,        &r.forced_samples,    &r.pipeline_statistics,  &r.minmax_filtering})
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
  std::vector<Sha1Digest> unused;
  auto full = Full(), bare = Numbered(1);
  bare.formats.clear();
  auto book = Open(pages);
  expect(book.Plan().empty(), "nothing to make in a first session");
  expect(book.Used(full, 20, unused) && book.Used(bare, 10, unused), "both are kept");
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
  std::vector<Sha1Digest> unused;
  auto book = Open(pages);
  auto recipe = Full();
  for (int i = 0; i < 3; i++)
    book.Used(recipe, 5, unused);
  expect(book.size() == 1, "a recipe is kept once");
  Store(book, pages);
  book.Used(recipe, 5, unused);
  expect(book.TakeChanged().empty(), "using it again in a session changes nothing");
  // another build may convert the same shaders to other variants
  recipe.pixel_variant = Digest(7);
  book.Used(recipe, 5, unused);
  Store(book, pages);
  auto next = Open(pages);
  expect(next.size() == 1 && next.Plan()[0] == recipe, "the variants last seen are kept");
  // the same page in two places, as two processes could leave it
  auto twice = Open(pages);
  RecipeBook other(kStamp);
  other.Begin();
  for (uint32_t i = 0; i < kPageRecipes; i++)
    other.Used(Numbered(i), 0, unused);
  other.Used(recipe, 5, unused);
  Store(other, pages);
  auto both = Pages{{0, pages[0]}, {1, pages[1]}};
  Store(twice, both);
  RecipeBook merged(kStamp);
  RecipeBook single(kStamp);
  single.Begin();
  single.Used(recipe, 5, unused);
  both[0] = single.TakeChanged()[0].second;
  expect(merged.Load(0, both[0]) && merged.Load(1, both[1]) && merged.size() == 1, "one stored twice is one");
}

static void
Stale() {
  Pages pages;
  std::vector<Sha1Digest> unused;
  auto book = Open(pages);
  book.Used(Full(), 0, unused);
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
  std::vector<Sha1Digest> unused;
  auto book = Open(pages);
  for (uint32_t i = 0; i < kPageRecipes + 3; i++)
    book.Used(Numbered(i), i, unused);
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
  next.Used(Numbered(kPageRecipes), 0, unused);
  Store(next, pages);
  expect(Open(pages).size() == kPageRecipes + 1, "its place is used again");
}

static void
Order() {
  Pages pages;
  std::vector<Sha1Digest> unused;
  // what each session uses. a higher number is used sooner in it
  for (auto &session : std::vector<std::vector<uint32_t>>{{0, 1, 3}, {1, 2}, {0, 1}}) {
    auto book = Open(pages);
    for (auto number : session)
      book.Used(Numbered(number), 100 - number, unused);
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
  std::vector<Sha1Digest> unused;
  auto book = Open(pages);
  // 9000 is of 8999's shader
  auto at = [](uint32_t i) {
    auto recipe = Numbered(i == 9000 ? 8999 : i);
    recipe.sample_mask = i == 9000;
    return recipe;
  };
  for (uint32_t i = 0; i < kRecipeCap; i++)
    if (!book.Used(at(i), i, unused))
      expect(false, "there is room for " + std::to_string(i));
  expect(!book.Used(Numbered(kRecipeCap), 0, unused), "one more of the same session is not kept");
  expect(book.size() == kRecipeCap && unused.empty(), "and none goes for it");
  Store(book, pages);
  expect(pages.size() == kPages, "they fill the pages");

  // all but three are used once more
  auto second = Open(pages);
  expect(second.Plan().size() == kRecipeCap, "as many are made ahead");
  for (uint32_t i = 0; i < kRecipeCap; i++)
    if (i != 5 && i != 7000 && i != 9000)
      second.Used(at(i), i, unused);
  Store(second, pages);
  auto third = Open(pages);
  // one of the shader of 5, whose place it takes
  auto same = Numbered(5);
  same.sample_mask = 1;
  expect(third.Used(same, 0, unused) && unused.empty(), "a shader the new recipe is of stays");
  expect(third.Used(Numbered(kRecipeCap), 0, unused), "a new one takes the place of 7000");
  expect(unused.size() == 1 && unused[0] == Digest(7000), "a shader goes with its last recipe");
  unused.clear();
  expect(third.Used(Numbered(kRecipeCap + 1), 0, unused) && unused.empty(), "a shader another recipe is of stays");
  expect(third.size() == kRecipeCap, "no more than the cap");
  Store(third, pages);
  auto last = Open(pages);
  bool gone = true, there = false;
  for (auto &recipe : last.Plan()) {
    gone = gone && recipe != at(5) && recipe != at(7000) && recipe != at(9000);
    there = there || recipe == same;
  }
  expect(last.size() == kRecipeCap && gone && there, "those not used longest went");
}

int
main() {
  Modes();
  RoundTrip();
  Once();
  Stale();
  Damaged();
  Order();
  Cap();
  printf("%s: %u of %u checks wrong\n", failures ? "failed" : "passed", failures, checks);
  return failures != 0;
}
