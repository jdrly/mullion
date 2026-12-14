#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
source=src/mullion/mullion_dynamic.cpp
sed -n '/^constexpr size_t kMaxIdleDynamicAllocations/p' "$source" > "$tmp/cap.inc"
sed -n '/^DynamicBuffer::allocate(/,/^}$/ {
  /^  if (!fifo.empty()/,/^  }$/p
}' "$source" > "$tmp/buffer.inc"
sed -n '/^DynamicLinearTexture::allocate(/,/^}$/ {
  /^  for (;;)/,/^  }$/p
}' "$source" > "$tmp/texture.inc"
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all \
  -I"$tmp" tests/host/dynamic_pool_cap.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
