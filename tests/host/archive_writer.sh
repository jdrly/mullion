#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
device=src/d3d12/d3d12_device.cpp
sed -n '
  /  std::vector<WMT::Reference<WMT::BinaryArchive>> archives_;/,/  mullion::thread archive_writer_;/p
  /^  ArchivePipeline(/,/^  }$/p
  /^  OpenArchiveAhead()/,/^  }$/p
  /^  WriteArchive()/,/^  }$/p
' "$device" | sed -E 's/^  (ArchivePipeline|OpenArchiveAhead|WriteArchive)\(/  void \1(/;s/ override \{/ {/' > "$tmp/writer.inc"
sed -n '/^    if (archive_opener_)/,/^    }$/p' "$device" > "$tmp/stop.inc"
sed -n '
  /^  Cancel()/,/^  }$/p
  /^  Run()/,/^  }$/p
  /^  enum class State/p
  /^  Make()/,/^  }$/p
  /^  std::function<void()> make_;/,/^  std::atomic_bool done_/p
' src/d3d12/d3d12_deferred_pipeline.hpp | sed -E 's/^  (Cancel|Run|Make)\(/  void \1(/' > "$tmp/deferred.inc"
"${CXX:-c++}" -std=c++20 -g -O1 -pthread -fsanitize=thread -I"$tmp" tests/host/archive_writer.cpp -o "$tmp/test"
TSAN_OPTIONS=halt_on_error=1 timeout 30 "$tmp/test"
