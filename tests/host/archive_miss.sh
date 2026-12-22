#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '/^  Archived(Info info, /,/^  }$/p' src/d3d12/d3d12_device.hpp > "$tmp/archived.inc"
[ -s "$tmp/archived.inc" ] || { echo "Archived is not found"; exit 1; }
"${CXX:-c++}" -std=c++20 -g -O1 -pthread -fsanitize=undefined,address -fno-sanitize-recover=all -I"$tmp" \
  tests/host/archive_miss.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
