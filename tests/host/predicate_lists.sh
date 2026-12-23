#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
queue=src/d3d12/d3d12_command_queue.cpp
sed -n '/^    const uint32_t \*decided = /,/^    \/\/ a list/p' "$queue" > "$tmp/state.inc"
sed -n '/^        case EncoderType::Predicate: {/,/^        }$/p' "$queue" > "$tmp/predicate.inc"
sed -n '/^        \[&\](size_t list, EncoderData \*start, /,/^        }$/p' "$queue" > "$tmp/serial.inc"
for part in "$tmp"/*.inc; do
  [ -s "$part" ] || { echo "$(basename "$part"): its source is not found"; exit 1; }
done
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all -I"$tmp" \
  -Iinclude/native/windows -Iinclude/native/directx tests/host/predicate_lists.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
