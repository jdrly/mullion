#include "../dxbc_hash.hpp"
#include "DXBCParser/BlobContainer.h"
#include "d3d12.h"
#include "sha1/sha1_util.hpp"
#include "util_md5.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>

namespace mullion {
using std::mutex;
using std::shared_mutex;

struct MTLD3D12Device {
  struct {
    mullion::mutex mutex;
    std::unordered_map<Sha1Digest, std::weak_ptr<const std::string>> bytes;
  } kept_shaders;
  std::shared_ptr<const std::string> KeepShader(D3D12_SHADER_BYTECODE code);
};

#include "shader_container.inc"
}

int
main() {
  using namespace mullion;
  uint32_t words[] = {microsoft::DXBC_FOURCC_NAME, 0, 0, 0, 0, 1, 56, 1, 36,
                      microsoft::DXBC_GenericShaderEx, 12, 0x50, 3, 0x0100003e};
  std::string bytes(reinterpret_cast<const char *>(words), sizeof(words));
  dxbc::sign(bytes);
  const auto size = bytes.size();
  const auto digest = Sha1HashState::compute(bytes.data(), size);
  bytes.append("tail");
  int failures = 0;
  auto check = [&](bool ok, const char *what) {
    if (!ok) {
      std::printf("FAILED: %s\n", what);
      failures++;
    }
  };
  auto check_range = [&](size_t supplied, size_t expected, const char *what) {
    check(ShaderContainerLength(bytes.data(), supplied) == expected, what);
    check(ShaderDigest(bytes.data(), supplied) == Sha1HashState::compute(bytes.data(), expected), what);
  };
  check(ShaderContainerLength(nullptr, size) == size, "null pointer leaves length unchanged");
  check_range(bytes.size(), size, "digest excludes trailing bytes");
  MTLD3D12Device device;
  auto kept = device.KeepShader({bytes.data(), bytes.size()});
  check(*kept == bytes.substr(0, size), "only container bytes kept");
  check(device.KeepShader({bytes.data(), size}) == kept, "same container shares its copy");
  check_range(size, size, "valid container SHA1 and size");
  check(ShaderContainerHolds(bytes.data(), size), "signed container accepted");
  check(ShaderDigest(bytes.data(), size) == digest, "validated container SHA1");
  check(!ShaderContainerHolds(bytes.data(), bytes.size()), "trailing bytes rejected");
  check_range(size - 1, size - 1, "declared length exceeds supplied size");
  check(!ShaderContainerHolds(bytes.data(), size - 1), "truncated container rejected");
  bytes[0] = 'X';
  check_range(bytes.size(), bytes.size(), "wrong magic ignores declared length");
  check(!ShaderContainerHolds(bytes.data(), size), "wrong magic rejected");
  bytes[0] = 'D';
  bytes[24] = 0;
  for (size_t n = 0; n < 28; n++)
    check_range(n, n, "incomplete size field");
  check_range(28, 0, "complete size field");
  check(!ShaderContainerHolds(bytes.data(), size), "zero declared length rejected");
  return failures != 0;
}
