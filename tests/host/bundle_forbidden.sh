#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
src=src/d3d12/d3d12_command_list.cpp
python3 - "$src" > "$tmp/list.inc" <<'PY'
import re
import sys
from pathlib import Path

source = Path(sys.argv[1]).read_text()
guard = re.search(r'^#define DROP_IF_BUNDLED\(\).*?while \(false\)', source, re.M | re.S)
if guard:
    print(guard[0])
print('bool', re.search(r'  Bundled\(\) const .*?\n  }', source, re.S)[0])
print(re.search(r'  template <typename Call>\s+bool\s+Record\(.*?\n  }', source, re.S)[0])
for name in ('ExecuteBundle', 'RSSetViewports'):
    print('void', re.search(r'^  ' + name + r'\(.*?\n  };', source, re.M | re.S)[0])
for name in ('DrawInstanced', 'Dispatch', 'SetGraphicsRoot32BitConstant'):
    print('void', re.search(r'^  ' + name + r'\(.*?\n      return;', source, re.M | re.S)[0],
          'executed.emplace_back(__func__); }')

names = """
ClearState ClearDepthStencilView ClearRenderTargetView ClearUnorderedAccessViewUint ClearUnorderedAccessViewFloat
CopyBufferRegion CopyTextureRegion CopyResource CopyTiles AtomicCopyBufferUINT AtomicCopyBufferUINT64
DiscardResource ResourceBarrier Barrier ResolveSubresource ResolveSubresourceRegion ResolveQueryData SetPredication
BeginQuery EndQuery SOSetTargets OMSetRenderTargets RSSetScissorRects BeginRenderPass EndRenderPass
SetSamplePositions SetProtectedResourceSession InitializeMetaCommand ExecuteMetaCommand
BuildRaytracingAccelerationStructure EmitRaytracingAccelerationStructurePostbuildInfo CopyRaytracingAccelerationStructure
""".split()
for name in names:
    body = re.search(r'void STDMETHODCALLTYPE\s+' + name + r'\([^)]*\)\s*\{\s*(DROP_IF_BUNDLED\(\);)?', source)
    print(f'void {name}() {{ {body[1] or ""} executed.emplace_back(__func__); }}')
print('void check() {')
for name in names:
    print(f'checkCall("{name}", [&] {{ {name}(); }});')
print('}')
PY
"${CXX:-c++}" -std=c++20 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I"$tmp" tests/host/bundle_forbidden.cpp -o "$tmp/test"
"$tmp/test"
