#!/usr/bin/env python3
# The host breaks of CI (.github/workflows/swtor.yml; docs/swtor/README.md, "The host breaks"): every
# tests/breaks/host_<test>[.<n>].patch and the patches in ALIASES, each of which has to make its host test fail.
# A test in tools/verify.sh's portable list runs on Linux with its breaks, every other one through meson on macOS.
#
#   breaks.py check                      every break belongs to exactly one platform, or is named in LEFT_OUT
#   breaks.py run linux [--jobs <n>]     apply, build and run the breaks of the portable tests, each in a copy
#   breaks.py run macos --build <dir>    the others, in this checkout and its meson build
#   breaks.py left-out                   the host tests a pull request's macOS job doesn't run
#   breaks.py covered --selected <names> --ran <names>
#                                        fail when a selected break ran on neither platform
#
# run and left-out take --base <commit>, a pull request's base: only the breaks its changes can reach run, and
# CANARIES. Without a base, or when what changed can't be told, all of them do.
import argparse
import os
import posixpath
import queue
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# breaks not named after their host test
ALIASES = {
    'd3d12_bounds_guarded': 'host_guard_static_ranges',
    'd3d12_bounds_guarded.2': 'host_guard_static_ranges',
}
# tests whose breaks no runner can run. host_metal4_parts runs Metal 4 command buffers, which the runners have no GPU
# for: it skips there, and its breaks fail on the rented M1 (private ticket 54)
LEFT_OUT = {'host_metal4_parts'}
# run whatever a pull request changes, so that the runner itself is always seen catching a break: C++ with a whole
# line expected, C, and Python on Linux; the bridge's Objective-C on macOS
CANARIES = ['host_ranges', 'host_cache_prepare', 'host_codegen_id', 'host_layer_apply.2', 'host_texture_compression']
# the tests that take minutes under Rosetta. a pull request's macOS job runs them only when one of their breaks is
# selected; the other macOS tests always run
SLOW = ['host_tessellator', 'host_texel_forms']
# a change here can change how any break builds or runs
EVERYTHING = re.compile(r'(?!.*\.md$)\.github/|tools/verify\.sh$|(.*/)?meson\.build$|meson\.options$|build-win64\.txt$'
                        r'|\.gitmodules$|include/native/|external/')
# the converter, whose files a test that has it can depend on, new ones too
CONVERTER = ('src/airconv/', 'libs/')
# how long a break may take on Linux, in seconds. meson has each test's own limit
TIMEOUT = 180

