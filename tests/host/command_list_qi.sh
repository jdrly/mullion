#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '/^  QueryInterface(REFIID riid, void \*\*ppvObject) {$/,/^  }$/p' \
  src/d3d12/d3d12_command_list.cpp > "$tmp/query.inc"
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all \
  -I"$tmp" tests/host/command_list_qi.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
