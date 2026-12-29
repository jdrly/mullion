#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '/^ZeroDepthStencil(/,/^}$/p' src/d3d12/d3d12_texture.cpp > "$tmp/zero.inc"
sed -n '/^      if (!pHeap && !pTexture/,/ZeroDepthStencil(/p' src/d3d12/d3d12_texture.cpp \
  > "$tmp/made.inc"
sed -n '/^    bool bounds_tested = /,/;$/p' src/d3d12/d3d12_command_list.cpp > "$tmp/tested.inc"
for part in "$tmp"/*.inc; do
  [ -s "$part" ] || { echo "$(basename "$part"): its source is not found"; exit 1; }
done
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all -I"$tmp" \
  -Iinclude/native/windows -Iinclude/native/directx tests/host/depth_stencil_start.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
