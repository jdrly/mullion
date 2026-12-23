#!/bin/sh
# the last three runs are the controls: markers that count as copies, region copies that aren't counted, and resolves
# that count as region copies, have to fail
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
list=src/d3d12/d3d12_command_list.cpp
sed -n '/^  InvalidateCurrentPass(/,/^  }$/p' src/d3d12/d3d12_command_allocator.hpp > "$tmp/invalidate.inc"
sed -n '/^  struct PredicatedPasses {/,/^  };$/p' "$list" > "$tmp/predicated.inc"
sed -n '/^  PreBlit(/,/^  }$/p' "$list" > "$tmp/preblit.inc"
sed -n '/^  CountRegion(/,/^  }$/p' "$list" > "$tmp/region.inc"
sed -n '/^  CopyBufferRegion($/,/^  };$/p' "$list" > "$tmp/copy.inc"
sed -n '/^  WriteBufferImmediate($/,/^  }$/p' "$list" > "$tmp/immediate.inc"
sed -n '/^  struct Marker {/,/^  std::vector<Marker> markers_;$/p' "$list" > "$tmp/marker.inc"
sed -n '/^  WriteMarkers() {/,/^  }$/p' "$list" > "$tmp/markers.inc"
sed -n '/^  WriteImmediate($/,/^  }$/p' "$list" > "$tmp/write.inc"
# only its first part, which copies a source with one sample
{ sed -n '/^  ResolveSubresourceRegion($/,/^    PredicatedPasses predicated(this, transfer::Resolve);$/p' "$list"; echo "  }"; } > "$tmp/resolve.inc"
for part in "$tmp"/*.inc; do
  [ -s "$part" ] || { echo "$(basename "$part"): its source is not found"; exit 1; }
done
build() {
  "${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all -I"$tmp" \
    tests/host/pass_reasons.cpp -o "$tmp/$1"
}
build test
timeout 30 "$tmp/test"

# control <file> <sed script> <what the test has to say>
control() {
  cp "$tmp/$1" "$tmp/kept"
  sed "$2" "$tmp/kept" > "$tmp/$1"
  ! cmp -s "$tmp/kept" "$tmp/$1" || { echo "the control of $1 changes nothing"; exit 1; }
  build control
  cp "$tmp/kept" "$tmp/$1"
  if timeout 30 "$tmp/control" > "$tmp/out" 2>&1; then
    echo "passed with $1 broken"
    exit 1
  fi
  grep -q "^failed: $3" "$tmp/out" || { cat "$tmp/out"; exit 1; }
}
control markers.inc 's/, transfer::Marker//' 'markers end a pass as markers'
control region.inc 's/++allocator_.*;/;/' 'a region copy counts'
control resolve.inc 's/helper_reason_ = transfer::Resolve;/helper_reason_ = outer;/' 'a resolve of a source with one sample'