# What a break's test has to say when it fails, all of them, by break; a break that isn't here only has to fail.
ROOT_LOADS = 'FAILED: every load past a root SRV reads the lock table with the flag'
CBV_INDEX = "FAILED: a constant buffer's descriptor index is clamped with the flag"
SRV_INDEX = "FAILED: an SRV's descriptor index is clamped with the flag"
UAV_INDEX = "FAILED: a UAV's descriptor index is clamped with the flag"
RESOURCE_TABLE = 'FAILED: every descriptor load through the resource table is clamped with the flag'
SAMPLER_TABLE = 'FAILED: every descriptor load through the sampler table is clamped with the flag'
ROOT_COUNTS = 'FAILED: every check of a root view counts where it fails'
ONE_ATOMIC = "FAILED: a root view's checks count in one atomic, which no check that passes reaches"
STATIC = 'FAILED: static ranges with the flag convert as volatile ranges do'
LINES = {
    # MULLION_LAYER_WAIT=0 waiting for the main thread again, a change compared only with the layer, STATS'
    # mainWaitMaxMs not reset, and it leaving out a change still waiting: at the call that waited, the size that landed
    # last, the call after the wait was taken, and the wait so far
    'host_layer_apply': ['failed: returned >= 0 && returned < 100'],
    'host_layer_apply.2': ['failed: CGSizeEqualToSize(layer.drawableSize, CGSizeMake(800, 600))'],
    'host_layer_apply.3': ['failed: after == 0'],
    'host_layer_apply.4': ['failed: waiting >= 1000 && waiting < 10000'],
    # MULLION_D3D12_GUARD_STATIC_RANGES leaving a static range's SRVs, UAVs or constant buffers unchecked, at the
    # guarded output; and the shader cache's key leaving out the compile flags
    'd3d12_bounds_guarded': [STATIC],
    'd3d12_bounds_guarded.2': [STATIC],
    'host_guard_static_ranges': [STATIC],
    'host_compile_key': ["FAILED: the guard's flag alone gives another key"],
    # the bridge leaving out WMTTextureInfo.uncompressed; MULLION_TEX_MSAA_COMPRESSION=auto ignoring the GPU family,
    # or a resolve target's type group
    'host_texture_compression': ['failed: uncompressed = 1 turns compression off'],
    'host_compression': ['failed: auto keeps it on Apple10'],
    'host_compression.2': ['failed: another group keeps compression'],
    # MULLION_D3D12_CHECK_RANGES with a range's end as offset + size, which wraps, a footprint of one slice whatever
    # its depth, a view's end as address + size, the bridge's Metal 4 length from an offset as length - offset, which
    # wraps past the end, a buffer made or released keeping the ranges, a root view's bound past 32 bits, a table at
    # its heap's end counted as in it, a command list's found buffer outliving one, a table's span cut to its last
    # range, an ExecuteIndirect's last command counted as a whole stride, a shader check's word counted as its value
    # instead of what it added, and a device's words not read when it ends
    'host_ranges': ['  Size 18446744073709551608 240'],
    'host_ranges.2': ['failed: a 3D footprint'],
    'host_ranges.3': ['  Size 18446744073709551360 256'],
    'host_ranges.4': ['failed: nothing past its end, not a length that wraps'],
    'host_ranges.5': ['failed: a buffer made or released forgets every range'],
    'host_ranges.6': ['failed: a root view in a buffer of 5 GiB is bound at 4 GiB'],
    'host_ranges.7': ["failed: a table at a heap's end is in no heap"],
    'host_ranges.8': ['failed: a buffer released or made forgets the buffer found'],
    'host_ranges.9': ["failed: a range placed before another doesn't shorten the table"],
    'host_ranges.10': ['failed: four commands of stride 32 and 12 bytes of arguments take 108'],
    'host_ranges.11': ['  ShaderStaticRange=2 ShaderRootView=5 ShaderDescriptorIndex=1'],
    'host_ranges.12': ['  ShaderRootView=2'],
    # the window lines with an activation alone written as d9mt's visibility line, what the watch said last following
    # only the lines it wrote, and an activation line clearing the count of lines left out
    'host_window_lines': ["failed: an activation alone isn't a visibility line for the report"],
    'host_window_lines.2': ['failed: the report reads the 11 left out'],
    'host_window_lines.3': ['failed: the report reads the 2 left out after an activation line'],
    # the nextDrawable line's threshold at 5000 ms, and HITCH's drawableMs given the encoding time
    'host_window_lines.4': ['failed: a call of 50 ms has a nextDrawable line'],
    'host_hitch.2': ["failed: drawableMs is the bridge's 1149.3 ms in nextDrawable, not the encoding's"],
    # MULLION_PRESENT_THREAD's frame textures with a texture the presenter's thread holds drawn into at the cap, a
    # presenter's stop waiting for its thread, and a Present that never waits for the thread
    'host_present_frames': ['failed: at the cap a texture the thread holds is never drawn into'],
    'host_present_frames.2': ["failed: stopping doesn't wait for a thread that waits for a drawable"],
    'host_present_frames.3': ['failed: two frames ahead: a Present waits for the thread to show one'],
    # SM50_SHADER_FLAG_CHECK_ROOT_RANGES leaving a root CBV, SRV or UAV unchecked, at that view; and a failed check's
    # load reading a root SRV's start instead of the lock table, at the trace of the loads
    'host_check_root_ranges': ['FAILED: a root CBV is checked with the flag'],
    'host_check_root_ranges.2': ['FAILED: a root SRV is checked with the flag'],
    'host_check_root_ranges.3': ['FAILED: a root UAV is checked with the flag'],
    'host_check_root_ranges.4': [ROOT_LOADS],
    'host_check_root_ranges.5': [ROOT_LOADS],
    'host_check_root_ranges.6': [ROOT_LOADS],
    'host_check_root_ranges.7': [ROOT_LOADS],
    # and no descriptor index clamped, or a constant buffer's, an SRV's or a UAV's through a table, at that kind, or a
    # texture's, a sampler's or a UAV counter's, at the table they go through
    'host_check_root_ranges.8': [CBV_INDEX, SRV_INDEX, UAV_INDEX, RESOURCE_TABLE, SAMPLER_TABLE],
    'host_check_root_ranges.9': [CBV_INDEX],
    'host_check_root_ranges.10': [SRV_INDEX],
    'host_check_root_ranges.11': [UAV_INDEX],
    'host_check_root_ranges.12': [RESOURCE_TABLE],
    'host_check_root_ranges.13': [SAMPLER_TABLE],
    'host_check_root_ranges.14': [RESOURCE_TABLE],
    # and a failed check left uncounted at a constant buffer's row, a raw load, a load of several units, a load at a
    # constant offset or a store, at the root views' count; a clamp or a static range's checks uncounted, at that
    # kind's; each check counted where it fails instead of once at the return, every check counted, failed or not, or
    # a check counted where it passes, at the one atomic no passing check reaches (private ticket 33)
    'host_check_root_ranges.15': [ROOT_COUNTS],
    'host_check_root_ranges.16': [ROOT_COUNTS],
    'host_check_root_ranges.17': [ROOT_COUNTS],
    'host_check_root_ranges.18': [ROOT_COUNTS],
    'host_check_root_ranges.19': [ROOT_COUNTS],
    'host_check_root_ranges.20': ["FAILED: a descriptor index's clamps count where they clamp"],
    'host_check_root_ranges.21': ["FAILED: every check of a static range counts where it fails, as a root view's do"],
    'host_check_root_ranges.22': [ONE_ATOMIC],
    'host_check_root_ranges.23': [ONE_ATOMIC],
    'host_check_root_ranges.24': [ONE_ATOMIC],
    # #7's fixes undone: a pixel shader's unhandled dcl_input_ps_siv or dcl_input_ps_sgv copying v1 from an argument
    # never chosen, and a DXIL typed resource of doubles converted instead of refused
    'host_converter_fixes': ['FAILED: an unhandled dcl_input_ps_siv converts and adds no argument'],
    'host_converter_fixes.2': ['FAILED: an unhandled dcl_input_ps_sgv converts and adds no argument'],
    'host_converter_fixes.3': ['FAILED: a DXIL typed SRV of doubles is refused as unsupported'],
    # a group of the tessellator's workloads with more primitives than the mesh has, or as many workloads as a SIMD
    # group has lanes; and a zip's triangles turned otherwise than the reference's
    'host_tessellator': [': primitives in a group: '],
    'host_tessellator.2': [': workloads in a group: 32, want 31'],
    'host_tessellator.3': [': primitives of a group: '],
}
# their lines have to be whole lines of the output
WHOLE = {'host_ranges', 'host_ranges.3', 'host_ranges.11', 'host_ranges.12'}


