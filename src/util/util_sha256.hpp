#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace mullion {

using Sha256Digest = std::array<uint8_t, 32>;

// SHA-256 (FIPS 180-4) of `size` bytes
Sha256Digest Sha256(const void *data, size_t size);

} // namespace mullion
