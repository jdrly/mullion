#include "../../src/mullion/mullion_cache_identity.hpp"
#include <cstdio>
#include <memory>
#include <vector>

using namespace mullion;

constexpr int AIRCONV_VERSION = 1, S_OK = 0, D3D12_ERROR_ADAPTER_NOT_FOUND = 1;

struct Name {
  std::string text;
  std::string getUTF8String() const { return text; }
};

struct Metal {
  std::string model;
  uint64_t boot_id;
  Name name() const { return {model}; }
  uint64_t registryID() const { return boot_id; }
};

struct Device {
  Metal metal;
  uint64_t gpu_model_ = 0;
  Device(std::string model, uint64_t boot_id) : metal{std::move(model), boot_id} {
#include "init.inc"
  }
  Metal GetMTLDevice() const { return metal; }
#include "get.inc"
};

static const cache::Identity &
ShaderCacheIdentity() {
  static const cache::Identity identity{std::string(64, 'a'), "25B78"};
  return identity;
}

static Sha1Digest
ShaderKey(Device *device) {
  const char *name = "vs_main";
  std::vector<int> shaders(2);
  Sha1HashState h;
  auto hash = [&](const auto &...values) { (h.update(values), ...); };
  auto bytes = [&](const void *data, size_t size) {
    h.update(uint64_t(size));
    h.update(data, size);
  };
#include "shader.inc"
  return h.final();
}

static Sha1Digest
RayKey(Device *device_) {
  struct Library {
    Sha1Digest digest{};
  };
  struct {
    std::shared_ptr<Library> library = std::make_shared<Library>();
  } shader;
  Sha1HashState h;
  auto hash = [&](const auto &...values) { (h.update(values), ...); };
#include "ray.inc"
  return h.final();
}

static int
LoadLibrary(Device *saved_on, Device *loaded_on) {
  auto device_ = saved_on;
#include "write.inc"
  device_ = loaded_on;
#include "read.inc"
  return S_OK;
}

static int failures = 0;

static void
check(bool ok, const char *what) {
  if (!ok)
    failures++, std::printf("failed: %s\n", what);
}

int
main() {
  Device before("Apple M1", 0x100000421), after("Apple M1", 0x100000533), other("Apple M4 Max", 0x100000421);
  check(ShaderKey(&before) == ShaderKey(&after), "a restart keeps a converted shader's key");
  check(RayKey(&before) == RayKey(&after), "a restart keeps a ray shader's key");
  check(LoadLibrary(&before, &after) == S_OK, "a restart keeps a pipeline library");
  check(ShaderKey(&before) != ShaderKey(&other), "another GPU gives a converted shader another key");
  check(RayKey(&before) != RayKey(&other), "another GPU gives a ray shader another key");
  check(LoadLibrary(&before, &other) == D3D12_ERROR_ADAPTER_NOT_FOUND, "another GPU refuses a pipeline library");
  std::printf("gpu model %s\n", failures ? "failed" : "passed");
  return failures != 0;
}
