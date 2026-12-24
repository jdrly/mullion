#!/usr/bin/env python3
"""The checks on the build as the Stage step of .github/workflows/swtor-arm64.yml leaves it. Reads files only. Prints one
line per check, "ok" or "FAIL", and exits 1 when one fails:

- <dist> holds exactly the files the archive ships;
- the aarch64-windows DLLs are ARM64 images (.github/check-arm64x.py checks their ARM64EC half), the i386-windows
  ones i386, and each carries the marker Wine knows its builtin DLLs by;
- winemetal.so is an arm64 Mach-O file for macOS 15.0 or older;
- both d3d11.dll and the ARM64X d3d12core.dll carry the codegen id of the tree that was built, and VERSION names it
  with the rest of its lines.

Only the ARM64X tree has Direct3D 12: its descriptor handles need 64 bits, so src/meson.build leaves it out of an x86
tree. d3d12.dll is the loader in front of d3d12core.dll and has no shader cache, so no codegen id.

  check-build.py <dist> <codegen id>
"""
import os
import struct
import sys

D3D11 = ('d3d10core.dll', 'd3d11.dll', 'dxgi.dll', 'winemetal.dll')
TREES = {'aarch64-windows': (0xaa64, (*D3D11, 'd3d12.dll', 'd3d12core.dll')), 'i386-windows': (0x14c, D3D11)}
CONVERTS = ('d3d11.dll', 'd3d12core.dll')
SO = 'aarch64-unix/winemetal.so'
FILES = {'LICENSE', 'NOTICES', 'VERSION', SO} | {f'{tree}/{dll}' for tree, (_, dlls) in TREES.items() for dll in dlls}
VERSION_LINES = ('commit: ', 'switches: MULLION_', 'engine: Mach9 v', 'AIRCONV_VERSION: ')

failed = 0


def report(ok, text):
    global failed
    failed += not ok
    print(('ok    ' if ok else 'FAIL  ') + text)


def machine(data):
    if data[:2] != b'MZ':
        return None
    return struct.unpack_from('<H', data, struct.unpack_from('<I', data, 0x3c)[0] + 4)[0]


def macos_floor(data):
    """(major, minor) of an arm64 Mach-O file's LC_BUILD_VERSION, None for anything else"""
    if data[:8] != struct.pack('<II', 0xfeedfacf, 0x0100000c):
        return None
    commands, at = struct.unpack_from('<I', data, 16)[0], 32
    for _ in range(commands):
        command, size = struct.unpack_from('<II', data, at)
        if command == 0x32:
            platform, version = struct.unpack_from('<II', data, at + 8)
            return (version >> 16, version >> 8 & 0xff) if platform == 1 else None
        at += size
    return None


def main(dist, codegen):
    found = {os.path.relpath(os.path.join(d, f), dist) for d, _, files in os.walk(dist) for f in files}
    report(found == FILES, f'{len(FILES)} files' if found == FILES else
           f'missing: {sorted(FILES - found)}, unexpected: {sorted(found - FILES)}')

    def read(path):
        if path not in found:
            return b''
        with open(os.path.join(dist, path), 'rb') as f:
            return f.read()

    for tree, (want, dlls) in TREES.items():
        for dll in dlls:
            data = read(f'{tree}/{dll}')
            got = machine(data)
            report(got == want, f'{tree}/{dll}: machine {got and hex(got)}, want {hex(want)}')
            report(data[64:80] == b'Wine builtin DLL', f"{tree}/{dll}: Wine's builtin marker")
            if dll in CONVERTS:
                report(codegen.encode() in data, f'{tree}/{dll}: codegen id {codegen[:12]}')
    floor = macos_floor(read(SO))
    report(floor is not None and floor <= (15, 0), f'{SO}: arm64, macOS floor {floor}')
    lines = read('VERSION').decode().splitlines()
    for start in VERSION_LINES:
        report(any(line.startswith(start) for line in lines), f'VERSION: "{start}"')
    report(f'MULLION_CODEGEN_ID: {codegen}' in lines, f'VERSION: codegen id {codegen[:12]}')
    print(f'{failed} checks failed')
    return 1 if failed else 0


if __name__ == '__main__':
    if len(sys.argv) != 3 or len(sys.argv[2]) != 64:
        sys.exit('usage: check-build.py <dist> <codegen id>')
    sys.exit(main(sys.argv[1], sys.argv[2]))