class Error(Exception):
    pass


def git(root, *args):
    return subprocess.run(['git', '-C', str(root), *args], check=True, capture_output=True).stdout


def portable_tests(root):
    done = subprocess.run(['bash', str(root / 'tools/verify.sh'), '--list-portable'], cwd=root, check=True,
                          capture_output=True, text=True)
    return set(done.stdout.split())


def statement(text, start):
    """a meson call from start to the end of its parentheses, and the strings in it"""
    depth, strings = 0, []
    for token in re.compile(r"'(?:\\.|[^'\\])*'|#.*|[()]").finditer(text, start):
        if token[0][0] == "'":
            strings.append(token[0][1:-1])
        elif token[0] == '(':
            depth += 1
        elif token[0] == ')':
            depth -= 1
            if not depth:
                return text[start:token.end()], strings
    raise Error('tests/host/meson.build: a call without its end')


def meson_tests(root):
    """the host tests by name: the strings their declarations hold, a custom_target's of theirs included, and whether
    they have the converter"""
    text = (root / 'tests/host/meson.build').read_text()
    targets = {m[1]: statement(text, m.start(2))[1] for m in re.finditer(r'^(\w+) = (custom_target\()', text, re.M)}
    tests = {}
    for m in re.finditer(r"^test\('(host_\w+)'", text, re.M):
        call, strings = statement(text, m.start())
        for name, more in targets.items():
            if re.search(rf'\b{name}\b', call):
                strings += more
        tests[m[1]] = strings, bool(re.search(r'airconv|dxbc_parser|llvm_', call))
    return tests


