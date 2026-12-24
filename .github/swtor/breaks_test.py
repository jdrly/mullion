#!/usr/bin/env python3
# breaks.py's tests: which platform a host break runs on, what a pull request's changes select, and controls that
# plant a break nobody would run and a break nobody would notice. Needs git, bash and a C++ compiler.
#
#   python3 -I -B .github/swtor/breaks_test.py
import importlib.util
import os
import shutil
import subprocess
import tempfile
import unittest
import unittest.mock
from pathlib import Path

spec = importlib.util.spec_from_file_location('breaks', Path(__file__).resolve().parent / 'breaks.py')
b = importlib.util.module_from_spec(spec)
spec.loader.exec_module(b)

REPO = b.Breaks(b.ROOT)
CONVERTER = {'host_check_root_ranges', 'host_coherent_version', 'host_converter_fixes', 'host_guard_static_ranges',
             'host_shader_lines', 'host_tessellator', 'host_texel_forms'}


def tests_of(names):
    return {REPO.tests[name] for name in names}


class Partition(unittest.TestCase):
    def test_every_break_file_has_one_platform(self):
        REPO.check()
        linux, macos, left = (REPO.on(platform) for platform in ('linux', 'macos', 'left out'))
        files = {p.name[:-len('.patch')] for p in (b.ROOT / 'tests/breaks').iterdir() if p.name.startswith('host_')}
        self.assertEqual(sorted(linux + macos + left), sorted(files | set(b.ALIASES)))
        self.assertEqual(tests_of(left), {'host_metal4_parts'})
        self.assertTrue(CONVERTER | {'host_layer_apply', 'host_texture_compression'} == tests_of(macos))


