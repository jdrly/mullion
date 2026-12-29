#!/usr/bin/env python3
"""Every fault of tests/breaks still applies to the source, and changes nothing but the source: src/ and libs/. A
change that moves the code under a fault updates the fault or deletes it. Builds nothing, so it doesn't say whether the
fault builds or its test notices it: tests/faults.py does.

  check-breaks.py [<source root>]
  check-breaks.py --self-test
"""
import subprocess
import sys
import tempfile
from pathlib import Path

SOURCES = ('src/', 'libs/')


def wrong(root):
    """(how many faults there are, a line for each that is wrong)"""
    patches = sorted((root / 'tests/breaks').glob('*.patch'))
    lines = []
    for patch in patches:
        # --numstat alone would not try the patch
        git = subprocess.run(['git', 'apply', '--check', '--numstat', '-z', patch.resolve()], cwd=root,
                             capture_output=True, text=True)
        # it names a renamed file by its new path only, and by its old one in reverse
        reverse = subprocess.run(['git', 'apply', '--numstat', '-R', '-z', patch.resolve()], cwd=root,
                                 capture_output=True, text=True)
        paths = dict.fromkeys(line.split('\t', 2)[2] for line in (reverse.stdout + git.stdout).split('\0') if line)
        others = [path for path in paths if not path.startswith(SOURCES)]
        if git.returncode:
            lines.append(f'{patch.name}: does not apply: {" ".join(git.stderr.split())}')
        elif others:
            lines.append(f'{patch.name}: changes {" ".join(others)}, not only {" and ".join(SOURCES)}')
    return len(patches), lines


def main(root):
    count, lines = wrong(root)
    print('\n'.join([f'FAIL  {line}' for line in lines] +
                    [f'{"FAIL" if lines or not count else "ok  "}  tests/breaks: {len(lines)} of {count} faults are wrong']))
    return 1 if lines or not count else 0


def self_test():
    def change(path, old='a'):
        return f'# a fault\n--- a/{path}\n+++ b/{path}\n@@ -1 +1 @@\n-{old}\n+b\n'

    def rename(old, new):
        return (f'# a fault\ndiff --git a/{old} b/{new}\nsimilarity index 100%\n'
                f'rename from {old}\nrename to {new}\n')

    cases = {
        'good': (change('src/a.cpp'), None),
        'libs': (change('libs/a.cpp'), None),
        'moved': (change('src/a.cpp', 'c'), 'does not apply'),
        'gone': (change('src/gone.cpp'), 'does not apply'),
        'empty': ('# a fault\n', 'does not apply'),
        'other': (change('src/a.cpp') + change('tests/breaks/x.txt'), 'changes tests/breaks/x.txt,'),
        'renamed': (rename('src/a.cpp', 'libs/b.cpp'), None),
        'renamed-in': (rename('README.md', 'src/foo.cpp'), 'changes README.md,'),
        'renamed-out': (rename('src/a.cpp', 'foo.cpp'), 'changes foo.cpp,'),
    }
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        subprocess.run(['git', 'init', '-q', root], check=True)
        for path in ('src/a.cpp', 'libs/a.cpp', 'tests/breaks/x.txt', 'README.md'):
            (root / path).parent.mkdir(parents=True, exist_ok=True)
            (root / path).write_text('a\n')
        for name, (text, _) in cases.items():
            (root / f'tests/breaks/{name}.patch').write_text(text)
        count, lines = wrong(root)
    said = dict(line.split('.patch: ', 1) for line in lines)
    failed = [f'{name}: got {said.get(name)!r}, want {want!r}' for name, (_, want) in cases.items()
              if not (said.get(name, '').startswith(want) if want else name not in said)]
    if count != len(cases):
        failed.append(f'read {count} faults of {len(cases)}')
    print('\n'.join(failed + [f'check-breaks self-test: {len(failed)} of {len(cases)} failed']))
    return 1 if failed else 0


if __name__ == '__main__':
    if sys.argv[1:] == ['--self-test']:
        sys.exit(self_test())
    if len(sys.argv) > 2:
        sys.exit('usage: check-breaks.py [<source root>] | --self-test')
    sys.exit(main(Path(sys.argv[1] if len(sys.argv) == 2 else '.')))
