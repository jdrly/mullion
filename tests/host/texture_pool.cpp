// contract: a released texture stays in the device's residency set and serves the next one of its Metal description and
// flags, without a call that makes a texture or changes the set, once the last upload to it has run; the next texture's
// views are its own; what makes room, grows old or outlives the device leaves the set and is freed at a commit
// (D3D11TexturePool, mullion_texture.hpp). the bridge is a fake here
#include "texture_bridge.hpp"

// frames that make and release what the ones before did make no texture and leave the set alone
static void
SteadyState() {
  Fixture f;
  for (uint64_t frame = 1; frame <= 10; frame++) {
    std::vector<Rc<Texture>> textures;
    for (uint32_t width : {1, 4, 64, 64, 200})
      textures.push_back(f.Create(f.Info(width), frame));
    f.residency->Commit();
    for (auto &texture : textures)
      EXPECT(Member(Metal(texture)));
    uploaded = frame;
    textures.clear();
    EXPECT(pooled == 4 * (1 + 16 + 2 * 4096 + 40000));
    EXPECT(made == 5 && changed == 5 && commits == 1);
  }
}

// another description or other flags never share a texture; the same take the one released last
static void
Descriptions() {
  Fixture f;
  std::vector<WMTTextureInfo> infos(10, f.Info());
  infos[1].pixel_format = WMTPixelFormatBGRA8Unorm_sRGB;
  infos[2].width = 32;
  infos[3].height = 32;
  infos[4].depth = 2;
  infos[5].array_length = 2;
  infos[6].type = WMTTextureType2DArray;
  infos[7].mipmap_level_count = 2;
  infos[8].sample_count = 4;
  infos[9].usage = WMTTextureUsage(WMTTextureUsageShaderRead | WMTTextureUsageRenderTarget);
  std::set<obj_handle_t> apart;
  for (auto &info : infos)
    apart.insert(Metal(f.Create(info)));
  apart.insert(Metal(f.Create(infos[0], 0, {Flag::GpuPrivate})));
  apart.insert(Metal(f.Create(infos[0], 0, {Flag::GpuPrivate, Flag::ShaderReadonly, Flag::GpuReadonly})));
  EXPECT(apart.size() == 12 && made == 12);
  for (auto &info : infos)
    EXPECT(apart.count(Metal(f.Create(info))));
  EXPECT(made == 12);
  auto a = f.Create(infos[0]), b = f.Create(infos[0]);
  auto last = Metal(b);
  a = nullptr, b = nullptr;
  EXPECT(Metal(f.Create(infos[0])) == last);
}

// a texture released while its upload runs is not written by the next one's until that has run
static void
Uploads() {
  Fixture f;
  uploaded = 4;
  auto older = f.Create(f.Info(), 4), newer = f.Create(f.Info(), 6);
  auto done = Metal(older), running = Metal(newer);
  older = nullptr, newer = nullptr;
  auto first = f.Create(f.Info(), 7);
  EXPECT(Metal(first) == done && asked == 1);
  auto second = f.Create(f.Info(), 7);
  EXPECT(Metal(second) != running && made == 3);
  uploaded = 6;
  EXPECT(Metal(f.Create(f.Info(), 8)) == running && made == 3);
}

// a reused texture's views are of its own descriptions, not the released one's of the same number
static void
Views() {
  Fixture f;
  auto info = f.Info();
  info.mipmap_level_count = 3;
  auto view = [](Texture &texture, unsigned level) -> TextureView & {
    return texture.view(texture.createView(
        {.format = WMTPixelFormatBGRA8Unorm, .type = WMTTextureType2D, .firstMiplevel = level, .miplevelCount = 1}
    ));
  };
  auto texture = f.Create(info);
  auto metal = Metal(texture);
  for (unsigned level : {0, 1, 2})
    EXPECT(view(*texture, level).key.mip_start == level);
  // an encoder's reference outlives the texture's
  Rc<TextureAllocation> encoded = texture->current();
  texture = nullptr;
  EXPECT(!pooled && encoded->texture().handle == metal);
  encoded = nullptr;
  EXPECT(pooled);
  texture = f.Create(info);
  EXPECT(Metal(texture) == metal && texture->current()->descriptor == texture.ptr());
  for (unsigned level : {2, 0, 1}) {
    auto &made_view = view(*texture, level);
    EXPECT(made_view.key.mip_start == level && made_view.allocation == texture->current());
  }
}

// a shader that declares an array, or none, gets a view of that type, which is the bound view where that is one
static void
ArrayViews() {
  Fixture f;
  auto info = f.Info();
  info.type = WMTTextureType2DArray;
  info.array_length = 6;
  auto texture = f.Create(info);
  EXPECT(texture->checkViewUseArray(texture->fullView, true) == texture->fullView);
  for (auto [single, array] : {std::pair(WMTTextureType1D, WMTTextureType1DArray),
                               std::pair(WMTTextureType2D, WMTTextureType2DArray),
                               std::pair(WMTTextureType2DMultisample, WMTTextureType2DMultisampleArray),
                               std::pair(WMTTextureTypeCube, WMTTextureTypeCubeArray)}) {
    auto bound = texture->createView(
        {.format = WMTPixelFormatBGRA8Unorm, .type = single, .arraySize = single == WMTTextureTypeCube ? 6u : 1u}
    );
    EXPECT(texture->checkViewUseArray(bound, false) == bound);
    auto other = texture->checkViewUseArray(bound, true);
    EXPECT(texture->textureType(other) == array && texture->checkViewUseArray(other, true) == other);
    EXPECT(texture->checkViewUseArray(other, false) == bound);
  }
  auto volume = texture->createView({.format = WMTPixelFormatBGRA8Unorm, .type = WMTTextureType3D});
  EXPECT(texture->checkViewUseArray(volume, false) == volume);
}

