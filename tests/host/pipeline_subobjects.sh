#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '
  /^PipelineStateStream::Parse(/,/^}$/ {
    /^  uint[0-9]*_t defined_type = 0;/,/^  if (desc_cs.CS.pShaderBytecode/ {
      /^#define GET_STREAM_DATA/,/^  }$/c\
    stream_start += sizeof(type);\
  }
      /^  if (desc_cs.CS.pShaderBytecode/d
      p
    }
  }
' src/d3d12/d3d12_device.cpp > "$tmp/mask.inc"
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=undefined,address -fno-sanitize-recover=all \
  -I"$tmp" tests/host/pipeline_subobjects.cpp -o "$tmp/test"
timeout 30 "$tmp/test"
