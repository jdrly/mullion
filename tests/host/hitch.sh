#!/bin/sh
# host_hitch without meson, and its control: scopes that only their own thread counts have to fail on offPresent
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/src/mullion" "$tmp/tests/host"
cp tests/host/hitch.cpp "$tmp/tests/host"
cp src/mullion/mullion_stats.hpp src/mullion/mullion_hitch.hpp "$tmp/src/mullion"
build() {
  "${CXX:-c++}" -std=c++20 -g -O1 -pthread -fsanitize=undefined,address -fno-sanitize-recover=all \
    "$tmp/tests/host/hitch.cpp" -o "$tmp/$1"
}
build test
timeout 30 "$tmp/test" tests/swtor/fixtures/session.log
sed '/^    counters\.scope/d' src/mullion/mullion_hitch.hpp > "$tmp/src/mullion/mullion_hitch.hpp"
! cmp -s "$tmp/src/mullion/mullion_hitch.hpp" src/mullion/mullion_hitch.hpp || { echo "the control changes nothing"; exit 1; }
build control
if timeout 30 "$tmp/control" tests/swtor/fixtures/session.log > "$tmp/out" 2>&1; then
  echo "passed without the other threads' scopes"
  exit 1
fi
grep -q '^  .* | offPresent: create=2/15.0ms' "$tmp/out" || { cat "$tmp/out"; exit 1; }
