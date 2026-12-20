"""Unit tests for the canonical build entry. Run with:
  python -I -B -m unittest discover -s scripts -p test_build.py

No compiler is invoked. The console-code-page case needs an attached console
and is skipped without one; it restores the previous code page afterwards.
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

import build


def fake_visual_studio(root):
    """Lay out vcvars64.bat and cl.exe the way a real installation does."""
    for relative in (build.VCVARS, Path('VC/Tools/MSVC/14.0/bin/Hostx64/x64/cl.exe'),
                     build.CMAKE, build.NINJA):
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('', encoding='utf-8')
    return root


class VsInstallDir(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.vs = fake_visual_studio(self.root / 'vs')
        self.env = {'ProgramFiles(x86)': str(self.root / 'empty')}
        self.cl = self.vs / 'VC/Tools/MSVC/14.0/bin/Hostx64/x64/cl.exe'
        self.cache = 'CMAKE_GENERATOR:INTERNAL=Ninja\nCMAKE_CXX_COMPILER:FILEPATH={}\n'.format(
            self.cl.as_posix())

    def test_environment_override_wins(self):
        self.assertEqual(build.vs_install_dir(dict(self.env, OLY_VS_INSTALL=str(self.vs)), ''), self.vs)

    def test_override_without_vcvars_is_ignored(self):
        env = dict(self.env, OLY_VS_INSTALL=str(self.root))
        self.assertEqual(build.vs_install_dir(env, self.cache), self.vs)

    def test_derived_from_the_configured_compiler(self):
        self.assertEqual(build.vs_install_dir(self.env, self.cache), self.vs)

    def test_none_without_any_source(self):
        self.assertIsNone(build.vs_install_dir(self.env, ''))
        self.assertIsNone(build.vs_install_dir(self.env, 'CMAKE_GENERATOR:INTERNAL=Ninja\n'))

    def test_missing_vswhere_directory(self):
        self.assertIsNone(build.vs_install_dir({}, ''))


class ToolPaths(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.vs = fake_visual_studio(Path(self.tmp.name))

    def test_bundled_tools(self):
        self.assertEqual(build.tool_paths(self.vs), (str(self.vs / build.CMAKE), str(self.vs / build.NINJA)))

    def test_fall_back_to_path_when_not_bundled(self):
        partial = Path(self.tmp.name) / 'partial'
        partial.mkdir()
        (partial / build.VCVARS).parent.mkdir(parents=True)
        (partial / build.VCVARS).write_text('', encoding='utf-8')
        self.assertEqual(build.tool_paths(partial), ('cmake', 'ninja'))

    def test_caller_environment(self):
        self.assertEqual(build.tool_paths(None), ('cmake', 'ninja'))


class ToolPathPrefix(unittest.TestCase):
    def test_directories_of_absolute_tools_once_in_order(self):
        self.assertEqual(build.tool_path_prefix('D:/VS/Ninja/ninja.exe', 'D:/VS/CMake/bin/cmake.exe'),
                         'D:/VS/Ninja;D:/VS/CMake/bin')
        self.assertEqual(build.tool_path_prefix('D:/VS/bin/ninja.exe', 'D:/VS/bin/cmake.exe'),
                         'D:/VS/bin')

    def test_bare_names_need_no_prefix(self):
        self.assertEqual(build.tool_path_prefix('ninja', 'cmake'), '')


class PinnedCommandLine(unittest.TestCase):
    def test_tools_precede_the_msvc_environment_and_the_console_pin(self):
        vs = Path('D:/VS')
        call = 'call "{}" >nul && '.format(vs / build.VCVARS)
        line = build.pinned_command_line('cmake --build', vs, 'cmd.exe', 'D:/VS/Ninja')
        self.assertEqual(line, 'cmd.exe /d /s /c "set "PATH=D:/VS/Ninja;%PATH%" && ' + call
                         + 'chcp 65001 >nul && set "VSLANG=1033" && cmake --build"')

    def test_without_visual_studio_keeps_the_pin(self):
        line = build.pinned_command_line('ninja -n', None, 'cmd.exe')
        self.assertEqual(line, 'cmd.exe /d /s /c "chcp 65001 >nul && set "VSLANG=1033" && ninja -n"')


class PendingSteps(unittest.TestCase):
    def test_no_work(self):
        self.assertEqual(build.pending_steps("ninja: Entering directory `b'\nninja: no work to do.\n"), 0)

    def test_counts_scheduled_steps(self):
        output = "ninja: Entering directory `b'\n[1/3] Building CXX object a.obj\n[2/3] Linking x\n" \
                 "[3/3] Linking y\n"
        self.assertEqual(build.pending_steps(output), 3)


class DepsPrefix(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.rules = Path(self.tmp.name) / 'CMakeFiles' / 'rules.ninja'
        self.rules.parent.mkdir()
        self.build = Path(self.tmp.name)

    def write(self, line):
        self.rules.write_bytes(b'# localized /showIncludes string\n' + line + b'\n')

    def test_english_and_utf8_prefixes_pass(self):
        self.write(b'msvc_deps_prefix = Note: including file: ')
        self.assertTrue(build.deps_prefix_is_utf8(self.build))
        self.write('msvc_deps_prefix = 注意: 包含文件:  '.encode('utf-8'))
        self.assertTrue(build.deps_prefix_is_utf8(self.build))

    def test_gbk_prefix_fails(self):
        self.write('msvc_deps_prefix = 注意: 包含文件:  '.encode('gbk'))
        self.assertFalse(build.deps_prefix_is_utf8(self.build))

    def test_without_rules_or_prefix_passes(self):
        self.assertTrue(build.deps_prefix_is_utf8(self.build))
        self.write(b'other = value\n')
        self.assertTrue(build.deps_prefix_is_utf8(self.build))


class OutputsWithoutDeps(unittest.TestCase):
    def test_lists_only_outputs_with_empty_dependency_lists(self):
        listing = "ninja: Entering directory `b'\n" \
                  "a.obj: #deps 0, deps mtime 8194587805386044 (VALID)\n" \
                  "b.obj: #deps 131, deps mtime 8188118865865625 (VALID)\n" \
                  "    ../../src/core/include/oly/core/ulid.hpp\n" \
                  "    c: #deps 0, x\n"
        self.assertEqual(build.outputs_without_deps(listing), ['a.obj'])

    def test_empty_listing(self):
        self.assertEqual(build.outputs_without_deps(''), [])


class Defines(unittest.TestCase):
    def test_plain_cache_variables_pass(self):
        self.assertTrue(build.valid_defines(['VCPKG_MANIFEST_INSTALL=OFF', 'OLY_BUILD_TESTS=ON',
                                             'CMAKE_CXX_FLAGS=/DVALUE=1']))

    def test_metacharacters_and_bare_names_fail(self):
        for bad in ('X=a&b', 'X=a|b', 'X=a"b', 'X=a%PATH%', 'X', '=1'):
            self.assertFalse(build.valid_defines([bad]), bad)


@unittest.skipUnless(os.name == 'nt', 'cmd.exe only')
class PinnedConsole(unittest.TestCase):
    def test_wrapper_pins_code_page(self):
        comspec = os.environ.get('ComSpec', 'cmd.exe')
        before = subprocess.run('{} /d /c chcp'.format(comspec), capture_output=True, timeout=30)
        current = re.search(rb'(\d+)\s*$', before.stdout.strip())
        if current:
            self.addCleanup(subprocess.run, '{} /d /c chcp {} >nul'.format(comspec, current.group(1).decode()),
                            capture_output=True)
        result = subprocess.run(build.pinned_command_line('chcp', None, comspec),
                                capture_output=True, timeout=30)
        if result.returncode and b'65001' not in result.stdout:
            self.skipTest('no console attached; chcp unavailable')
        self.assertEqual(result.returncode, 0)
        self.assertIn(b'65001', result.stdout)


if __name__ == '__main__':
    unittest.main()
