#!/usr/bin/env python3
# The converter's codegen id: what the shader cache is keyed on in place of AIRCONV_VERSION, a number raised by hand
# (docs/gw2/README.md). SHA-256 over, in this order:
#
# - every file under src/airconv and libs/DXBCParser (the converter and the parser it reads DXBC with), and every file
#   of the source tree they include with quotes, and what those include, found by name under src, include and libs.
#   Each as its path relative to the source root, its length and its bytes, sorted by path: no absolute path, no
#   time, no order of the file system's;
# - the LLVM version the converter is built with (LLVM_VERSION_STRING of <llvm>/include/llvm/Config/llvm-config.h);
# - the Metal compiler's version (the first line of `xcrun -sdk macosx metal --version`; the others name its folder),
#   which compiles the converter's .metal helpers into what it links;
# - AIRCONV_VERSION.
#
# A source hash, so that the runner's build and a Mac's build of one tree have one id. Any byte of those files, a
# comment too, gives a new id and so a cold cache, never a stale one.
#
#   codegen_id.py [--llvm <dir> | --llvm-version <v>] [--metal-version <v>] [--header <file>] <source root>
#   codegen_id.py --self-test
#
# prints the id, and with --header writes `#define MULLION_CODEGEN_ID "<id>"` there when it differs from what the file
# holds, so the build recompiles only what includes it, and only when the id changes. Fails when an input can't be
# read: a build without an id doesn't build. --self-test checks the rules above on a small tree it makes, and needs
# neither LLVM nor Xcode.
import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile

DIRECTORIES = ('src/airconv', 'libs/DXBCParser')
# where an included name is looked for
SEARCHED = ('src', 'include', 'libs')
INCLUDE = re.compile(rb'^\s*#\s*include\s*"([^"]+)"', re.M)


def tree_files(root, top):
    found = []
    for directory, subdirectories, files in os.walk(os.path.join(root, top)):
        found += [os.path.relpath(os.path.join(directory, f), root).replace(os.sep, '/') for f in files]
    return found


def inputs(root):
    """the source files the id hashes, relative to root, sorted"""
    searched = [f for top in SEARCHED for f in tree_files(root, top)]
    known = set(searched)
    files = set(f for top in DIRECTORIES for f in tree_files(root, top))
    pending = sorted(files)
    while pending:
        path = pending.pop()
        with open(os.path.join(root, path), 'rb') as f:
            names = INCLUDE.findall(f.read())
        for name in names:
            name = name.decode('utf-8', 'replace')
            beside = os.path.normpath(os.path.join(os.path.dirname(path), name)).replace(os.sep, '/')
            # beside the file that includes it, else every file of that name in the tree: LLVM's and the build's own
            # headers (air_denorm.h, from shaders/air_denorm.metal) are found nowhere and are left to the versions
            found = [beside] if beside in known else [f for f in searched if f == name or f.endswith('/' + name)]
            for f in found:
                if f not in files:
                    files.add(f)
                    pending.append(f)
    return sorted(files)


def codegen_id(root, llvm_version, metal_version):
    h = hashlib.sha256()

    def part(name, data):
        h.update(name.encode() + b'\0' + str(len(data)).encode() + b'\0' + data)

    for path in inputs(root):
        with open(os.path.join(root, path), 'rb') as f:
            part('file ' + path, f.read())
    with open(os.path.join(root, 'src/airconv/airconv_public.h'), 'rb') as f:
        airconv = re.search(rb'^#define AIRCONV_VERSION (\d+)', f.read(), re.M)
    if not airconv:
        raise SystemExit('codegen_id: no AIRCONV_VERSION in src/airconv/airconv_public.h')
    part('llvm', llvm_version.encode())
    part('metal', metal_version.encode())
    part('airconv', airconv.group(1))
    return h.hexdigest()


def llvm_version(llvm):
    with open(os.path.join(llvm, 'include/llvm/Config/llvm-config.h'), 'rb') as f:
        found = re.search(rb'^#define LLVM_VERSION_STRING "([^"]+)"', f.read(), re.M)
    if not found:
        raise SystemExit(f'codegen_id: no LLVM_VERSION_STRING in {llvm}/include/llvm/Config/llvm-config.h')
    return found.group(1).decode()


def metal_version():
    out = subprocess.run(['xcrun', '-sdk', 'macosx', 'metal', '--version'], check=True, capture_output=True, text=True)
    first = out.stdout.splitlines()[0].strip() if out.stdout.strip() else ''
    if not first:
        raise SystemExit('codegen_id: `xcrun -sdk macosx metal --version` printed nothing')
    return first


def write_header(path, found):
    """writes the build's header, unless it holds this id already"""
    text = ('#pragma once\n// tools/codegen_id.py: the converter\'s codegen id, which keys the shader cache '
            '(docs/gw2/README.md)\n' f'#define MULLION_CODEGEN_ID "{found}"\n')
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, 'w') as f:
        f.write(text)


