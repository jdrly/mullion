#!/usr/bin/env python3
"""The checks on the build as the Stage step of .github/workflows/swtor-arm64.yml leaves it. Reads files only. Prints one
line per check, "ok" or "FAIL", and exits 1 when one fails:

- <dist> holds exactly the files the archive ships;
- the aarch64-windows DLLs are ARM64 images (.github/check-arm64x.py checks their ARM64EC half), the i386-windows
  ones i386, and each carries the marker Wine knows its builtin DLLs by;
- winemetal.so is an arm64 Mach-O file for macOS 15.0 or older;
- each Objective-C class it defines starts with one of PREFIXES: a process has one namespace for them, and another
  Metal bridge can be loaded in the same one;
- both d3d11.dll and the ARM64X d3d12core.dll carry the codegen id of the tree that was built, and VERSION names it
  with the rest of its lines.

Only the ARM64X tree has Direct3D 12: its descriptor handles need 64 bits, so src/meson.build leaves it out of an x86
tree. d3d12.dll is the loader in front of d3d12core.dll and has no shader cache, so no codegen id.

  check-build.py <dist> <codegen id>
  check-build.py --classes <source root>
  check-build.py --self-test

--classes checks the names of the classes src/winemetal/unix implements, which needs no build. A name a macro makes is
seen in winemetal.so alone.
"""
import os
import re
import struct
import sys
import tempfile

D3D11 = ('d3d10core.dll', 'd3d11.dll', 'dxgi.dll', 'winemetal.dll')
TREES = {'aarch64-windows': (0xaa64, (*D3D11, 'd3d12.dll', 'd3d12core.dll')), 'i386-windows': (0x14c, D3D11)}
CONVERTS = ('d3d11.dll', 'd3d12core.dll')
SO = 'aarch64-unix/winemetal.so'
FILES = {'LICENSE', 'NOTICES', 'VERSION', SO} | {f'{tree}/{dll}' for tree, (_, dlls) in TREES.items() for dll in dlls}
PREFIXES = ('Mullion', 'WMT')
# a category, with its name in parentheses, defines no class
IMPLEMENTATION = re.compile(r'@implementation\s+(\w+)\b(?!\s*\()')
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


def load_commands(data):
    """(command, offset) of each load command of an arm64 Mach-O file, none for anything else"""
    if data[:8] != struct.pack('<II', 0xfeedfacf, 0x0100000c):
        return
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<II', data, at)
        yield command, at
        at += size


def macos_floor(data):
    """(major, minor) of an arm64 Mach-O file's LC_BUILD_VERSION, None for anything else"""
    for command, at in load_commands(data):
        if command == 0x32:
            platform, version = struct.unpack_from('<II', data, at + 8)
            return (version >> 16, version >> 8 & 0xff) if platform == 1 else None
    return None


def built_classes(data):
    """the Objective-C classes an arm64 Mach-O file's LC_SYMTAB defines, which `strip -x` leaves in"""
    start, found = b'_OBJC_CLASS_$_', set()
    for command, at in load_commands(data):
        if command == 0x2:
            symbols, count, strings = struct.unpack_from('<III', data, at + 8)
            for i in range(count):
                name, kind = struct.unpack_from('<IB', data, symbols + 16 * i)
                name = data[strings + name:data.index(b'\0', strings + name)]
                # N_SECT: defined here, not imported. a debugger entry (N_STAB) has other bits there
                if kind & 0xee == 0x0e and name.startswith(start):
                    found.add(name[len(start):].decode())
    return found


def source_classes(root):
    found = set()
    for directory, _, files in os.walk(os.path.join(root, 'src/winemetal/unix')):
        for name in files:
            if name.endswith(('.c', '.h', '.m', '.mm')):
                with open(os.path.join(directory, name), encoding='utf-8') as f:
                    found.update(IMPLEMENTATION.findall(f.read()))
    return found


def classes_named(classes):
    """(whether there are any and all have a prefix, what report says of them)"""
    bad = sorted(c for c in classes if not c.startswith(PREFIXES))
    return bool(classes) and not bad, (f'{len(classes)} Objective-C classes, not named {" or ".join(PREFIXES)}: '
                                       f'{" ".join(bad) or "none"}')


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
    ok, text = classes_named(built_classes(read(SO)))
    report(ok, f'{SO}: {text}')
    lines = read('VERSION').decode().splitlines()
    for start in VERSION_LINES:
        report(any(line.startswith(start) for line in lines), f'VERSION: "{start}"')
    report(f'MULLION_CODEGEN_ID: {codegen}' in lines, f'VERSION: codegen id {codegen[:12]}')
    print(f'{failed} checks failed')
    return 1 if failed else 0


def self_test():
    def built(symbols):
        strings, table = b'\0', b''
        for name, kind in symbols:
            table += struct.pack('<IBBHQ', len(strings), kind, 1, 0, 0)
            strings += name + b'\0'
        header = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 6, 1, 24, 0, 0)
        return header + struct.pack('<6I', 0x2, 24, 56, len(symbols), 56 + len(table), len(strings)) + table + strings

    def source(text):
        with tempfile.TemporaryDirectory() as root:
            os.makedirs(os.path.join(root, 'src/winemetal/unix'))
            with open(os.path.join(root, 'src/winemetal/unix/a.c'), 'w', encoding='utf-8') as f:
                f.write(text)
            return source_classes(root)

    ours = b'_OBJC_CLASS_$_MullionA'
    cases = (
        (source('@interface Foo ()\n@end\n@implementation MullionA\n@end\n@implementation\nWMTB {\n}\n@end\n'
                '@implementation NSString (Path)\n@end\n'), {'MullionA', 'WMTB'}),
        (source('@implementation Foo\n@end\n@implementation Bar : NSObject\n@end\n'), {'Foo', 'Bar'}),
        (built_classes(built([(ours, 0x0f), (b'_OBJC_CLASS_$_NSString', 0x01), (b'_main', 0x0f)])), {'MullionA'}),
        (built_classes(built([(ours, 0x1f), (b'_OBJC_CLASS_$_Foo', 0x2e)])), {'MullionA'}),
        (built_classes(built([(ours, 0x0f), (b'_OBJC_CLASS_$_Foo', 0x0f)])), {'MullionA', 'Foo'}),
        (classes_named({'MullionA', 'WMTB'})[0], True),
        (classes_named({'MullionA', 'Foo'})[0], False),
        (classes_named(set())[0], False),
    )
    wrong = [f'got {got!r}, want {want!r}' for got, want in cases if got != want]
    print('\n'.join(wrong + [f'check-build self-test: {len(wrong)} of {len(cases)} failed']))
    return 1 if wrong else 0


if __name__ == '__main__':
    if sys.argv[1:] == ['--self-test']:
        sys.exit(self_test())
    if len(sys.argv) == 3 and sys.argv[1] == '--classes':
        ok, text = classes_named(source_classes(sys.argv[2]))
        report(ok, f'src/winemetal/unix: {text}')
        sys.exit(0 if ok else 1)
    if len(sys.argv) != 3 or len(sys.argv[2]) != 64:
        sys.exit('usage: check-build.py <dist> <codegen id> | --classes <source root> | --self-test')
    sys.exit(main(sys.argv[1], sys.argv[2]))