class Breaks:
    def __init__(self, root):
        self.root = root
        self.portable = portable_tests(root)
        self.meson = meson_tests(root)
        folder = root / 'tests/breaks'
        self.tests, self.errors = {}, []
        for patch in sorted(folder.glob('host_*')):
            m = re.fullmatch(r'(host_[a-z0-9_]+)(\.[0-9]+)?\.patch', patch.name)
            if m:
                self.tests[patch.name[:-len('.patch')]] = m[1]
            else:
                self.errors.append(f'tests/breaks/{patch.name}: not tests/breaks/host_<test>[.<n>].patch')
        for name, test in ALIASES.items():
            if (folder / f'{name}.patch').is_file():
                self.tests[name] = test
            else:
                self.errors.append(f'tests/breaks/{name}.patch: named in breaks.py, but not there')
        self.platforms = {name: self.platform(test) for name, test in self.tests.items()}

    def platform(self, test):
        if test in LEFT_OUT:
            return 'left out'
        if test not in self.meson:
            return None
        return 'linux' if test in self.portable else 'macos'

    def on(self, platform):
        return [name for name in self.tests if self.platforms[name] == platform]

    @property
    def active(self):
        return [name for name in self.tests if self.platforms[name] != 'left out']

    def check(self):
        errors = list(self.errors)
        for name, platform in self.platforms.items():
            if not platform:
                errors.append(f'tests/breaks/{name}.patch: no host test {self.tests[name]} in tests/host/meson.build, '
                              'so it would run on neither platform')
        errors += [f'{test}: portable in tools/verify.sh, but no test in tests/host/meson.build'
                   for test in sorted(self.portable - set(self.meson))]
        errors += [f'{test}: left out in breaks.py, but portable in tools/verify.sh'
                   for test in sorted(LEFT_OUT & self.portable)]
        errors += [f'{name}: named in breaks.py, but not a break that runs'
                   for name in sorted({*LINES, *WHOLE, *CANARIES} - set(self.active))]
        if errors:
            raise Error('\n'.join(errors))
        linux, macos = self.on('linux'), self.on('macos')
        if sorted(linux + macos) != sorted(self.active):
            raise Error('the Linux and the macOS breaks are not all the breaks')
        return (f'{len(self.active)} host breaks: {len(linux)} on Linux, {len(macos)} on macOS; '
                f'{len(self.on("left out"))} left out ({", ".join(sorted(LEFT_OUT))})')

    def patched(self, name):
        text = (self.root / 'tests/breaks' / f'{name}.patch').read_text(errors='replace')
        return set(re.findall(r'^(?:---|\+\+\+) [ab]/(\S+)', text, re.M))

    def inputs(self):
        """for each test of a break: the files it is built from or given, the converter's if it has that, and the headers
        they include. a header is looked up by the end of its path alone, so it finds every file it could be"""
        files = [f for f in git(self.root, 'ls-files', '-z').decode().split('\0') if f]
        known, names = set(files), {}
        for f in files:
            names.setdefault(posixpath.basename(f), []).append(f)
        includes = {}

        def included(path):
            if path not in includes:
                includes[path] = found = set()
                full = self.root / path
                text = full.read_text(errors='replace') if full.is_file() else ''
                for header in re.findall(r'^\s*#\s*(?:include|import)\s*[<"]([^>"]+)[>"]', text, re.M):
                    header = re.sub(r'^(\.\.?/)+', '', posixpath.normpath(header))
                    found.update(f for f in names.get(posixpath.basename(header), ())
                                 if f == header or f.endswith('/' + header))
            return includes[path]

        inputs = {}
        for test in set(self.tests.values()) & set(self.meson):
            seen, stack = set(), [f for f in files if self.meson[test][1] and f.startswith(CONVERTER)]
            for s in self.meson[test][0]:
                stack += {posixpath.normpath(posixpath.join('tests/host', s)), posixpath.normpath(s)} & known
            while stack:
                path = stack.pop()
                if path not in seen:
                    seen.add(path)
                    stack += included(path)
            inputs[test] = seen
        return inputs

    def reached(self, name, inputs, changed):
        """whether one of the changed files can change what the break shows"""
        test = self.tests[name]
        files = inputs[test] | self.patched(name) | {f'tests/breaks/{name}.patch'}
        return any(f in files or (self.meson[test][1] and f.startswith(CONVERTER)) for f in changed)

    def select(self, changed):
        """the breaks to run for the changed files, None for unknown"""
        if changed is None or any(EVERYTHING.match(f) for f in changed):
            return self.active
        inputs = self.inputs()
        return [name for name in self.active if name in CANARIES or self.reached(name, inputs, changed)]


