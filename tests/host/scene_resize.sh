#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '/^MTLD3D12Device::SceneScaling::Resize(/,/^}$/p' src/d3d12/d3d12_texture.cpp > "$tmp/resize.inc"
[ -s "$tmp/resize.inc" ] || { echo "SceneScaling::Resize is not found"; exit 1; }
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all -I"$tmp" \
  -Iinclude/native/windows -Iinclude/native/directx tests/host/scene_resize.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