class Planted(unittest.TestCase):
    """a repository of its own, with what the runner reads, to plant breaks in"""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        for name in 'tools', 'tests/host', 'tests/breaks', 'src/winemetal/unix', 'src/util':
            shutil.copytree(b.ROOT / name, self.root / name)

    def plant(self, name, path, old, new):
        """a break that makes one replacement in a file"""
        text = (self.root / path).read_text()
        self.assertEqual(text.count(old), 1)
        with tempfile.TemporaryDirectory() as folder:
            for side, content in ('a', text), ('b', text.replace(old, new)):
                (Path(folder) / side / path).parent.mkdir(parents=True)
                (Path(folder) / side / path).write_text(content)
            diff = subprocess.run(['diff', '-u', f'a/{path}', f'b/{path}'], cwd=folder, capture_output=True, text=True)
        (self.root / f'tests/breaks/{name}.patch').write_text(diff.stdout)

    def commit(self):
        for command in ['init', '-q'], ['add', '-A'], ['-c', 'user.name=t', '-c', 'user.email=t@localhost', '-c',
                                                      'commit.gpgsign=false', 'commit', '-qm', 'planted']:
            b.git(self.root, *command)

    def test_a_break_of_no_test_fails(self):
        self.plant('host_nowhere', 'src/winemetal/unix/flight_cap.h', '#pragma once', '#pragma once //')
        with self.assertRaisesRegex(b.Error, r'host_nowhere\.patch: .* neither platform'):
            b.Breaks(self.root).check()

    def test_a_misnamed_break_fails(self):
        shutil.copy(self.root / 'tests/breaks/host_stats.patch', self.root / 'tests/breaks/host_stats-2.patch')
        with self.assertRaisesRegex(b.Error, r'host_stats-2\.patch: not tests/breaks/host_'):
            b.Breaks(self.root).check()

    def test_a_test_dropped_from_the_portable_list_runs_on_macos(self):
        verify = self.root / 'tools/verify.sh'
        verify.write_text(verify.read_text().replace('  host_stats\n', '', 1))
        planted = b.Breaks(self.root)
        planted.check()
        self.assertEqual(planted.active, REPO.active)
        self.assertEqual({n for n in planted.on('macos')} - set(REPO.on('macos')),
                         {'host_stats', 'host_stats.2', 'host_stats.3'})

    def test_a_test_dropped_from_meson_fails(self):
        meson = self.root / 'tests/host/meson.build'
        meson.write_text(meson.read_text().replace("test('host_layer_apply'", "test('host_layer'"))
        with self.assertRaisesRegex(b.Error, r'host_layer_apply\.4\.patch: .* neither platform'):
            b.Breaks(self.root).check()

    def test_breaks_nobody_notices_are_missed(self):
        header = 'src/winemetal/unix/flight_cap.h'
        self.plant('host_flight_cap.91', header, '#pragma once', '#pragma once // changes nothing')
        self.plant('host_flight_cap.92', header, '#pragma once', '#pragma once\n#error does not build')
        shutil.copy(self.root / 'tests/breaks/host_flight_cap.patch', self.root / 'tests/breaks/host_flight_cap.93.patch')
        self.plant('host_flight_cap.94', header, '#pragma once', '#pragma twice')
        stale = self.root / 'tests/breaks/host_flight_cap.94.patch'
        stale.write_text(stale.read_text().replace('-#pragma once', '-#pragma gone'))
        self.commit()
        breaks = b.Breaks(self.root)
        self.addCleanup(b.LINES.pop, 'host_flight_cap.93')
        b.LINES['host_flight_cap.93'] = ['a line it never says']
        reports, b.report = b.report, lambda *_: None
        self.addCleanup(setattr, b, 'report', reports)
        missed = b.run_linux(breaks, [n for n in breaks.on('linux') if n.startswith('host_flight_cap')], 4)
        self.assertEqual(missed, {
            'host_flight_cap.91': "host_flight_cap didn't fail on it",
            'host_flight_cap.92': "host_flight_cap didn't fail on it",
            'host_flight_cap.93': 'host_flight_cap failed, but not at: a line it never says',
            'host_flight_cap.94': "doesn't apply",
        })

    def test_changed_files(self):
        self.commit()
        base = b.git(self.root, 'rev-parse', 'HEAD').decode().strip()
        (self.root / 'tests/host/rc.cpp').rename(self.root / 'tests/host/rc2.cpp')
        self.commit()
        self.assertEqual(b.changed_files(self.root, base), ['tests/host/rc.cpp', 'tests/host/rc2.cpp'])
        self.assertIsNone(b.changed_files(self.root, ''))
        with open(os.devnull, 'w') as null, unittest.mock.patch('sys.stderr', null):
            self.assertIsNone(b.changed_files(self.root, '1' * 40))


