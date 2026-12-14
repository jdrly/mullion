#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '
  /^  EndRenderPass() {/,/^  }$/ {
    /^    for (auto .* : pass_resolves_)/,/^    pass_resolves_\.clear();/ {
      /^    pass_resolves_\.clear();/d
      p
    }
  }
' src/d3d12/d3d12_command_list.cpp > "$tmp/resolve.inc"
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all \
  -I"$tmp" tests/host/render_pass_resolve_rect.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