def changed_files(root, base):
    """what a pull request changes since it left its base, renames as both names; None when that can't be told"""
    if not base:
        return None
    try:
        known = subprocess.run(['git', '-C', str(root), 'cat-file', '-e', base + '^{commit}'], capture_output=True)
        if known.returncode:
            git(root, 'fetch', '-q', 'origin', base)
        fork = git(root, 'merge-base', base, 'HEAD').decode().strip()
        changed = git(root, 'diff', '--name-only', '-z', '--no-renames', fork, 'HEAD').decode()
        return [f for f in changed.split('\0') if f]
    except subprocess.CalledProcessError as e:
        print(f'cannot tell what changed since {base}, so every break runs: {e.stderr.decode().strip()}', file=sys.stderr)
        return None


def left_out(breaks, base, changed):
    """what a pull request's macOS job doesn't run: the tests Linux runs, and the slow ones nothing changed for"""
    if not base:
        return []
    running = {breaks.tests[name] for name in breaks.select(changed)}
    return sorted(breaks.portable) + [test for test in SLOW if test not in running]


def verdict(name, test, failed, output):
    """why the break wasn't caught, or None"""
    if not failed:
        return f"{test} didn't fail on it"
    lines = set(output.split('\n')) if name in WHOLE else output
    missing = [line for line in LINES.get(name, ()) if line not in lines]
    return f'{test} failed, but not at: ' + ' | '.join(missing) if missing else None


def call(command, cwd, env, timeout=None):
    """a command's status and output; None for one that outlives the timeout, which is killed with what it started"""
    with tempfile.TemporaryFile() as out:
        process = subprocess.Popen(command, cwd=cwd, env={**os.environ, **env}, stdin=subprocess.DEVNULL, stdout=out,
                                   stderr=subprocess.STDOUT, start_new_session=True)
        try:
            status = process.wait(timeout)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
            status = None
        out.seek(0)
        return status, out.read().decode(errors='replace')


def patch(tree, name, *options):
    # git apply skips, without an error, a file outside the folder of a repository it finds above the tree
    return call(['git', 'apply', *options, f'tests/breaks/{name}.patch'], tree,
                {'GIT_CEILING_DIRECTORIES': str(Path(tree).resolve().parent)})


def run_one(name, test, tree, command, failure, timeout=None):
    """applies the break, runs its test and takes the break back: why it wasn't caught, or None, and the output"""
    status, output = patch(tree, name)
    if status != 0:
        return "doesn't apply", output
    status, output = call(command, tree, {'MULLION_FAIL_FAST': '1'}, timeout)
    reverted, said = patch(tree, name, '-R')
    if reverted != 0:
        raise Error(f"tests/breaks/{name}.patch: can't be taken back\n{said}")
    if status is None:
        return f'{test} took more than {timeout} s', output
    return verdict(name, test, bool(status) and bool(re.search(failure, output, re.M)), output), output


def report(name, missed, output, seconds):
    end = f'MISSED: {missed}' if missed else 'caught'
    print(f'::group::{name}: {end} ({seconds:.1f} s)\n{output.rstrip()}\n::endgroup::', flush=True)
    if missed:
        print(f'::error::tests/breaks/{name}.patch: {missed}', flush=True)


