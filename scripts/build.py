#!/usr/bin/env python3
"""Canonical Windows build entry for oly-engine (Ninja + MSVC, stdlib only).

Example:
  python scripts/build.py                   # configure if needed, build every target, verify
  python scripts/build.py oly_tests -j 8    # build selected targets
  python scripts/build.py --check           # verify only; exit 2 when anything is pending
  python scripts/build.py --configure       # re-run cmake --preset win-release, then verify
  python scripts/build.py --configure --define VCPKG_MANIFEST_INSTALL=OFF

Every configure, build and query this script starts runs inside one pinned
environment: the MSVC x64 environment, console code page 65001 and VSLANG=1033.
The source tree lives under a non-ASCII path, which makes that pin a
correctness requirement rather than cosmetics:

- CMake re-detects the localized /showIncludes prefix on every configure and
  writes it to CMakeFiles/rules.ninja in the console code page it ran in.
- MSVC reports each included header on that same code page.
- Ninja compares the two byte for byte and resolves dependency paths as UTF-8.

Configured or built from a GBK console, the tree ends up in one of two broken
states: the prefix never matches and objects are recorded with no dependencies
(a dry-run then claims "no work" although header edits no longer trigger
rebuilds), or dependencies are recorded as unresolvable GBK paths and Ninja
recompiles those objects on every build. This entry therefore reconfigures when
rules.ninja carries a non-UTF-8 prefix, rebuilds objects left without
dependencies, and exits 2 unless the tree is verifiably converged. Do not
replace it with ad-hoc cmake/ninja calls or hand-written batch files.

Build outputs stay in build/<preset>/ (default win-release). Scratch output such
as logs belongs in build/logs/, never in the repository root or at the top of a
build directory. This script prints no secrets.

Visual Studio is located from OLY_VS_INSTALL, else from the configured build
directory (CMAKE_CXX_COMPILER), else through vswhere (prerelease instances
included). Its CMake and Ninja directories are put first on PATH so that a
fresh configure finds the build program. Set VCPKG_ROOT before the first
configure. Exit codes: 0 converged, 1 configure/build failure or usage error,
2 build tree not converged.
"""
import argparse
import locale
import os
from pathlib import Path
import re
import subprocess

VCVARS = Path('VC') / 'Auxiliary' / 'Build' / 'vcvars64.bat'
VSWHERE = Path('Microsoft Visual Studio') / 'Installer' / 'vswhere.exe'
CMAKE = Path('Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe')
NINJA = Path('Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe')
NAME = re.compile(r'[A-Za-z0-9_.-]+\Z')
DEFINE = re.compile(r'[A-Za-z0-9_.+-]+=[^"&|<>^%\r\n]*\Z')
COMPILER_CACHE_ENTRY = re.compile(r'^CMAKE_CXX_COMPILER:[A-Z]+=(.+)$', re.MULTILINE)
DEPS_COUNT = re.compile(r'^(\S.+?): #deps (\d+),', re.MULTILINE)


def vs_install_dir(env, cache=''):
    """Visual Studio installation to use, or None for the caller's own environment."""
    override = env.get('OLY_VS_INSTALL')
    if override and (Path(override) / VCVARS).is_file():
        return Path(override)
    match = COMPILER_CACHE_ENTRY.search(cache)
    if match:
        for parent in Path(match.group(1).strip()).parents:
            if (parent / VCVARS).is_file():
                return parent
    if env.get('ProgramFiles(x86)'):
        vswhere = Path(env['ProgramFiles(x86)']) / VSWHERE
        if vswhere.is_file():
            found = subprocess.run(
                [str(vswhere), '-latest', '-prerelease', '-products', '*', '-requires',
                 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property',
                 'installationPath'], capture_output=True, text=True, timeout=30)
            for line in found.stdout.splitlines():
                line = line.strip()
                if line and (Path(line) / VCVARS).is_file():
                    return Path(line)
    return None


def tool_paths(vs):
    if vs is None:
        return 'cmake', 'ninja'
    cmake, ninja = vs / CMAKE, vs / NINJA
    return (str(cmake) if cmake.is_file() else 'cmake',
            str(ninja) if ninja.is_file() else 'ninja')


def tool_path_prefix(ninja, cmake):
    """Directories of the located tools, to put first on PATH for a fresh configure."""
    dirs = []
    for tool in (ninja, cmake):
        if os.path.isabs(tool) and os.path.dirname(tool) not in dirs:
            dirs.append(os.path.dirname(tool))
    return ';'.join(dirs)


