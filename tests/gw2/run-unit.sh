#!/usr/bin/env bash
# compiles and runs every test in this directory for the host, without a GPU, Windows or Wine, four at a time:
#   tests/gw2/run-unit.sh
# each .cpp file here is a program of its own, which passes by returning 0. a new one needs no list. it is built with
# the include paths below, once with the address and undefined behaviour sanitizers and once with the thread sanitizer,
# and can use src/util's SHA-1. nothing else is linked: what a header needs beyond that the test defines itself. CXX and
# CC name other compilers than g++ and gcc. bash 3.2 runs it too, macOS's own
set -euo pipefail
cd "$(dirname "$0")/../.."

# without the unused parameters meson.build doesn't warn of either: the headers' stand-ins for Windows have them
cxx=("${CXX:-g++}" -std=c++20 -g -Wall -Wextra -Werror -Wno-unused-parameter -fno-sanitize-recover=all -pthread
  -Isrc/d3d11 -Isrc/mullion -Isrc/util -Isrc/winemetal -isystem include/native/windows)

one() {
  local sanitize=$1 source=$2 out=$3 name program start=$SECONDS
  name="$(basename "$source" .cpp) ($sanitize)"
  program="$out/$(basename "$source" .cpp)-${sanitize%%,*}"
  if "${cxx[@]}" "-fsanitize=$sanitize" "$source" "$out/sha1-$sanitize.a" -o "$program" >"$program.log" 2>&1 &&
    "$program" >>"$program.log" 2>&1; then
    echo "ok: $name, $((SECONDS - start)) s"
  else
    # in one write, so that the tests running beside it don't come between its lines
    printf '%s\n' "FAILED: $name"$'\n'"$(cat "$program.log")"
    return 1
  fi
}

if [ "${1:-}" = --one ]; then
  shift
  one "$@"
  exit
fi

compgen -G 'tests/gw2/*.cpp' >/dev/null || { echo "no tests in tests/gw2" >&2; exit 1; }
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
for sanitize in address,undefined thread; do
  "${CC:-gcc}" -g "-fsanitize=$sanitize" -fno-sanitize-recover=all -c src/util/sha1/sha1.c -o "$out/sha1.o"
  "${cxx[@]}" "-fsanitize=$sanitize" -c src/util/sha1/sha1_util.cpp -o "$out/sha1_util.o"
  ar rcs "$out/sha1-$sanitize.a" "$out/sha1.o" "$out/sha1_util.o"
done
for source in tests/gw2/*.cpp; do
  printf '%s\n' "address,undefined $source $out" "thread $source $out"
done | xargs -n 3 -P 4 tests/gw2/run-unit.sh --one || { echo "tests/gw2: failed" >&2; exit 1; }
echo "tests/gw2: all passed"