class Selection(unittest.TestCase):
    def reached(self, *changed):
        """the breaks selected beside the canaries"""
        selected = REPO.select(list(changed))
        self.assertLessEqual(set(b.CANARIES), set(selected))
        self.assertEqual(len(b.CANARIES), 5)
        self.assertEqual({REPO.platforms[name] for name in b.CANARIES}, {'linux', 'macos'})
        return set(selected) - set(b.CANARIES)

    def every(self, *tests):
        return {name for name in REPO.active if REPO.tests[name] in tests} - set(b.CANARIES)

    def test_changes_that_reach_no_break(self):
        for path in 'docs/swtor/README.md', '.github/CONTRIBUTING.md', 'src/d3d11/d3d11_device.cpp', 'tests/run.py':
            self.assertEqual(self.reached(path), set(), path)

    def test_changes_that_reach_some(self):
        self.assertEqual(self.reached('src/mullion/mullion_ranges.hpp'), self.every('host_ranges'))
        self.assertEqual(self.reached('src/winemetal/unix/layer.c'), self.every('host_layer_apply'))
        self.assertEqual(self.reached('tests/breaks/host_stats.2.patch'), {'host_stats.2'})
        # through the custom_target that copies the source, and its script
        self.assertEqual(self.reached('src/d3d12/d3d12_pipeline_graphics.cpp'), self.every('host_compile_key'))
        self.assertEqual(self.reached('tests/host/compile_key.py'), self.every('host_compile_key'))
        self.assertEqual(self.reached('tests/host/condition_variable.py'), self.every('host_condition_variable'))
        self.assertLessEqual(self.every('host_session', 'host_stats', 'host_shader_lines'),
                             self.reached('tests/swtor/fixtures/session.log'))

    def test_the_converter_reaches_every_test_that_has_it(self):
        for path in 'src/airconv/new.hpp', 'src/airconv/nt/air_builder.cpp', 'libs/DXBCParser/new.h':
            self.assertLessEqual(self.every(*CONVERTER), self.reached(path), path)
        # headers it includes from elsewhere
        for path in 'src/winemetal/winemetal.h', 'include/ftl.hpp', 'src/mullion/mullion_command_constants.hpp':
            self.assertLessEqual(self.every(*CONVERTER), self.reached(path), path)
        self.assertFalse({'linux'} & {REPO.platforms[n] for n in self.reached('src/airconv/new.hpp')})

    def test_changes_that_select_everything(self):
        for path in ('.github/workflows/swtor.yml', '.github/swtor/breaks.py', 'tools/verify.sh', 'meson.build',
                     'tests/host/meson.build', 'src/mullion/meson.build', 'meson.options', 'build-win64.txt',
                     'include/native/directx'):
            self.assertEqual(REPO.select(['docs/swtor/README.md', path]), REPO.active, path)
        self.assertEqual(REPO.select(None), REPO.active)

    def test_a_break_is_reached_by_what_it_patches(self):
        inputs = REPO.inputs()
        for name in REPO.active:
            test = REPO.tests[name]
            patched = REPO.patched(name)
            self.assertTrue(patched, name)
            # found from the test's own declaration, not only from the patch
            for path in patched:
                self.assertTrue(path in inputs[test] or REPO.meson[test][1] and path.startswith(b.CONVERTER),
                                f'{name}: {path}')
                self.assertIn(name, REPO.select([path]))

    def test_left_out(self):
        self.assertEqual(b.left_out(REPO, '', None), [])
        self.assertEqual(b.left_out(REPO, 'base', ['src/d3d11/d3d11_device.cpp']), sorted(REPO.portable) + b.SLOW)
        self.assertEqual(b.left_out(REPO, 'base', None), sorted(REPO.portable))
        for path in ('src/airconv/dxbc_converter.cpp', 'libs/DXBCParser/new.h', 'tests/tessellator.hpp',
                     'tests/reference/reference.cpp', 'tests/host/tessellator.cpp', 'tests/host/metal/metal_stdlib',
                     'tests/breaks/host_tessellator.3.patch', 'tests/meson.build', '.github/workflows/swtor.yml'):
            self.assertNotIn('host_tessellator', b.left_out(REPO, 'base', [path]), path)
        self.assertNotIn('host_texel_forms', b.left_out(REPO, 'base', ['tests/host/texel_forms.cpp']))


class Results(unittest.TestCase):
    def test_verdict(self):
        self.assertIsNone(b.verdict('host_stats', 'host_stats', True, ''))
        self.assertEqual(b.verdict('host_stats', 'host_stats', False, ''), "host_stats didn't fail on it")
        line = b.LINES['host_ranges.12'][0]
        self.assertIsNone(b.verdict('host_ranges.12', 'host_ranges', True, f'x\n{line}\ny'))
        self.assertIn('not at', b.verdict('host_ranges.12', 'host_ranges', True, f'x\n{line}0\ny'))
        self.assertIn('not at', b.verdict('host_check_root_ranges.8', 'host_check_root_ranges', True, b.CBV_INDEX))

    def test_covered(self):
        linux, macos = REPO.on('linux'), REPO.on('macos')
        b.covered(REPO.active, linux + macos)
        with self.assertRaisesRegex(b.Error, r'1 selected host breaks ran on neither platform: host_layer_apply\.3$'):
            b.covered(REPO.active, linux + [name for name in macos if name != 'host_layer_apply.3'])
        with self.assertRaises(b.Error):
            b.covered(REPO.active, linux)
        with self.assertRaises(b.Error):
            b.covered([], [])


if __name__ == '__main__':
    unittest.main()
