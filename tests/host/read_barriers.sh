#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
source=src/d3d12/d3d12_command_list.cpp
sed -n '/^static sw::Switch<bool> kSkipReadBarriers/p' "$source" > "$tmp/switch.inc"
sed -n '
  /void STDMETHODCALLTYPE ResourceBarrier(/,/^  };/ {
    /^    WriteMarkers();/,/^    constexpr auto uav/ {
      /^    WriteMarkers();/d
      /^    constexpr auto uav/d
      p
    }
  }
' "$source" > "$tmp/order.inc"
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all \
  -I"$tmp" tests/host/read_barriers.cpp -o "$tmp/test"
unset MULLION_D3D12_SKIP_READ_BARRIERS
timeout 30 "$tmp/test"
MULLION_D3D12_SKIP_READ_BARRIERS=0 timeout 30 "$tmp/test"
MULLION_D3D12_SKIP_READ_BARRIERS=1 timeout 30 "$tmp/test" enabled