def run_linux(breaks, names, jobs):
    """every break in a copy of the checkout's files, one copy for each job"""
    files = [f for f in git(breaks.root, 'ls-files', '-z', '--recurse-submodules').decode().split('\0') if f]
    trees = queue.Queue()

    def one(name):
        test, tree, start = breaks.tests[name], trees.get(), time.monotonic()
        try:
            # verify.sh names a test that failed so, and one that doesn't build "FAIL build <test>"
            return (name, *run_one(name, test, tree, ['bash', 'tools/verify.sh', '--tests', test, '--jobs', '1'],
                                   rf'^FAIL {test}$', TIMEOUT), time.monotonic() - start)
        finally:
            trees.put(tree)

    missed = {}
    with tempfile.TemporaryDirectory(prefix='mullion-breaks.') as folder:
        for n in range(min(jobs, len(names))):
            tree = Path(folder) / str(n)
            for f in files:
                (tree / f).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(breaks.root / f, tree / f, follow_symlinks=False)
            trees.put(tree)
        with ThreadPoolExecutor(jobs) as pool:
            for name, why, output, seconds in pool.map(one, names):
                report(name, why, output, seconds)
                if why:
                    missed[name] = why
    return missed


def run_macos(breaks, names, build):
    """every break in the checkout itself, whose meson build rebuilds what the break changes"""
    missed = {}
    for name in names:
        test, start = breaks.tests[name], time.monotonic()
        # meson's own count of failed tests: a build that fails, a timeout, a skip or a test meson doesn't know is none
        why, output = run_one(name, test, breaks.root, ['meson', 'test', '-C', build, test, '--print-errorlogs'],
                              r'^Fail: +1 *$')
        report(name, why, output, time.monotonic() - start)
        if why:
            missed[name] = why
    dirty = git(breaks.root, 'status', '--porcelain', '--', 'src', 'tools').decode()
    if dirty:
        raise Error(f'the breaks left changes behind:\n{dirty}')
    return missed


def job_outputs(**values):
    if os.environ.get('GITHUB_OUTPUT'):
        with open(os.environ['GITHUB_OUTPUT'], 'a') as f:
            f.writelines(f'{key}={value}\n' for key, value in values.items())


def covered(selected, ran):
    missing = sorted(set(selected) - set(ran))
    if not selected:
        raise Error('no selected breaks were named')
    if missing:
        raise Error(f'{len(missing)} selected host breaks ran on neither platform: {" ".join(missing)}')
    return f'all {len(set(selected))} selected host breaks failed their tests'


def main():
    parser = argparse.ArgumentParser()
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('check')
    run = commands.add_parser('run')
    run.add_argument('platform', choices=['linux', 'macos'])
    run.add_argument('--build', default='build')
    run.add_argument('--jobs', type=int, default=4)
    run.add_argument('--dry-run', action='store_true')
    left = commands.add_parser('left-out')
    for p in run, left:
        p.add_argument('--base', default='')
    cover = commands.add_parser('covered')
    cover.add_argument('--selected', required=True)
    cover.add_argument('--ran', required=True)
    args = parser.parse_args()

    if args.command == 'covered':
        print(covered(args.selected.split(), args.ran.split()))
        return
    breaks = Breaks(ROOT)
    summary = breaks.check()
    if args.command == 'check':
        print(summary)
        return
    changed = changed_files(ROOT, args.base)
    if args.command == 'left-out':
        print('\n'.join(left_out(breaks, args.base, changed)))
        return
    selected = breaks.select(changed)
    names = [name for name in selected if breaks.platforms[name] == args.platform]
    print(f'{summary}\n{len(selected)} of {len(breaks.active)} selected, {len(names)} of them on {args.platform}:',
          *names, flush=True)
    if args.dry_run:
        return
    missed = (run_linux(breaks, names, args.jobs) if args.platform == 'linux' else
              run_macos(breaks, names, args.build))
    job_outputs(selected=' '.join(selected), ran=' '.join(name for name in names if name not in missed))
    if missed:
        raise Error(f'{len(missed)} of {len(names)} host breaks were missed: {" ".join(missed)}')
    print(f'{len(names)} host breaks on {args.platform}, each failed its test')


if __name__ == '__main__':
    try:
        main()
    except Error as e:
        for line in str(e).splitlines():
            print(f'::error::{line}', file=sys.stderr)
        sys.exit(1)
