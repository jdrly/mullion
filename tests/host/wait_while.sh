#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${CXX:-c++}" -std=c++20 -g -O1 -pthread -fsanitize=thread -Isrc/util tests/host/wait_while.cpp -o "$tmp/test"
TSAN_OPTIONS=halt_on_error=1 timeout 30 "$tmp/test"
