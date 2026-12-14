#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '/^template <typename Class> class Reference :/,/^};/p' src/winemetal/Metal.hpp > "$tmp/reference.inc"
sed -n '
  /^  bool residency_dirty_/,/^  std::vector<.*> residency_additions_;/p
  /^  AddResidency(/,/^  }$/p
  /^  RemoveResidency(/,/^  }$/p
  /^  ApplyResidencyChanges(/,/^  }$/p
  /^  CommitResidency(/,/^  }$/p
  /^  RegisterResidency(/,/^  }$/p
  /^  UnregisterResidency(/,/^  }$/p
' src/d3d12/d3d12_device.cpp | sed -E '
  s/^  ([A-Z][a-z]+Residency(Changes)?)\(/  void \1(/
  s/^  void ((UnregisterResidency|RegisterResidency))/  int \1/
  s/ final \{/ {/
' > "$tmp/device.inc"
"${CXX:-c++}" -std=c++20 -g -O1 -pthread -fsanitize=thread -I"$tmp" tests/host/residency.cpp -o "$tmp/test"
TSAN_OPTIONS=halt_on_error=1 timeout 30 "$tmp/test"
