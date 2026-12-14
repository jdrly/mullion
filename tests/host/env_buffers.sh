#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '
  /^std::string getEnvVar(/,/^}$/p
  /^std::string getExePath(/,/^}$/p
' src/util/util_env.cpp > "$tmp/env.inc"
echo 'using WCHAR = wchar_t;' > "$tmp/unknwn.h"
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all \
  -I"$tmp" -Isrc/util tests/host/env_buffers.cpp src/util/util_string.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