// the longest parked makes room, and leaves the set at a commit; one larger than the pool is never kept
static void
Cap() {
  Fixture f(3 * 4096 * 4);
  std::vector<Rc<Texture>> textures;
  std::vector<obj_handle_t> metal;
  auto other = f.Info();
  other.usage = WMTTextureUsage(WMTTextureUsageShaderRead | WMTTextureUsageRenderTarget);
  for (int i = 0; i < 5; i++) {
    textures.push_back(f.Create(i % 2 ? other : f.Info()));
    metal.push_back(Metal(textures[i]));
  }
  f.residency->Commit();
  for (auto &texture : textures)
    texture = nullptr;
  EXPECT(pooled == 3 * 4096 * 4 && Member(metal[0]) && Exists(metal[0]) && Exists(metal[1]));
  f.residency->Commit();
  for (int i = 0; i < 5; i++)
    EXPECT(Exists(metal[i]) == (i >= 2) && Member(metal[i]) == (i >= 2));
  auto large = f.Create(f.Info(200));
  auto handle = Metal(large);
  large = nullptr;
  EXPECT(!Exists(handle) && pooled == 3 * 4096 * 4);
  // 4 GiB, which the bridge says is nothing
  auto info = f.Info(16384);
  info.array_length = 4;
  large = f.Create(info);
  handle = Metal(large);
  large = nullptr;
  EXPECT(!Exists(handle));
}

// what was parked more than 2 seconds ago goes; what was not stays
static void
Age() {
  Fixture f;
  auto old = f.Create(f.Info()), young = f.Create(f.Info(32));
  auto old_metal = Metal(old), young_metal = Metal(young);
  f.residency->Commit();
  f.pool->age();
  old = nullptr;
  ticks += D3D11TexturePool::kAge;
  young = nullptr;
  f.pool->age();
  f.residency->Commit();
  EXPECT(Exists(old_metal) && commits == 1);
  ticks += 1;
  f.pool->age();
  EXPECT(Member(old_metal));
  f.residency->Commit();
  EXPECT(!Exists(old_metal) && Member(young_metal) && commits == 2);
  EXPECT(f.pool->age(0) == 32 * 32 * 4 && !f.pool->age(0));
  f.residency->Commit();
  EXPECT(!Exists(young_metal) && !pooled);
}

// macOS short of memory: nothing is held back
static void
Pressure() {
  Fixture f;
  auto texture = f.Create(f.Info());
  f.residency->Commit();
  pressed = true;
  auto metal = Metal(texture);
  texture = nullptr;
  f.residency->Commit();
  EXPECT(!Exists(metal) && !pooled);
}

// one Metal could not make is not kept for the next
static void
Refused() {
  Fixture f;
  refused = true;
  EXPECT(!Metal(f.Create(f.Info())));
  refused = false;
  EXPECT(Metal(f.Create(f.Info())));
}

// an allocation may outlive the device's pool, and be the last to hold the set
static void
Teardown() {
  {
    Fixture f;
    auto alive = f.Create(f.Info()), parked = f.Create(f.Info(32));
    f.residency->Commit();
    parked = nullptr;
    f.pool->close();
    EXPECT(!pooled && f.pool.use_count() == 2);
    f.pool.reset();
    f.residency.reset();
    gone = true;
    EXPECT(Exists(Metal(alive)));
    alive = nullptr;
  }
}

// threads that make textures, one that releases what the GPU is done with, and the presents' and the queue's calls
static void
Threads() {
  Fixture f(6 * 4096 * 4);
  std::mutex mutex;
  std::vector<Rc<TextureAllocation>> retired;
  std::set<obj_handle_t> used;
  std::atomic<bool> done = false;
  std::atomic<uint64_t> upload = 0;
  auto retire = [&] {
    std::vector<Rc<TextureAllocation>> batch;
    std::lock_guard lock(mutex);
    batch.swap(retired);
    for (auto &allocation : batch)
      EXPECT(used.erase(allocation->texture().handle));
  };
  std::thread finish([&] {
    while (!done) {
      retire();
      uploaded = upload.load();
    }
  });
  std::thread present([&] {
    while (!done) {
      ticks += 100;
      f.pool->age();
      f.residency->Commit();
    }
  });
  std::vector<std::thread> threads;
  for (int t = 0; t < 2; t++)
    threads.emplace_back([&] {
      for (int i = 0; i < 1500; i++) {
        auto texture = f.Create(f.Info(i % 3 ? 64 : 32), ++upload);
        texture->view(texture->createView({.format = WMTPixelFormatBGRA8Unorm_sRGB, .type = WMTTextureType2D}));
        f.residency->Commit();
        EXPECT(Member(Metal(texture)));
        std::lock_guard lock(mutex);
        // no other texture has the memory meanwhile
        EXPECT(used.insert(Metal(texture)).second);
        retired.push_back(texture->current());
      }
    });
  for (auto &thread : threads)
    thread.join();
  done = true;
  finish.join();
  present.join();
  retire();
}

int
main() {
  SteadyState();
  Descriptions();
  Uploads();
  Views();
  ArrayViews();
  Cap();
  Age();
  Pressure();
  Refused();
  Teardown();
  Threads();
  std::puts("passed");
}
