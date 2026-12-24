// MULLION_DEPENDENCY_COMPRESSION and MULLION_RENDER_FENCE_ALL_STAGES: the waits that mullion_deptrack.* gives, against
// a model of Metal's fences that knows nothing of its policies. every two encoders with a hazard between them must be
// ordered by the waits alone. the switches off, the waits are the ones they were before there were any.
// g++ -std=c++20 -Wall -Wextra -Wno-unused-parameter -Isrc/mullion -Isrc/util -Isrc/winemetal
//   -isystem include/native/windows tests/gw2/deptrack_test.cpp -o /tmp/t && /tmp/t
#include "check.hpp"
#include "mullion_deptrack.cpp"

#include <random>
#include <vector>

using namespace mullion;

namespace {

// FNV-1a over every wait and barrier the trackers and FenceLocalityCheck give for random accesses
uint64_t
LegacyFingerprint() {
  uint64_t hash = 0xcbf29ce484222325;
  auto mix = [&](uint64_t value) { hash = (hash ^ value) * 0x100000001b3; };
  for (unsigned seed = 1; seed <= 60; seed++) {
    std::mt19937 rng(seed);
    FenceLocalityCheck locality;
    std::vector<GenericAccessTracker> trackers(3 + seed % 20);
    EncoderId next = kParityLane;
    for (unsigned encoder = 0; encoder < 700; encoder++) {
      bool render = rng() % 2;
      EncoderId vertex = render ? next++ : 0, id = next++;
      FenceSet wait, wait_vertex;
      EncoderBarrierState barriers{};
      for (unsigned count = 1 + rng() % 6; count; count--) {
        // the first few are read much and written rarely
        unsigned at = rng() % trackers.size();
        auto &tracker = trackers[at];
        bool write = rng() % (at < 2 ? 200 : 3) == 0, uav = rng() % 4 == 0;
        if (!render)
          write ? tracker.accessExclusive(id, wait, barriers, uav) : tracker.accessShared(id, wait, barriers);
        else if (rng() % 3 == 0)
          write ? tracker.accessExclusivePreRaster(vertex, wait_vertex, barriers, uav)
                : tracker.accessSharedPreRaster(vertex, wait_vertex, barriers);
        else
          write ? tracker.accessExclusiveFragment(id, wait, barriers, uav)
                : tracker.accessSharedFragment(id, wait, barriers);
      }
      if (render)
        locality.collectAndSimplifyWaits(wait_vertex, vertex).forEach([&](EncoderId slot) { mix(slot); });
      locality.collectAndSimplifyWaits(wait, id, render).forEach([&](EncoderId slot) { mix(slot | 0x1000); });
      mix(barriers.barrierSet | barriers.barrierPreRasterSet << 2 | barriers.barrierFragmentAfterPreRasterSet << 4 |
          barriers.barrierPreRasterAfterFragmentSet << 6);
    }
  }
  return hash;
}

// Strong is the control: the trackers' own waits, with neither the legacy policy's weak window nor checkpoints
enum class Policy { Legacy, Compressed, Strong };
// what a wait for a fence orders: every update of it so far, as Metal's header has it, or the latest alone
enum class Metal { AllUpdates, LatestUpdate };
enum class Stage { Single, PreRaster, Fragment };

struct Access {
  unsigned resource;
  bool write = false;
  bool uav = false;
  Stage stage = Stage::Single;
};

struct Encoder {
  // a render pass's pre-raster accesses come before its fragment ones, as the trackers take them
  std::vector<Access> accesses;
  bool render = false;
  // a present that got no drawable: neither waits nor updates, and touches nothing
  bool lost = false;
};

struct Nodes {
  std::vector<uint64_t> words;
  explicit Nodes(size_t count) : words(count / 64 + 1) {}
  void
  Set(EncoderId id) {
    words[id / 64] |= 1ull << (id % 64);
  }
  bool
  Has(EncoderId id) const {
    return words[id / 64] >> (id % 64) & 1;
  }
  void
  Merge(const Nodes &other) {
    for (size_t i = 0; i < words.size(); i++)
      words[i] |= other.words[i];
  }
};

struct Result {
  uint64_t encoders = 0, waits = 0, hazards = 0, unordered = 0;

