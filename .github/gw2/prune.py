#!/usr/bin/env python3
"""The assets of the pre-release gw2-builds that the publish job of .github/workflows/gw2.yml deletes, one
"<asset id> <name>" a line. Deletes nothing itself.

  prune.py <assets>
  prune.py --self-test

<assets> has a line "<created_at>\t<asset id>\t<name>" for each asset. The KEEP newest archives stay, and those of the
commits in protected-pins.txt whatever their age, each with its .sha256. Other files are left alone. A line in
protected-pins.txt that is no full commit is an error, so that a mistyped pin can't lose its archive.
"""
import os
import re
import sys

KEEP = 30
PINS = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'protected-pins.txt')
ARCHIVE = re.compile(r'mullion-gw2-([0-9a-f]{40})\.tar\.xz')


def pins(text):
    commits = [line.split('#')[0].strip() for line in text.splitlines()]
    commits = [c for c in commits if c]
    bad = [c for c in commits if not re.fullmatch('[0-9a-f]{40}', c)]
    if bad or not commits:
        raise SystemExit(f'prune.py: not a full commit in protected-pins.txt: {", ".join(bad) or "it has none"}')
    return set(commits)


def prune(assets, pinned, keep=KEEP):
    rows = [line.split('\t') for line in assets.splitlines()]
    archives = sorted((r for r in rows if ARCHIVE.fullmatch(r[2])), reverse=True)
    old = {name for _, _, name in archives[keep:] if ARCHIVE.fullmatch(name)[1] not in pinned}
    return [f'{asset} {name}' for _, asset, name in rows if name.removesuffix('.sha256') in old]


def read(path):
    with open(path, encoding='utf-8') as f:
        return f.read()


def self_test():
    a, b, c, d = (x * 40 for x in 'abcd')

    def assets(*commits):
        # newest first, each archive with its .sha256
        return ''.join(f'2026-12-{28 - i}T00:00:00Z\t{i}{n}\tmullion-gw2-{commit}.tar.xz{end}\n'
                       for i, commit in enumerate(commits) for n, end in enumerate(('', '.sha256')))

    def refused(text):
        try:
            return pins(text)
        except SystemExit as e:
            return e.code

    def gone(asset, commit):
        return [f'{asset}0 mullion-gw2-{commit}.tar.xz', f'{asset}1 mullion-gw2-{commit}.tar.xz.sha256']

    error = 'prune.py: not a full commit in protected-pins.txt: '
    cases = (
        (prune(assets(a, b, c, d), set(), 2), gone(2, c) + gone(3, d)),
        (prune(assets(a, b, c, d), {d}, 2), gone(2, c)),
        # a pin among the newest frees no place for an older build
        (prune(assets(a, b, c), {a}, 2), gone(2, c)),
        (prune(assets(a, b), set(), 2), []),
        (prune('', {a}), []),
        (prune('2026-12-01T00:00:00Z\t9\tnotes.txt\n' + assets(a), set(), 0), gone(0, a)),
        (pins(f'# comment\n\n{a}  # why\n{b}\n'), {a, b}),
        (refused(f'{a}\n{b[:39]}\n'), error + b[:39]),
        (refused('# nothing\n'), error + 'it has none'),
        (bool(pins(read(PINS))), True),
    )
    failed = [f'got {got!r}, want {want!r}' for got, want in cases if got != want]
    print('\n'.join(failed + [f'prune self-test: {len(failed)} of {len(cases)} failed']))
    return 1 if failed else 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit('usage: prune.py <assets> | --self-test')
    if sys.argv[1] == '--self-test':
        sys.exit(self_test())
    # no line at all when nothing goes: the workflow deletes one asset a line
    for line in prune(read(sys.argv[1]), pins(read(PINS))):
        print(line)
