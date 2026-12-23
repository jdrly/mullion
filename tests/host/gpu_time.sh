#!/bin/sh
# the last run is the control: SettleFeedback as it was, without the late buffer's time, has to fail
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
queue=src/d3d12/d3d12_command_queue.cpp
{ echo '  static void'; sed -n '/^  CountGPUTime(/,/^  }$/p' "$queue"; } > "$tmp/count.inc"
{ echo '  void'; sed -n '/^  SettleFeedback(bool wait) {/,/^  }$/p' "$queue"; } > "$tmp/settle.inc"
grep -B1 'CountGPUTime(inflight.cmdbuf);' "$queue" > "$tmp/completed.inc"
sed -n '/^      if (status <= WMTCommandBufferStatusScheduled) {$/,/^      }$/p' "$queue" > "$tmp/unsettled.inc"
grep -q 'CountGPUTime(cmdbuf);' "$tmp/settle.inc"
grep -q 'if (status == WMTCommandBufferStatusCompleted)' "$tmp/completed.inc"
grep -q 'unsettled_.emplace_back' "$tmp/unsettled.inc"
build() {
  "${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all -I"$tmp" \
    tests/host/gpu_time.cpp -o "$tmp/$1"
}
build test
timeout 30 "$tmp/test"
sed '/^      if (status == WMTCommandBufferStatusCompleted)$/,/;$/d' "$tmp/settle.inc" > "$tmp/broken.inc"
mv "$tmp/broken.inc" "$tmp/settle.inc"
build control
if timeout 30 "$tmp/control" > "$tmp/out" 2>&1; then
  echo "passed without the late buffer's time"
  exit 1
fi
grep -q "^failed: Metal 3: the late buffer's 7 ms are counted$" "$tmp/out" || { cat "$tmp/out"; exit 1; }