  Result &
  operator+=(const Result &other) {
    encoders += other.encoders;
    waits += other.waits;
    hazards += other.hazards;
    unordered += other.unordered;
    return *this;
  }
};

Result
Run(const std::vector<Encoder> &stream, unsigned resources, Policy policy, Metal metal = Metal::AllUpdates) {
  FenceLocalityCheck locality;
  locality.setCompressed(policy == Policy::Compressed);
  auto horizon = locality.horizon();
  std::vector<GenericAccessTracker> trackers(resources);

  EncoderId next = kParityLane; // as ArgumentEncodingContext's
  size_t nodes = next + stream.size() * 2;
  // the stages that have finished when a stage starts, and the ones a wait for each fence orders now
  std::vector<Nodes> before(nodes, Nodes(nodes)), fences(kParityLane, Nodes(nodes));
  std::vector<EncoderId> writer(resources);
  std::vector<std::vector<EncoderId>> readers(resources);
  Result result;

  for (auto &encoder : stream) {
    EncoderId vertex = encoder.render ? next++ : 0, id = next++;
    FenceSet wait, wait_vertex;
    EncoderBarrierState barriers;
    for (auto &[resource, write, uav, stage] : encoder.accesses) {
      auto &tracker = trackers[resource];
      if (stage == Stage::Single)
        write ? tracker.accessExclusive(id, wait, barriers, uav, horizon)
              : tracker.accessShared(id, wait, barriers, horizon);
      else if (stage == Stage::PreRaster)
        write ? tracker.accessExclusivePreRaster(vertex, wait_vertex, barriers, uav, horizon)
              : tracker.accessSharedPreRaster(vertex, wait_vertex, barriers, horizon);
      else
        write ? tracker.accessExclusiveFragment(id, wait, barriers, uav, horizon)
              : tracker.accessSharedFragment(id, wait, barriers, horizon);
    }
    if (policy != Policy::Strong) {
      if (vertex)
        wait_vertex = locality.collectAndSimplifyWaits(wait_vertex, vertex);
      wait = locality.collectAndSimplifyWaits(wait, id, vertex);
    } else if (vertex) {
      wait.unset(vertex);
    }
    if (encoder.lost)
      continue;
    result.encoders++;
    result.waits += wait.count() + wait_vertex.count();

    auto starts = [&](EncoderId node, FenceSet &waits) {
      waits.forEach([&](EncoderId fence) { before[node].Merge(fences[fence]); });
    };
    auto ends = [&](EncoderId node) {
      auto &fence = fences[node % kParityLane];
      if (metal == Metal::LatestUpdate)
        fence = Nodes(nodes);
      fence.Merge(before[node]);
      fence.Set(node);
    };
    if (vertex) {
      starts(vertex, wait_vertex);
      before[id].Merge(before[vertex]);
      before[id].Set(vertex);
    }
    starts(id, wait);
    if (vertex)
      ends(vertex);
    ends(id);

    auto own = vertex ? vertex : id;
    for (auto &[resource, write, uav, stage] : encoder.accesses) {
      auto node = stage == Stage::PreRaster ? vertex : id;
      auto follows = [&](EncoderId earlier) {
        // what is within the encoder its barriers order
        if (!earlier || earlier >= own)
          return;
        result.hazards++;
        result.unordered += !before[node].Has(earlier);
      };
      follows(writer[resource]);
      if (write)
        for (auto reader : readers[resource])
          follows(reader);
    }
    for (auto &[resource, write, uav, stage] : encoder.accesses) {
      auto node = stage == Stage::PreRaster ? vertex : id;
      if (write) {
        writer[resource] = std::max(writer[resource], node);
        readers[resource].clear();
      } else {
        readers[resource].push_back(node);
      }
    }
  }
  return result;
}

const Encoder kIdle;

Encoder
Reads(unsigned resource) {
  return {.accesses = {{resource}}};
}

Encoder
Writes(unsigned resource) {
  return {.accesses = {{resource, true}}};
}

// passes over a few targets, textures written once and read for hundreds of encoders, uploads and compute
std::vector<Encoder>
Random(unsigned seed, unsigned count, unsigned resources, bool pre_raster_writes) {
  std::mt19937 rng(seed);
  std::vector<Encoder> stream;
  for (unsigned resource = 0; resource < resources; resource++)
    stream.push_back(Writes(resource));
  unsigned hot = std::max(2u, resources / 4);
  for (unsigned i = 0; i < count; i++) {
    Encoder encoder;
    encoder.render = rng() % 10 < 6;
    for (unsigned left = 1 + rng() % 5; left; left--) {
      bool rare = rng() % 4 == 0;
      Access access{.resource = unsigned(rare ? hot + rng() % (resources - hot) : rng() % hot)};
      access.write = rng() % (rare ? 40 : 3) == 0;
      access.uav = access.write && rng() % 4 == 0;
      if (encoder.render)
        access.stage =
            rng() % 3 == 0 && (pre_raster_writes || !access.write) ? Stage::PreRaster : Stage::Fragment;
      encoder.accesses.push_back(access);
    }
    std::stable_partition(encoder.accesses.begin(), encoder.accesses.end(), [](auto &access) {
      return access.stage == Stage::PreRaster;
    });
    stream.push_back(std::move(encoder));
  }
  return stream;
}

void
LegacyIsUnchanged() {
  // of mullion_deptrack.* as it was before MULLION_DEPENDENCY_COMPRESSION
  CHECK(LegacyFingerprint() == 0xffbb6e2947e6071);
}

void
OrdersRandomStreams() {
  Result legacy, compressed, strong;
  for (unsigned seed = 1; seed <= 60; seed++) {
    unsigned resources = 8 + seed % 5 * 8;
    // the legacy trackers miss some hazards of passes that write before their rasterization
    legacy += Run(Random(seed, 900, resources, false), resources, Policy::Legacy);
    auto stream = Random(seed, 900, resources, seed % 2);
    for (auto metal : {Metal::AllUpdates, Metal::LatestUpdate})
      compressed += Run(stream, resources, Policy::Compressed, metal);
    strong += Run(stream, resources, Policy::Strong);
  }
  printf(
      "random streams: %.2f waits an encoder legacy, %.2f compressed; the control misses %llu of %llu hazards\n",
      double(legacy.waits) / legacy.encoders, double(compressed.waits) / compressed.encoders,
      (unsigned long long)strong.unordered, (unsigned long long)strong.hazards
  );
  CHECK(legacy.hazards > 100'000 && !legacy.unordered);
  CHECK(compressed.hazards > 200'000 && !compressed.unordered);
  CHECK(strong.unordered);
}

// a chain of passes that each read the last one's target, as post-processing is
void
TakesFewerWaits() {
  std::vector<Encoder> stream{Writes(0)};
  for (unsigned i = 1; i < 2000; i++)
    stream.push_back(
        {.accesses = {{(i - 1) % 8, false, false, Stage::Fragment}, {i % 8, true, false, Stage::Fragment}},
         .render = true}
    );
  auto legacy = Run(stream, 8, Policy::Legacy), compressed = Run(stream, 8, Policy::Compressed);
  printf(
      "a chain of passes: %.2f waits a pass legacy, %.2f compressed\n", double(legacy.waits) / legacy.encoders,
      double(compressed.waits) / compressed.encoders
  );
  CHECK(!legacy.unordered && !compressed.unordered && compressed.waits < legacy.waits);
}

// one hazard at every distance around the horizon, the checkpoints and the end of the fences, wherever in the
// checkpoints' period it starts
void
OrdersEveryDistance() {
  bool control_misses = false;
  for (unsigned distance = 1; distance < 600; distance += distance < 270 ? 1 : 37) {
    for (unsigned start = 0; start < 2 * kCheckpointStride; start += 9) {
      std::vector<Encoder> stream(start, kIdle);
      stream.push_back(Writes(0));
      stream.insert(stream.end(), distance - 1, kIdle);
      stream.push_back(Reads(0));
      CHECK(!Run(stream, 1, Policy::Compressed, Metal::LatestUpdate).unordered);
      control_misses |= Run(stream, 1, Policy::Strong).unordered;
      stream[start] = Reads(0);
      stream.back() = Writes(0);
      CHECK(!Run(stream, 1, Policy::Compressed, Metal::LatestUpdate).unordered);
    }
  }
  CHECK(control_misses);
}

// more readers in a row than a tracker's ring has, and then a writer
void
OrdersManyReaders() {
  for (unsigned readers = kLane - 2; readers < 3 * kLane; readers++) {
    std::vector<Encoder> stream{Writes(0)};
    stream.insert(stream.end(), readers, Reads(0));
    stream.push_back(Writes(0));
    for (auto metal : {Metal::AllUpdates, Metal::LatestUpdate})
      CHECK(!Run(stream, 1, Policy::Compressed, metal).unordered);
  }

  // the ring gives what is in it, and past its oldest every id up to the horizon
  auto seen = [](unsigned count, EncoderId horizon) {
    TrackingSet<> set;
    for (EncoderId id = 1000 - count; id < 1000; id++)
      set.add(id);
    std::vector<EncoderId> ids;
    CHECK(set.enumerate(1000, horizon, [&](EncoderId id) { ids.push_back(id); }) == ids.size());
    std::sort(ids.begin(), ids.end());
    CHECK(std::adjacent_find(ids.begin(), ids.end()) == ids.end());
    CHECK(ids.empty() || (ids.back() == 999 && ids.back() - ids.front() == ids.size() - 1));
    return ids.size();
  };
  CHECK(seen(0, kLane) == 0 && seen(0, kCompressedHorizon) == 0);
  CHECK(seen(40, kLane) == 40 && seen(40, kCompressedHorizon) == 40);
  CHECK(seen(200, kLane) == kLane - 1 && seen(200, kCompressedHorizon) == kCompressedHorizon - 1);
}

// a present that got no drawable where a checkpoint fell on it: the context gives its fences to an empty encoder, which
// waits and updates in its place, as without them later encoders would wait for a checkpoint that never was
void
LostPresents() {
  std::vector<Encoder> stream(400, kIdle);
  stream[100] = Writes(0);
  stream[300] = Reads(0);
  // the one checkpoint that waits for the writer
  auto &present = stream[3 * kCheckpointStride];
  present.lost = true;
  CHECK(Run(stream, 1, Policy::Compressed).unordered);
  present.lost = false;
  CHECK(!Run(stream, 1, Policy::Compressed).unordered);
}

void
FenceStages() {
  constexpr WMTRenderStages kStages[] = {
      WMTRenderStageVertex, WMTRenderStageFragment, WMTRenderStageTile, WMTRenderStageObject, WMTRenderStageMesh
  };
  constexpr RenderFenceStages narrow, all(true);
  CHECK(!narrow.all() && all.all());
  for (unsigned bits = 1; bits < 32; bits++) {
    unsigned asked = 0;
    for (unsigned i = 0; i < 5; i++)
      asked |= bits >> i & 1 ? unsigned(kStages[i]) : 0;
    CHECK(narrow(WMTRenderStages(asked)) == WMTRenderStages(asked));
    CHECK(all(WMTRenderStages(asked)) == kAllRenderStages);
    CHECK((asked & ~unsigned(kAllRenderStages)) == 0);
  }

  FenceSet fragment(300), vertex(301);
  fragment.set(302);
  vertex.set(302);
  CHECK(EmittedFences({}) == 0 && EmittedFences(fragment) == 2 && EmittedFences(fragment, &vertex) == 3);
}

} // namespace

int
main() {
  LegacyIsUnchanged();
  OrdersRandomStreams();
  TakesFewerWaits();
  OrdersEveryDistance();
  OrdersManyReaders();
  LostPresents();
  FenceStages();
}