# a source tree in the shape the script reads: the path, its text, and whether the id covers it
SELF_TEST_TREE = (
    ('src/airconv/airconv_public.h', '#define AIRCONV_VERSION 104\n', True),
    ('src/airconv/dxbc_converter.cpp', '#include "airconv_public.h"\n#include "../winemetal/winemetal.h"\n'
                                       '#include "tl/generator.hpp"\n#include "llvm/IR/Module.h"\n', True),
    ('src/airconv/shaders/air_denorm.metal', 'kernel void denorm() {}\n', True),
    ('libs/DXBCParser/ShaderBinary.h', '#include "d3dcommon.h"\n', True),
    ('include/native/directx/d3dcommon.h', 'typedef int D3D_NAME;\n', True),
    ('include/tl/generator.hpp', '#include "adt.hpp"\n', True),
    ('include/adt.hpp', 'template <class T> struct adt;\n', True),
    ('src/winemetal/winemetal.h', 'enum WMTPixelFormat { };\n', True),
    ('src/winemetal/winemetal_thunks.c', 'int thunk;\n', False),
    ('src/d3d11/d3d11_device.cpp', '#include "../airconv/airconv_public.h"\nint device;\n', False),
)


def self_test():
    failures = []

    def check(ok, what):
        if not ok:
            failures.append(what)

    def make(root, files):
        for path, text, _ in files:
            path = os.path.join(root, path)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'w') as f:
                f.write(text)

    with tempfile.TemporaryDirectory() as base:
        root = os.path.join(base, 'one')
        make(root, SELF_TEST_TREE)
        first = codegen_id(root, '15.0.7', 'metal 1')
        check(re.fullmatch('[0-9a-f]{64}', first), 'the id is 64 hex digits')

        # the same files at another place, made in the opposite order
        other = os.path.join(base, 'elsewhere', 'two')
        make(other, reversed(SELF_TEST_TREE))
        check(codegen_id(other, '15.0.7', 'metal 1') == first, 'the same tree elsewhere has the same id')

        for path, text, covered in SELF_TEST_TREE:
            with open(os.path.join(root, path), 'w') as f:
                f.write(text + '// one more line\n')
            changed = codegen_id(root, '15.0.7', 'metal 1') != first
            check(changed == covered, f'a change to {path} {"changes" if covered else "keeps"} the id')
            with open(os.path.join(root, path), 'w') as f:
                f.write(text)
        make(root, [('src/airconv/new.cpp', '', True)])
        added = codegen_id(root, '15.0.7', 'metal 1')
        check(added != first, 'a new converter file changes the id')
        os.rename(os.path.join(root, 'src/airconv/new.cpp'), os.path.join(root, 'src/airconv/renamed.cpp'))
        check(codegen_id(root, '15.0.7', 'metal 1') not in (first, added), 'a renamed converter file changes the id')
        os.remove(os.path.join(root, 'src/airconv/renamed.cpp'))
        check(codegen_id(root, '15.0.7', 'metal 1') == first, 'the tree as it was has its id again')
        check(codegen_id(root, '15.0.6', 'metal 1') != first, 'another LLVM changes the id')
        check(codegen_id(root, '15.0.7', 'metal 2') != first, 'another Metal compiler changes the id')

        make(base, [('llvm/include/llvm/Config/llvm-config.h', '#define LLVM_VERSION_STRING "15.0.7"\n', False)])
        check(llvm_version(os.path.join(base, 'llvm')) == '15.0.7', "the LLVM version is llvm-config.h's")

        header = os.path.join(base, 'mullion_codegen.h')
        write_header(header, first)
        with open(header) as f:
            check(f'\n#define MULLION_CODEGEN_ID "{first}"\n' in f.read(), 'the header holds the id')
        os.utime(header, (1, 1))
        write_header(header, first)
        check(os.stat(header).st_mtime == 1, 'an unchanged id leaves the header alone')
        write_header(header, added)
        with open(header) as f:
            check(added in f.read(), 'a changed id rewrites the header')

    # the tree this script is in: its converter is covered, the Direct3D front ends are not
    tree = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    real = inputs(tree)
    check({'src/airconv/airconv_public.h', 'src/airconv/dxbc_converter.cpp', 'libs/DXBCParser/ShaderBinary.h',
           'src/winemetal/winemetal.h'} <= set(real), "this tree's converter, parser and bridge header are covered")
    check(not [p for p in real if p.startswith(('src/d3d11/', 'src/d3d12/', 'src/dxgi/'))],
          'no Direct3D or DXGI file is covered')

    for what in failures:
        print(f'FAIL  {what}')
    print(f'codegen_id self-test: {len(failures)} failed, {len(real)} inputs in this tree')
    return 1 if failures else 0


def main():
    if sys.argv[1:] == ['--self-test']:
        return self_test()
    parser = argparse.ArgumentParser()
    parser.add_argument('--llvm', help="the converter's LLVM, the folder with include/llvm/Config/llvm-config.h")
    parser.add_argument('--llvm-version')
    parser.add_argument('--metal-version')
    parser.add_argument('--header')
    parser.add_argument('root')
    args = parser.parse_args()
    if not args.llvm_version and not args.llvm:
        parser.error('--llvm or --llvm-version')
    llvm = args.llvm_version or llvm_version(args.llvm)
    metal = args.metal_version or metal_version()
    found = codegen_id(args.root, llvm, metal)
    if args.header:
        write_header(args.header, found)
        print(f'codegen id {found} (LLVM {llvm}, {metal})')
    else:
        print(found)


if __name__ == '__main__':
    sys.exit(main())
