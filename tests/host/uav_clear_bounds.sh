#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
source=src/d3d12/d3d12_command_list.cpp
sed -n '
  /^  FillBufferClear(/,/^  }$/ {
    /^      return false;/,/^    D3D12_RECT whole/ {
      /^      return false;/d
      p
    }
  }
' "$source" > "$tmp/blit.inc"
sed -n '
  /^  ClearUAVRectangles(/,/^  }$/ {
    /^      auto &slice = Descriptor.UAVBuffer.slice;/,/^    }$/ {
      /^    }$/d
      p
    }
  }
' "$source" > "$tmp/compute.inc"
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all \
  -I"$tmp" tests/host/uav_clear_bounds.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
