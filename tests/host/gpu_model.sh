#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '/^    gpu_model_ = /p' src/d3d12/d3d12_device.cpp > "$tmp/init.inc"
sed -n '/^  GetGPUModel()/,/^  }$/p' src/d3d12/d3d12_device.cpp | sed 's/^  GetGPUModel() override/  uint64_t GetGPUModel()/' > "$tmp/get.inc"
sed -n '/^  bytes("d3d12", /,/^  bytes(name, /p' src/d3d12/d3d12_pipeline_graphics.cpp > "$tmp/shader.inc"
sed -n '/^    hash("d3d12 ray", /p' src/d3d12/d3d12_state_object.cpp > "$tmp/ray.inc"
sed -n '/^    uint64_t adapter = /p' src/d3d12/d3d12_pipeline_compute.cpp > "$tmp/write.inc"
sed -n '/^    if (adapter != /,/ADAPTER_NOT_FOUND;$/p' src/d3d12/d3d12_pipeline_compute.cpp > "$tmp/read.inc"
for part in "$tmp"/*.inc; do
  [ -s "$part" ] || { echo "$(basename "$part"): its source is not found"; exit 1; }
done
"${CC:-cc}" -g -O1 -Isrc/util -c src/util/sha1/sha1.c -o "$tmp/sha1.o"
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all -I"$tmp" -Isrc/util \
  tests/host/gpu_model.cpp src/util/sha1/sha1_util.cpp "$tmp/sha1.o" -o "$tmp/test"
timeout 30 "$tmp/test"