def windows_sdk_dirs(env):
    """(include, lib, bin) suffixes of the newest installed Windows 10/11 SDK, or None.

    vcvars64 discovers the SDK through reg.exe. Where registry access is unavailable
    (locked-down sandboxes, stripped images) the files are still on disk, so fall back
    to enumerating `Windows Kits/10` and use the newest complete version.
    """
    root = Path(env.get('ProgramFiles(x86)', r'C:\Program Files (x86)')) / 'Windows Kits' / '10'
    versions = []
    for version_dir in (root / 'Include').glob('10.*'):
        version = version_dir.name
        lib_root = root / 'Lib' / version
        if not (version_dir / 'um' / 'windows.h').is_file():
            continue
        if not (version_dir / 'ucrt').is_dir() or not (lib_root / 'ucrt' / 'x64').is_dir():
            continue
        if not (lib_root / 'um' / 'x64').is_dir():
            continue
        parts = version.split('.')
        if all(part.isdigit() for part in parts):
            versions.append((tuple(int(part) for part in parts), version))
    if not versions:
        return None
    version = max(versions)[1]
    base = root / 'Include' / version
    include = [str(base / name) for name in ('ucrt', 'shared', 'um', 'winrt')
               if (base / name).is_dir()]
    lib_base = root / 'Lib' / version
    lib = [str(lib_base / 'ucrt' / 'x64'), str(lib_base / 'um' / 'x64')]
    bin_dir = root / 'bin' / version / 'x64'
    return include, lib, str(bin_dir) if bin_dir.is_dir() else None


def with_windows_sdk(env):
    """Append the on-disk Windows SDK to INCLUDE/LIB/PATH when vcvars could not.

    A captured environment that already carries the SDK is left untouched. Paths are
    matched case-insensitively because cmd.exe variable names are case-insensitive.
    """
    sdk = windows_sdk_dirs(env)
    if sdk is None:
        return env
    include, lib, bin_dir = sdk
    out = dict(env)
    names = {key.upper(): key for key in out}

    def append(name, values):
        key = names.get(name)
        if key is None:
            out[name] = ';'.join(values)
            names[name] = name
            return
        current = out[key]
        out[key] = current + ';' + ';'.join(values) if current else ';'.join(values)

    if not any('\\ucrt' in part.lower() for part in (out.get(names.get('INCLUDE', 'INCLUDE'), '')
                                                     or '').split(';')):
        append('INCLUDE', include)
    if not any(part.rstrip('\\').lower().endswith('\\ucrt\\x64')
               for part in (out.get(names.get('LIB', 'LIB'), '') or '').split(';')):
        append('LIB', lib)
    if bin_dir and bin_dir.lower() not in (out.get(names.get('PATH', 'PATH'), '') or '').lower():
        append('PATH', [bin_dir])
    return out


def vcvars_environment(vs, comspec, env):
    """Capture the environment vcvars64 produces, with the on-disk SDK appended.

    Running vcvars64 once and passing the resulting environment to each configure,
    build and query keeps the pin identical for every step and avoids a cmd.exe +
    vcvars start per command. Returns None when no Visual Studio was located, so the
    caller inherits its own environment.
    """
    if vs is None:
        return None
    line = 'call "{}" >nul && set'.format(vs / VCVARS)
    done = subprocess.run('{} /d /s /c "{}"'.format(comspec, line),
                          capture_output=True, env=env, timeout=120)
    text = done.stdout.decode(locale.getpreferredencoding(False) or 'mbcs', errors='replace')
    captured = {}
    for row in text.splitlines():
        if '=' not in row or row.startswith('='):
            continue
        key, value = row.split('=', 1)
        if key:
            captured[key] = value
    if not captured:
        return None
    return with_windows_sdk(captured)


def pinned_command_line(script, vs, comspec, path_prefix=''):
    """cmd.exe command line: tool directories on PATH, MSVC environment, code page 65001, VSLANG, script.

    The PATH prefix must come before vcvars64: cmd expands %PATH% when it parses the
    whole line, so a prefix applied afterwards would drop the directories vcvars adds.
    """
    tools = 'set "PATH={};%PATH%" && '.format(path_prefix) if path_prefix else ''
    environment = 'call "{}" >nul && '.format(vs / VCVARS) if vs is not None else ''
    return '{} /d /s /c "{}{}chcp 65001 >nul && set "VSLANG=1033" && {}"'.format(
        comspec, tools, environment, script)


def pending_steps(output):
    """Steps Ninja would still run; 0 when it reports no work."""
    if 'no work to do' in output:
        return 0
    return sum(1 for line in output.splitlines() if line.startswith('['))


def deps_prefix_is_utf8(build):
    """False when rules.ninja records the localized /showIncludes prefix in a non-UTF-8 encoding."""
    rules = Path(build) / 'CMakeFiles' / 'rules.ninja'
    if not rules.is_file():
        return True
    for line in rules.read_bytes().splitlines():
        if line.startswith(b'msvc_deps_prefix = '):
            try:
                line.decode('utf-8')
            except UnicodeDecodeError:
                return False
    return True


def outputs_without_deps(deps_output):
    """Outputs whose recorded dependency list is empty in `ninja -t deps` output."""
    return [match.group(1) for match in DEPS_COUNT.finditer(deps_output) if match.group(2) == '0']


