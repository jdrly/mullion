#!/usr/bin/env python3
"""The line "switches: <variable> ..." of a build's VERSION: every MULLION_* variable the build reads, sorted, in
the form of my Wine and FEX forks' archives, so that the app can tell which switches a build has.

  switches.py <source root> <built file>...
  switches.py --self-test

A name counts when it is a whole string literal in src/ and a whole string in one of the built files. So one that
only a part I don't build reads (Direct3D 12, NVAPI, NGX) is left out, and a new switch needs no list, whatever
function reads it. A name in the files that is no literal in src/ (one put together from two literals) fails the
build, since the line would miss it. Names made at run time (MULLION_TRACE_<channel>, MULLION_ROUTER_<API>) aren't
listed.

A name that is no string literal in src/ of UPSTREAM fails the build too: I add no switches of my own
(docs/gw2/adr/0002). The names come from that commit in the checkout's history, so there is no list to add one to.
"""
import os
import re
import subprocess
import sys
import tempfile

# the commit of dttdrv/mullion that gw2-on-mac started from
UPSTREAM = 'f75e0684dc2286f4195ea4827a280b51e100557b'

NAME = rb'MULLION_[A-Z0-9_]*[A-Z0-9]'
LITERAL = re.compile(rb'"(' + NAME + rb')"')
STRING = re.compile(rb'(?<![A-Z0-9_])' + NAME + rb'(?=\0)')
WHOLE_STRING = re.compile(rb'(?<![\x20-\x7e])' + NAME + rb'(?=\0)')


def read(path):
    with open(path, 'rb') as f:
        return f.read()


def upstream(root):
    grep = ['git', '-C', root, 'grep', '-hF', '"MULLION_', UPSTREAM, '--', ':/src']
    return set(LITERAL.findall(subprocess.run(grep, check=True, stdout=subprocess.PIPE).stdout))


def switches(root, built, allowed):
    literals = set()
    for directory, _, files in os.walk(os.path.join(root, 'src')):
        for name in files:
            if name.endswith(('.c', '.cpp', '.h', '.hpp', '.m', '.mm')):
                literals.update(LITERAL.findall(read(os.path.join(directory, name))))
    strings, whole = set(), set()
    for path in built:
        data = read(path)
        # the byte before a string can be anything, printable too, so only the names src/ doesn't know have to
        # start one
        strings.update(literals.intersection(STRING.findall(data)))
        whole.update(WHOLE_STRING.findall(data))
    unknown = sorted(n.decode() for n in whole - literals)
    if unknown:
        raise SystemExit(f'switches.py: in the built files but no string literal in src/: {" ".join(unknown)}')
    if not strings:
        raise SystemExit('switches.py: the built files name no MULLION_* variable')
    added = sorted(n.decode() for n in strings - allowed)
    if added:
        raise SystemExit(f"switches.py: not in upstream's {UPSTREAM[:8]}, and I add no switches: {' '.join(added)}")
    return 'switches: ' + ' '.join(sorted(n.decode() for n in strings))


def self_test():
    with tempfile.TemporaryDirectory() as root:
        os.makedirs(os.path.join(root, 'src/d3d11'))
        with open(os.path.join(root, 'src/d3d11/a.cpp'), 'w') as f:
            f.write('env::getEnvVar("MULLION_B"); flag("MULLION_A_1"); getenv("MULLION_UNBUILT");\n'
                    'getenv("MULLION_MINE");\n'
                    'WARN("MULLION_B: no such value"); out = "MULLION_TRACE_";\n')
        built = os.path.join(root, 'd3d11.dll')

        def of(data):
            with open(built, 'wb') as f:
                f.write(data)
            try:
                return switches(root, [built], {b'MULLION_A_1', b'MULLION_B'})
            except SystemExit as e:
                return e.code

        good = b'\0\0MULLION_B\0\x01aMULLION_A_1\0MULLION_B: no such value\0MULLION_TRACE_\0unset MULLION_C\0'
        cases = (
            (of(good), 'switches: MULLION_A_1 MULLION_B'),
            (of(good + b'MULLION_SPLIT\0'),
             'switches.py: in the built files but no string literal in src/: MULLION_SPLIT'),
            (of(good + b'MULLION_MINE\0'),
             "switches.py: not in upstream's f75e0684, and I add no switches: MULLION_MINE"),
            (b'MULLION_CONFIG' in upstream(os.path.dirname(os.path.abspath(__file__))), True),
            (of(b'nothing\0'), 'switches.py: the built files name no MULLION_* variable'),
        )
    failed = [f'got {got!r}, want {want!r}' for got, want in cases if got != want]
    print('\n'.join(failed + [f'switches self-test: {len(failed)} of {len(cases)} failed']))
    return 1 if failed else 0


if __name__ == '__main__':
    if sys.argv[1:] == ['--self-test']:
        sys.exit(self_test())
    if len(sys.argv) < 3:
        sys.exit('usage: switches.py <source root> <built file>... | --self-test')
    print(switches(sys.argv[1], sys.argv[2:], upstream(sys.argv[1])))
