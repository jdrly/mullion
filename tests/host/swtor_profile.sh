#!/bin/sh
# host_swtor_profile without meson, and its controls: the profile without each default has to fail on that default
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
device=src/d3d12/d3d12_device.cpp
sed -n -e '/case D3D12_FEATURE_D3D12_OPTIONS5:/,/^    }/p' \
  -e '/case D3D12_FEATURE_FEATURE_LEVELS:/,/^    }/p' -e '/case D3D12_FEATURE_ARCHITECTURE:/,/^    }/p' \
  -e '/case D3D12_FEATURE_ARCHITECTURE1:/,/^    }/p' "$device" > "$tmp/profile_queries.inc"
sed -n '/^    immediate_markers = /,/reportUMA=False/p' "$device" > "$tmp/profile_options.inc"
for part in "$tmp"/*.inc; do
  [ -s "$part" ] || { echo "$(basename "$part"): its source is not found"; exit 1; }
done
compile() {
  "${CXX:-c++}" -std=c++20 -g -O1 -D__cdecl= -I"$tmp" -Isrc/util/config -Iinclude/native/windows \
    -Iinclude/native/directx "$@"
}
compile -c tests/host/swtor_profile.cpp -o "$tmp/probe.o"
compile "$tmp/probe.o" src/util/config/config.cpp -o "$tmp/probe"
python3 -B tests/host/swtor_profile.py "$tmp/probe"

# control <option> <what the test has to say without it>
control() {
  sed "/{ \"d3d12\.$1\", /d" src/util/config/config.cpp > "$tmp/config.cpp"
  ! cmp -s "$tmp/config.cpp" src/util/config/config.cpp || { echo "$1 is not in the profile"; exit 1; }
  compile "$tmp/probe.o" "$tmp/config.cpp" -o "$tmp/broken"
  if python3 -B tests/host/swtor_profile.py "$tmp/broken" > "$tmp/out" 2>&1; then
    echo "passed without $1"
    exit 1
  fi
  grep -q "failed: swtor_RC2.exe expected $2" "$tmp/out" || { cat "$tmp/out"; exit 1; }
}
control immediateMarkers 'immediateMarkers=off, got 1'
control reportUMA 'UMA=off, got 1 1'