def valid_defines(defines):
    """True when every --define is a plain NAME=VALUE free of cmd.exe metacharacters."""
    return all(DEFINE.match(d) for d in defines)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('targets', nargs='*', help='CMake targets; default builds every target')
    parser.add_argument('--preset', default='win-release',
                        help='CMake preset; outputs go to build/<preset> (default: win-release)')
    parser.add_argument('--jobs', type=int, default=int(os.environ.get('OLY_BUILD_JOBS', '4')),
                        help='parallel jobs (default: 4, or OLY_BUILD_JOBS)')
    parser.add_argument('--configure', action='store_true', help='run cmake --preset, then verify')
    parser.add_argument('--define', action='append', default=[], metavar='NAME=VALUE',
                        help='cache variable passed to the next configure; repeatable')
    parser.add_argument('--check', action='store_true',
                        help='verify only; exit 2 when any step is pending')
    args = parser.parse_args()
    if os.name != 'nt':
        print('build.py drives cmd.exe and MSVC; on other systems use cmake --build --preset <preset>.')
        return 1
    if (args.jobs < 1 or not valid_defines(args.define)
            or any(not NAME.match(name) for name in args.targets + [args.preset])):
        parser.error('targets and --preset must be plain names, --jobs a positive integer, '
                     '--define NAME=VALUE without cmd.exe metacharacters')

    root = Path(__file__).resolve().parent.parent
    build = root / 'build' / args.preset
    cache_file = build / 'CMakeCache.txt'
    cache = cache_file.read_text(encoding='utf-8', errors='replace') if cache_file.is_file() else ''
    vs = vs_install_dir(os.environ, cache)
    cmake, ninja = tool_paths(vs)
    comspec = os.environ.get('ComSpec', 'cmd.exe')
    path_prefix = tool_path_prefix(ninja, cmake)
    suffix = ' ' + ' '.join(args.targets) if args.targets else ''
    build_env = vcvars_environment(vs, comspec, dict(os.environ))

    def run_live(script):
        line = pinned_command_line(script, None, comspec, path_prefix)
        return subprocess.run(line, cwd=str(root), env=build_env).returncode

    def run_captured(script):
        line = pinned_command_line(script, None, comspec, path_prefix)
        done = subprocess.run(line, cwd=str(root), capture_output=True, env=build_env)
        return done.stdout.decode('utf-8', errors='replace'), done.returncode

    def objects_without_deps():
        output, code = run_captured('"{}" -C "{}" -t deps'.format(ninja, build))
        return outputs_without_deps(output) if code == 0 else []

    def verify():
        """0 when the selected targets are done and every object has recorded dependencies."""
        output, code = run_captured('"{}" -C "{}" -n{}'.format(ninja, build, suffix))
        if code:
            print('[build] convergence dry-run failed with exit {}; a console that allows '
                  'chcp 65001 is required.'.format(code))
            print(output[-2000:], end='')
            return 1
        pending, empty = pending_steps(output), objects_without_deps()
        if not pending and not empty:
            print('[build] converged: ninja -n reports no work to do and every object has '
                  'recorded dependencies.')
            return 0
        print('[build] NOT CONVERGED: {} step(s) pending, {} object(s) without recorded '
              'dependencies.'.format(pending, len(empty)))
        return 2

    print('[build] preset={} build={} jobs={} visual studio={}'.format(
        args.preset, build, args.jobs, vs or 'caller environment'), flush=True)
    prefix_utf8 = deps_prefix_is_utf8(build)
    if args.check:
        if not cache:
            print('[build] {} is not configured; run: python scripts/build.py --configure'.format(build))
            return 1
        return verify()
    if not cache and not os.environ.get('VCPKG_ROOT'):
        print('[build] first configure needs VCPKG_ROOT in the environment.')
        return 1

    if args.define or args.configure or not cache or not prefix_utf8:
        reason = ' (new build directory)' if not cache else (
            '' if prefix_utf8 else ' (rules.ninja carried a non-UTF-8 /showIncludes prefix)')
        print('[build] configuring in the pinned environment{}.'.format(reason))
        defines = ''.join(' -D ' + d for d in args.define)
        if run_live('"{}" --preset {}{}'.format(cmake, args.preset, defines)):
            print('[build] configure failed; see the messages above.')
            return 1
    if args.configure:
        return verify()

    command = '"{}" --build "{}"{} -j {}'.format(
        cmake, build, ' --target ' + ' '.join(args.targets) if args.targets else '', args.jobs)
    if run_live(command):
        print('[build] build failed; see the messages above.')
        return 1
    status = verify()
    if status == 2:
        # Objects recorded without dependencies look up to date to Ninja; remove and rebuild once.
        empty = [path for path in objects_without_deps()
                 if path.endswith('.obj') and (build / path).is_file()]
        for path in empty:
            (build / path).unlink()
        if empty:
            print('[build] rebuilding {} object(s) that had no recorded dependencies.'.format(len(empty)))
            if run_live(command):
                print('[build] build failed; see the messages above.')
                return 1
            status = verify()
    if status == 0:
        print('[build] outputs: {}/tests/oly_tests.exe, {}/src/app/*.exe, {}/bench/*.exe'.format(
            build, build, build))
    return status


if __name__ == '__main__':
    raise SystemExit(main())
