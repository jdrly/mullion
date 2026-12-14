#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
src=src/d3d12/d3d12_command_list.cpp
sed -n '/^static sw::Switch<bool> kDiscards{/,/^}$/p' "$src" > "$tmp/switch.inc"
sed -n '
  / pass_discards_;$/p
  / discarded_;$/p
  /const EncoderData \*discard_last_/p
  /^  void STDMETHODCALLTYPE DiscardResource(/,/^  };/p
  /^  DiscardTexture(/,/^  }$/p
' "$src" | sed 's/^  DiscardTexture(/  void DiscardTexture(/' > "$tmp/list.inc"
sed -n '
  /^      bool discards = !discarded_/,/^      };/p
  /^        rt.load_action = discarded(/p
' "$src" > "$tmp/load.inc"
sed -n '
  /^    auto bound = .*D3D12_RENDER_PASS_BEGINNING_ACCESS/,/^    };/p
  /^    if (!DiscardsTextures() || (Flags/,/^  }$/ { /^  }$/!p; }
' "$src" > "$tmp/begin.inc"
sed -n '/^    for (auto texture : pass_discards_)/,/^    pass_discards_.clear();/p' "$src" > "$tmp/end.inc"
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I"$tmp" tests/host/discard_dontcare.cpp -o "$tmp/test"
unset MULLION_D3D12_DISCARDS
for stats in 0 1; do
  MULLION_STATS=$stats "$tmp/test" 0
  MULLION_STATS=$stats MULLION_D3D12_DISCARDS=0 "$tmp/test" 0
  MULLION_STATS=$stats MULLION_D3D12_DISCARDS=1 "$tmp/test" 1
done
