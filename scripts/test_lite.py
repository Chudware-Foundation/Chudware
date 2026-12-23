#!/usr/bin/env python3
"""Run named suites or a budgeted, change-selected subset of the full Linux gate.

Native change selection uses the configured Ninja trees' compile database and CTest
files: the latter are CMake's expanded add_test registrations, including foreach loops.
"""
from __future__ import annotations

import argparse
import ast
from dataclasses import dataclass
import functools
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import time

if __package__:
    from . import change_impact, test_suites
else:
    import change_impact
    import test_suites


ROOT = Path(__file__).resolve().parent.parent
STAMP = Path('.cache/test_lite.stamp')
TIMINGS = Path('.cache/test_lite_times.json')
CPP_SUFFIXES = {'.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.hxx', '.inl', '.ipp', '.inc', '.tpp'}
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)
TARGET = re.compile(r'(?:^|[\\/])CMakeFiles[\\/]([^\\/]+)\.dir[\\/]')
REGISTRATION = re.compile(r'^add_test\(\[(=*)\[(.*?)\]\1\]\s+(.*)\)\s*$')
WINDOWS = os.name == 'nt'
# A developer checkout may keep an OCCT tree beside the gate's tree; a testbox slot
# configures only core/build-linux (the same CHUDWARE_WITH_OCCT=ON engine). Native
# Windows runs suites against the windows-occt preset tree and the CI host tree.
if WINDOWS:
    CORE_TREES = ('build/windows-occt',)
elif os.environ.get('CHUDWARE_TESTBOX') == '1':
    # A custom command or an older slot can leave a second, stale tree behind.
    CORE_TREES = ('core/build-linux',)
else:
    CORE_TREES = ('core/build-occt-linux', 'core/build-linux')
HOST_TREE = 'host/build-windows' if WINDOWS else 'host/build-linux'
RUNTIME_TARGETS = ('chudware', 'chudware-hostd', 'chudware-shape-build-worker')


def ctest_dir(build_dir: str) -> str:
    """The windows-occt preset nests core/ under its binary dir; the others are the tree."""
    return f'{build_dir}/core' if build_dir == 'build/windows-occt' else build_dir


@dataclass
class NativeSelection:
    build_dir: str
    targets: list[str]
    tests: list[str]
    uses_engine: bool = False


@dataclass
class Selection:
    changed: list[str]
    python_tests: list[str]
    native: list[NativeSelection]
    runtime_builds: list[str]
    check: bool
    unmatched: list[str]
    suites: tuple[str, ...] = ()
    scoped: tuple[str, ...] = ()


def build_path(path: str) -> bool:
    return any(part in {'build', 'CMakeFiles', '__pycache__', '.cache', '.pytest_cache'}
               or part.startswith('build-') for part in Path(path).parts)


def git(root: Path, *args: str) -> bytes:
    return subprocess.check_output(['git', *args], cwd=root, stderr=subprocess.PIPE)


def status_files(root: Path) -> set[str]:
    entries = git(root, 'status', '--porcelain=v1', '-z', '--untracked-files=all').split(b'\0')
    files: set[str] = set()
    i = 0
    while i < len(entries) and entries[i]:
        entry = entries[i]
        state = entry[:2].decode('ascii')
        path = os.fsdecode(entry[3:])
        # In -z mode a rename/copy has a second, old-path record.
        i += 2 if 'R' in state or 'C' in state else 1
        if any(c in state for c in 'MARCU?') and not build_path(path) and (root / path).is_file():
            files.add(path)
    return files


def pending_files(root: Path) -> set[str]:
    try:
        data = json.loads((root / STAMP).read_text(encoding='utf-8'))
        return set(data.get('pending', []))
    except (OSError, ValueError, AttributeError, TypeError):
        return set()


def default_files(root: Path, now_ns: int) -> set[str]:
    stamp = root / STAMP
    try:
        threshold = stamp.stat().st_mtime_ns
    except FileNotFoundError:
        threshold = now_ns - 24 * 60 * 60 * 1_000_000_000
    pending = pending_files(root)
    result = set()
    for path in status_files(root):
        try:
            if path in pending or (root / path).stat().st_mtime_ns > threshold:
                result.add(path)
        except FileNotFoundError:  # The file was removed while status was being read.
            pass
    return result


def changed_files(root: Path, since: str | None, files: list[str] | None,
                  now_ns: int) -> list[str]:
    if files is not None:
        result = set()
        for name in files:
            path = Path(name)
            absolute = path.resolve() if path.is_absolute() else (root / path).resolve()
            try:
                relative = absolute.relative_to(root.resolve()).as_posix()
            except ValueError as exc:
                raise ValueError(f'file is outside the repository: {name}') from exc
            if not absolute.is_file():
                raise ValueError(f'file does not exist: {name}')
            if build_path(relative):
                raise ValueError(f'file is in a build directory: {name}')
            result.add(relative)
        return sorted(result)
    if since is not None:
        revision = git(root, 'rev-parse', '--verify', '--end-of-options', f'{since}^{{commit}}').strip().decode('ascii')
        raw = git(root, 'diff', '--name-only', '--diff-filter=ACMR', '-z', revision, '--')
        raw += git(root, 'ls-files', '--others', '--exclude-standard', '-z')
        return sorted(path for path in map(os.fsdecode, raw.split(b'\0'))
                      if path and not build_path(path) and (root / path).is_file())
    return sorted(default_files(root, now_ns))


def is_test(path: Path) -> bool:
    # The runner's requested filename happens to start with test_, but is a CLI, not a suite.
    return (path.as_posix() != 'scripts/test_lite.py' and path.suffix == '.py'
            and (path.name.startswith('test_') or path.name.endswith('_test.py')))


def analyze_test(text: str, package: str) -> tuple[set[tuple[str, str]], bool]:
    try:
        tree = ast.parse(text)
    except SyntaxError:
        # Let pytest report malformed test files rather than silently ignoring them.
        return set(), True
    runnable = False
    for node in tree.body:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and node.name.startswith('test_'):
            runnable = True
        elif isinstance(node, ast.ClassDef) and (
            node.name.startswith('Test') or any(
                isinstance(item, (ast.FunctionDef, ast.AsyncFunctionDef)) and item.name.startswith('test_')
                for item in node.body
            )
        ):
            runnable = True
        elif isinstance(node, ast.ImportFrom) and any(
            (alias.asname or alias.name).startswith(('test_', 'Test')) or alias.name == '*'
            for alias in node.names
        ):
            runnable = True
        elif isinstance(node, (ast.Assign, ast.AnnAssign)):
            targets = node.targets if isinstance(node, ast.Assign) else [node.target]
            if any(isinstance(target, ast.Name) and target.id.startswith('test_') for target in targets):
                runnable = True
    result = set()
    for node in ast.walk(tree):
        if not isinstance(node, ast.ImportFrom):
            continue
        source = node.module or ''
        if node.level:
            try:
                source = importlib.util.resolve_name('.' * node.level + source, package)
            except (ImportError, ValueError):
                continue
        result.update((source, alias.name) for alias in node.names)
    return result, runnable


def imports_module(text: str, module: str, package: str,
                   imported: set[tuple[str, str]] | None = None) -> bool:
    if module in text and re.search(r'(?<![\w.])' + re.escape(module) + r'(?!\w)', text):
        return True
    parent, _, name = module.rpartition('.')
    imported = analyze_test(text, package)[0] if imported is None else imported
    return (parent, name) in imported or (parent, '*') in imported or any(
        source == module for source, _ in imported)


def python_selection(root: Path, changed: list[str], since: str) -> tuple[set[str], set[str], list[str]]:
    selected: set[str] = set()
    matched: set[str] = set()
    scoped: list[str] = []
    manifest = None
    directories: dict[Path, list[Path]] = {}
    contents: dict[Path, tuple[str, set[tuple[str, str]], bool]] = {}

    def test_contents(test: Path) -> tuple[str, set[tuple[str, str]], bool]:
        if test not in contents:
            text = test.read_text(encoding='utf-8', errors='replace')
            imported, runnable = analyze_test(text, '.'.join(test.relative_to(root).parent.parts))
            contents[test] = text, imported, runnable
        return contents[test]

    for name in changed:
        path = Path(name)
        for consumer in change_impact.input_tests(name):
            if not (root / consumer).is_file():
                raise ValueError(f'required test for {name} is missing: {consumer}')
            selected.add(consumer)
            matched.add(name)
        if path.suffix != '.py':
            continue
        if is_test(path) and test_contents(root / path)[2]:
            selected.add(name)
            matched.add(name)
        module = '.'.join(path.with_suffix('').parts)
        if path.stem == '__init__':
            module = '.'.join(path.parent.parts)
        if not module:
            continue
        impacts = ()
        if name in change_impact.HINT_FUNCTIONS:
            try:
                before = git(root, 'cat-file', 'blob', '--', f'{since}:{name}')
            except (OSError, subprocess.CalledProcessError):
                pass  # No baseline, e.g. an untracked file. Keep every importer.
            else:
                impacts = change_impact.affected(name, before, (root / name).read_bytes())
                if impacts:
                    manifest = manifest or test_suites.load(root)
                    scoped.append(name)
        if path.parent not in directories:
            candidates = set((root / path.parent).rglob('*.py'))
            # Subpackages often keep tests in their parent package or its tests/ dir.
            parent = path.parent.parent
            if parent != Path('.'):
                candidates.update((root / parent).glob('*.py'))
                candidates.update((root / parent / 'tests').rglob('*.py'))
            directories[path.parent] = [
                test for test in candidates if not build_path(test.relative_to(root).as_posix())
                and is_test(test.relative_to(root))
            ]
        references = impacts or change_impact.references(name)
        for test in directories[path.parent]:
            relative = test.relative_to(root)
            text, imported, runnable = test_contents(test)
            if not runnable:
                continue
            if imports_module(text, module, '.'.join(relative.parent.parts), imported):
                if impacts and not any(alias in {'*', '_doc'} for _, alias in imported):
                    owner = test_suites.pytest_suite(relative.as_posix(), manifest)
                    if not any(impact.includes(owner, text) for impact in impacts):
                        continue
            elif not any(impact.references.search(text) for impact in references):
                continue  # No direct import or indirect use of the changed behavior.
            selected.add(relative.as_posix())
            matched.add(name)
        if len(path.parts) >= 3 and path.parts[:2] == ('services', 'mcp') and not is_test(path):
            freshness = 'services/mcp/test_mcp_freshness.py'
            if not (root / freshness).is_file():
                raise ValueError(f'required MCP freshness test is missing: {freshness}')
            selected.add(freshness)
            matched.add(name)
    return selected, matched, scoped


def compile_targets(root: Path, build_dir: str) -> tuple[dict[str, set[Path]], dict[str, set[str]]]:
    directory = root / build_dir
    try:
        entries = json.loads((directory / 'compile_commands.json').read_text(encoding='utf-8'))
        registrations = (root / ctest_dir(build_dir) / 'CTestTestfile.cmake').read_text(encoding='utf-8')
    except OSError as exc:
        raise ValueError(f'{build_dir} needs a configured Ninja tree with compile_commands.json and CTestTestfile.cmake') from exc
    sources: dict[str, set[Path]] = {}
    for entry in entries:
        output = entry.get('output', '') or entry.get('command', '')
        match = TARGET.search(output)
        if match:
            source = Path(entry['file'])
            if not source.is_absolute():
                source = Path(entry['directory']) / source
            sources.setdefault(match.group(1), set()).add(source.resolve())
    tests: dict[str, set[str]] = {}
    for line in registrations.splitlines():
        match = REGISTRATION.match(line)
        if not match:
            continue
        for argument in shlex.split(match.group(3)):
            target = Path(argument).name
            if target.lower().endswith('.exe'):
                target = target[:-4]
            if target in sources:
                tests.setdefault(target, set()).add(match.group(2))
    return sources, tests


def include_names(path: Path) -> set[str]:
    try:
        return {Path(item).name for item in INCLUDE.findall(path.read_text(encoding='utf-8', errors='replace'))}
    except OSError:
        return set()


def associated_headers(root: Path, name: str) -> set[str]:
    source = root / name
    names = {source.name}
    if source.suffix.lower() in {'.h', '.hh', '.hpp', '.hxx'}:
        # Follow sibling re-exports (e.g. session.h exposes op_error.h).
        names.update(header.name for header in source.parent.glob('*.h*')
                     if header.suffix.lower() in {'.h', '.hh', '.hpp', '.hxx'}
                     and source.name in include_names(header))
    if source.name.endswith('_internal.h'):
        # Tests include the public API. A private header shared by split
        # implementations should select the same tests as its consumers.
        units = [p for p in source.parent.glob('*.cpp') if source.name in include_names(p)]
    elif source.suffix.lower() in {'.c', '.cc', '.cpp', '.cxx'}:
        units = [source]
    else:
        return names
    for unit in units:
        siblings = [unit.with_suffix(ext) for ext in ('.h', '.hh', '.hpp', '.hxx')]
        headers = [header for header in siblings if header.is_file()]
        if not headers:
            # Some translation units (e.g. parts/generate.cpp) expose their API
            # through a differently named header in the same package.
            headers = [unit.parent / item for item in include_names(unit)
                       if (unit.parent / item).is_file()]
        names.update(header.name for header in headers)
    return names


def native_selection(root: Path, changed: list[str], area: str) -> tuple[NativeSelection | None, set[str]]:
    files = [name for name in changed if name.startswith(area + '/')
             and Path(name).suffix.lower() in CPP_SUFFIXES
             and (area != 'host' or name.startswith(('host/src/', 'host/tests/')))]
    if not files:
        return None, set()
    build_dir = core_test_tree(root) if area == 'core' else HOST_TREE
    sources, tests = compile_targets(root, build_dir)
    selected_targets: set[str] = set()
    matched: set[str] = set()
    includes: dict[Path, set[str]] = {}
    core_tests = (root / 'core/tests').resolve()
    for name in files:
        absolute = (root / name).resolve()
        names = associated_headers(root, name)
        for target in tests:
            paths = sources[target]
            if area == 'core':
                # Only registered executables with test sources participate.
                paths = {p for p in paths if p.is_relative_to(core_tests)}
            for source in paths:
                if source not in includes:
                    includes[source] = include_names(source)
            if any(p == absolute or names & includes[p] for p in paths):
                selected_targets.add(target)
                matched.add(name)
    selected_tests = {test for target in selected_targets for test in tests[target]}
    engine_source = (root / 'services/worker/cpp_core.cpp').resolve()
    uses_engine = area == 'host' and any(engine_source in sources[target] for target in selected_targets)
    return NativeSelection(build_dir, sorted(selected_targets), sorted(selected_tests), uses_engine), matched


def core_test_tree(root: Path) -> str:
    """Core tree whose compile database selects native tests: the first configured one."""
    for build_dir in CORE_TREES:
        if (root / build_dir / 'build.ninja').is_file():
            return build_dir
    return CORE_TREES[0]  # unconfigured: compile_targets reports the missing tree


def configured(root: Path, build_dir: str) -> bool:
    return ((root / build_dir / 'build.ninja').is_file()
            and (root / ctest_dir(build_dir) / 'CTestTestfile.cmake').is_file())


def python_runtime_tree(root: Path) -> str:
    for build_dir in reversed(CORE_TREES):
        if configured(root, build_dir):
            return build_dir
    raise ValueError('Python tests need a configured core Ninja tree for libchudware and chudware-hostd')


def select(root: Path, changed: list[str], timings: dict[str, float] | None = None,
           since: str = 'HEAD') -> Selection:
    python_tests, matched, scoped = python_selection(root, changed, since)
    native: list[NativeSelection] = []
    for area in ('core', 'host'):
        item, native_matched = native_selection(root, changed, area)
        if item and item.targets:
            native.append(item)
        matched.update(native_matched)
    timings = timings or {}
    # File size is a first-run proxy; subsequent runs use measured per-file wall time.
    ordered = sorted(python_tests, key=lambda p: (timings.get(p, max(1.0, (root / p).stat().st_size / 1000)), p))
    core_changed = any(p.startswith('core/') and Path(p).suffix.lower() in CPP_SUFFIXES for p in changed)
    runtime_builds = []
    if core_changed and (ordered or any(item.uses_engine for item in native)):
        runtime_builds.extend([tree for tree in CORE_TREES if (root / tree).is_dir()] or CORE_TREES[:1])
    if ordered and not runtime_builds:
        runtime_builds.append(python_runtime_tree(root))
    check = any(p.startswith(('services/', 'host/')) for p in changed)
    unmatched = [p for p in changed if p not in matched and Path(p).suffix.lower() in CPP_SUFFIXES | {'.py'}]
    return Selection(changed, ordered, native, runtime_builds, check, unmatched, scoped=tuple(scoped))


def select_suites(root: Path, manifest: test_suites.Manifest, suites: tuple[str, ...]) -> Selection:
    tests = sorted({path for suite in suites for path in test_suites.pytest_files(manifest, suite, root)})
    # The deployment stack uses Linux file descriptors, UIDs and permissions.
    # linux-gate runs all three directories in the gateway virtual environment.
    if WINDOWS:
        linux_dirs = ('web/gateway/tests/', 'web/demo/tests/', 'web/deploy/tests/')
        portable = [path for path in tests if not path.startswith(linux_dirs)]
        if len(portable) != len(tests):
            print('Linux web deployment tests run in linux-gate (gateway, demo, deploy).')
        tests = portable
    targets = [f'tests-{suite}' for suite in suites]
    native = [
        NativeSelection(build_dir, list(targets), [])
        for build_dir in (*CORE_TREES, HOST_TREE)
        if configured(root, build_dir)
    ]
    runtime_builds = [python_runtime_tree(root)] if tests else []
    return Selection([], tests, native, runtime_builds, False, [], suites)


def load_timings(root: Path) -> dict[str, float]:
    try:
        data = json.loads((root / TIMINGS).read_text(encoding='utf-8'))
        return {str(k): float(v) for k, v in data.items() if isinstance(v, (int, float)) and v >= 0}
    except (OSError, ValueError, AttributeError, TypeError):
        return {}


def save_json(path: Path, data: object, mtime_ns: int | None = None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile('w', encoding='utf-8', dir=path.parent, delete=False) as out:
        temporary = Path(out.name)
        try:
            json.dump(data, out, sort_keys=True)
            out.write('\n')
        except BaseException:
            temporary.unlink(missing_ok=True)
            raise
    try:
        if mtime_ns is not None:
            os.utime(temporary, ns=(mtime_ns, mtime_ns))
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def running_runtime_users(root: Path, build_dir: str, proc: Path = Path('/proc')) -> list[str]:
    """Identify live application processes that could be disturbed by a relink."""
    if WINDOWS:
        # Windows refuses to overwrite a mapped image: a relink under a live app fails
        # with LNK1104 instead of swapping the engine beneath it.
        return []
    tree = (root / build_dir).resolve()
    try:
        processes = list(proc.iterdir())
    except OSError as exc:
        return [f'cannot inspect {proc}: {exc}']
    users = []
    for process in processes:
        if not process.name.isdecimal():
            continue
        try:
            executable = os.readlink(process / 'exe').removesuffix(' (deleted)')
        except OSError:
            executable = ''
        try:
            comm = (process / 'comm').read_text(encoding='utf-8', errors='replace').strip()
        except OSError:
            comm = ''
        name = Path(executable).name if executable else comm
        application_names = {'chudware', 'chudware-hostd', 'chudware-shape-build-worker', 'chudware-shape-'}
        if name not in application_names and comm not in application_names:
            continue
        label = f'{name or comm} pid {process.name}'
        if not executable:
            users.append(f'{label}: cannot inspect executable')
            continue
        if Path(executable).resolve().is_relative_to(tree):
            users.append(f'{label}: executable in {build_dir}')
            continue
        try:
            maps = (process / 'maps').read_text(encoding='utf-8', errors='replace')
        except FileNotFoundError:
            continue  # The process exited during inspection.
        except OSError:
            users.append(f'{label}: cannot inspect mapped libraries')
            continue
        for line in maps.splitlines():
            fields = line.split(maxsplit=5)
            if len(fields) != 6:
                continue
            mapped = fields[5].removesuffix(' (deleted)')
            if not mapped.startswith('/'):
                continue
            library = Path(mapped)
            if (library.name == 'libchudware.so' or library.name.startswith('libchudware.so.')) \
                    and library.resolve().is_relative_to(tree):
                users.append(f'{label}: libchudware mapped from {build_dir}')
                break
    return sorted(users)


def has_xdist() -> bool:
    return importlib.util.find_spec('xdist') is not None


def ninja_environment(env: dict[str, str]) -> dict[str, str]:
    # A fresh test HOME/XDG_CACHE_HOME would otherwise throw away the default
    # compiler cache on every run. Query ccache with the caller's environment
    # and expose its directory only to the build, never to sandboxed tests.
    if 'CCACHE_DIR' in env:
        return env
    try:
        cache = subprocess.check_output(['ccache', '--get-config', 'cache_dir'],
                                        stderr=subprocess.DEVNULL, text=True).strip()
    except (OSError, subprocess.CalledProcessError):
        return env
    return {**env, 'CCACHE_DIR': cache} if cache else env


def available_cpus() -> int:
    return len(os.sched_getaffinity(0)) if hasattr(os, 'sched_getaffinity') else os.cpu_count() or 1


def parallel_jobs() -> int:
    """Job count for parallel test workers: CTEST_PARALLEL_LEVEL (testbox sets it), else nproc."""
    try:
        jobs = int(os.environ.get('CTEST_PARALLEL_LEVEL', ''))
    except ValueError:
        jobs = 0
    return jobs if jobs >= 1 else available_cpus()


def worker_solver_threads() -> int:
    """Threads for the solvers inside each pytest worker: its share of the CPUs, 4 at most.

    One worker per CPU leaves one thread each. A runner limited to fewer workers (by
    memory, as on Windows) would otherwise idle most of its CPUs while a single large
    solve holds up the whole suite.
    """
    return max(1, min(4, available_cpus() // parallel_jobs()))


def pytest_command(files: list[str], fail_fast: bool = False) -> list[str]:
    """One pytest process for `files`, spread over xdist workers when the runner has xdist.

    `--dist loadfile` keeps each file on a single worker, so a file's module-scoped
    state is never split, except in the few slow files conftest.py hands out test by
    test. Workers never exceed the file count (an idle worker only pays collection),
    and a lone file runs in-process.
    """
    command = [sys.executable, '-X', 'utf8', '-m', 'pytest', '-q', '-rfEs']
    workers = min(parallel_jobs(), len(files))
    if workers > 1 and has_xdist():
        command += ['-n', str(workers), '--dist', 'loadfile']
    if fail_fast:
        command.append('-x')
    return [*command, *files]


def commands(selection: Selection) -> list[tuple[str, list[str], str | None]]:
    result: list[tuple[str, list[str], str | None]] = []
    if selection.check:
        result.append(('check.py', [sys.executable, 'scripts/check.py'], None))
    native_by_dir = {item.build_dir: item for item in selection.native}
    for build_dir in (*CORE_TREES, HOST_TREE):
        native = native_by_dir.get(build_dir)
        targets = list(native.targets) if native else []
        if build_dir in selection.runtime_builds:
            targets.extend(t for t in RUNTIME_TARGETS if t not in targets)
        if not targets:
            continue
        area = 'host' if build_dir.startswith('host/') else 'core'
        # "Slim" only distinguishes core/build-linux from a developer's OCCT tree; a
        # slot with that tree alone is the full engine.
        slim = build_dir == 'core/build-linux' and any(
            other.startswith('core/') and other != build_dir
            for other in (*native_by_dir, *selection.runtime_builds))
        label = 'core slim build' if slim else f'{area} build'
        build = ['ninja', '-C', build_dir]
        if selection.suites and build_dir == 'build/windows-occt':
            # Report independent compile failures together, as in the full Windows gate.
            build.extend(['-k', '0'])
        if os.environ.get('CMAKE_BUILD_PARALLEL_LEVEL'):
            build.extend(['-j', os.environ['CMAKE_BUILD_PARALLEL_LEVEL']])
        result.append((label, [*build, *targets], None))
        if native and selection.suites:
            pattern = '^(' + '|'.join(re.escape(name) for name in selection.suites) + ')$'
            result.append((f'{area} ctest', ['ctest', '--test-dir', ctest_dir(build_dir),
                                             '-L', pattern, '--output-on-failure'], None))
        elif native and native.tests:
            pattern = '^(' + '|'.join(re.escape(name) for name in native.tests) + ')$'
            result.append((f'{area} ctest', ['ctest', '--test-dir', ctest_dir(build_dir),
                                             '--output-on-failure', '--no-tests=error', '-R', pattern], None))
    # Preserve the full gate's process boundaries. An unregistered local test
    # can still run in isolation, and serial changes keep per-file timings.
    units: dict[str, list[str]] = {}
    grouped = selection.suites or (len(selection.python_tests) > 1 and parallel_jobs() > 1 and has_xdist())
    for path in selection.python_tests:
        try:
            unit = test_suites.gate_unit(path) if grouped else path
        except ValueError:
            if selection.suites:
                raise
            unit = path
        units.setdefault(unit, []).append(path)
    for unit, files in units.items():
        label = files[0] if not selection.suites and len(files) == 1 else unit
        result.append((f'pytest {label}', pytest_command(files, fail_fast=not selection.suites), label))
    return result


@functools.lru_cache(maxsize=1)
def windows_process():
    """services/windows_process.py, loaded by path: scripts/ is not a services importer."""
    spec = importlib.util.spec_from_file_location(
        '_chudware_windows_process', ROOT / 'services' / 'windows_process.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def process_start(pid: int) -> str | None:
    if WINDOWS:
        windows_start = windows_process().process_start
        try:
            start = windows_start(pid)
        except OSError:
            return None
        return None if start is None else str(start)
    try:
        # Everything after the parenthesized comm starts with field 3 (state);
        # field 22 is the kernel's process start time, used to guard PID reuse.
        return Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()[19]
    except (OSError, IndexError):
        return None


def descendants(pid: int) -> dict[int, str]:
    if WINDOWS:
        process_tree = windows_process().process_tree
        # A process that ends during the walk fails it; look again rather than leave children running.
        for _ in range(5):
            try:
                tree = process_tree(pid, 65536)
                break
            except (OSError, RuntimeError):
                time.sleep(0.02)
        else:
            return {}
        return {child: str(start) for child, (_parent, start) in tree.items() if child != pid}
    found: dict[int, str] = {}
    todo = [pid]
    while todo:
        parent = todo.pop()
        for children in Path(f'/proc/{parent}/task').glob('*/children'):
            try:
                ids = children.read_text().split()
            except OSError:
                continue
            for value in ids:
                child = int(value)
                if child in found:
                    continue
                start = process_start(child)
                if start is not None:
                    found[child] = start
                    todo.append(child)
    return found


def run_command(command: list[str], root: Path, environment: dict[str, str], timeout: float | None,
                allow_no_tests: bool = False) -> tuple[str, float, str]:
    start = time.monotonic()
    with tempfile.TemporaryFile(mode='w+t', encoding='utf-8', errors='replace') as output:
        try:
            spawn = ({'creationflags': subprocess.CREATE_NEW_PROCESS_GROUP} if WINDOWS
                     else {'start_new_session': True})
            process = subprocess.Popen(command, cwd=root, env=environment, stdout=output,
                                       stderr=subprocess.STDOUT, **spawn)
        except OSError as exc:
            return 'FAIL', time.monotonic() - start, str(exc)
        try:
            code = process.wait(timeout=None if timeout is None else max(0.001, timeout))
            result = 'PASS' if code == 0 else 'NO TESTS' if code == 5 and allow_no_tests else f'FAIL ({code})'
        except subprocess.TimeoutExpired:
            owned_children = descendants(process.pid)
            if WINDOWS:
                # No process groups and no SIGINT delivery into a child's console group:
                # terminate the root, then the descendants observed before it died.
                process.kill()
                process.wait()
                owned_children.update(descendants(process.pid))  # started since the first look
                for pid, child_start in owned_children.items():
                    if process_start(pid) == child_start:
                        try:
                            os.kill(pid, signal.SIGTERM)  # TerminateProcess
                        except OSError:
                            pass
                output.seek(0)
                return 'BUDGET', time.monotonic() - start, output.read()
            # SIGINT lets pytest run fixture teardown (including its private daemon).
            try:
                os.killpg(process.pid, signal.SIGINT)
            except ProcessLookupError:
                pass
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                owned_children.update(descendants(process.pid))
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                process.wait()
            # Private test daemons use their own sessions, so a process-group
            # signal alone cannot stop them. Only signal descendants observed
            # before teardown and only if their kernel start time still matches.
            for pid, child_start in owned_children.items():
                if process_start(pid) == child_start:
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
            result = 'BUDGET'
        # Only failures are printed. Avoid decoding a successful build's entire log.
        if result in {'PASS', 'NO TESTS'}:
            return result, time.monotonic() - start, ''
        output.seek(0)
        return result, time.monotonic() - start, output.read()


def print_plan(selection: Selection, stages: list[tuple[str, list[str], str | None]],
               manifest: test_suites.Manifest) -> None:
    if selection.suites:
        print('Selected suites: ' + ', '.join(selection.suites))
    else:
        print('Changed files:')
        for name in selection.changed:
            print(f'  {name}')
        if not selection.changed:
            print('  (none)')
        if selection.scoped:
            print('Matched only recovery hints or view helpers: ' + ', '.join(selection.scoped))
        print('Selected test suites:')
        found = False
        for item in selection.native:
            tree = 'host' if item.build_dir.startswith('host/') else 'core'
            owners = {test: suite for suite, tests in manifest.native[tree].items() for test in tests}
            for test in item.tests:
                print(f'  {tree}/{test}: {owners.get(test, "(not in manifest)")}')
                found = True
        for path in selection.python_tests:
            owner = test_suites.pytest_suite(path, manifest)
            print(f'  {path}: {owner or "(not in manifest)"}')
            found = True
        if not found:
            print('  (none)')
    print('Selected commands:')
    for _, command, _ in stages:
        print('  ' + shlex.join(command))
    if not stages:
        print('  (none)')
    if selection.unmatched:
        print('No directly matched test (full gate still required):')
        for name in selection.unmatched:
            print(f'  {name}')


def list_suites(root: Path, manifest: test_suites.Manifest) -> None:
    counts = {suite: 0 for suite in manifest.suites}
    for path in test_suites.test_files(root):
        suite = test_suites.pytest_suite(path, manifest)
        if suite is not None:
            counts[suite] += 1
    for suite, description in manifest.suites.items():
        core = len(manifest.native['core'].get(suite, []))
        host = len(manifest.native['host'].get(suite, []))
        print(f'{suite}: {description} (core {core} tests, host {host} tests, pytest {counts[suite]} files)')


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--since', metavar='GIT-REF')
    group.add_argument('--files', nargs='+', metavar='FILE')
    group.add_argument('--suite', action='append', metavar='NAME',
                       help='run named suites (repeatable or comma-separated); never cut short')
    parser.add_argument('--python-only', action='store_true',
                        help='with --suite, build the runtime and run only the selected Python tests')
    parser.add_argument('--list-suites', action='store_true', help='list suite descriptions and test counts')
    parser.add_argument('--budget', type=float, default=300, metavar='SECONDS',
                        help='change-selection time budget; with --suite, the per-suite warm target '
                             'that triggers a split warning')
    parser.add_argument('--dry-run', action='store_true')
    args = parser.parse_args(argv)
    if args.python_only and (not args.suite or args.list_suites):
        parser.error('--python-only requires --suite')
    if not (args.suite or args.list_suites) and not 0 < args.budget < float('inf'):
        parser.error('--budget must be a positive finite number of seconds')
    started_ns = time.time_ns()
    started = time.monotonic()
    try:
        manifest = test_suites.load(ROOT)
        names = [name.strip() for value in args.suite or [] for name in value.split(',')]
        unknown = [name for name in names if name not in manifest.suites]
        if unknown:
            parser.error('unknown suite(s): ' + ', '.join(name or '(empty)' for name in unknown)
                         + '; choose from: ' + ', '.join(manifest.suites))
        suites = tuple(dict.fromkeys(names))
        if args.list_suites:
            list_suites(ROOT, manifest)
            return 0
        if suites:
            selection = select_suites(ROOT, manifest, suites)
            if args.python_only:
                if not selection.python_tests:
                    parser.error('no Python tests in the selected suites')
                # The Windows native job already runs every CTest. Keep the
                # engine, daemon and shape worker for the Python job.
                selection.native.clear()
            timings: dict[str, float] = {}
        else:
            changed = changed_files(ROOT, args.since, args.files, started_ns)
            # A scoped green run must not hide other still-dirty files from the next default run.
            pending = default_files(ROOT, started_ns) - set(changed) if args.files is not None or args.since else set()
            timings = load_timings(ROOT)
            selection = select(ROOT, changed, timings, args.since or 'HEAD')
        stages = commands(selection)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        print(f'test_lite: {exc}', file=sys.stderr)
        if isinstance(exc, subprocess.CalledProcessError) and exc.stderr:
            print(os.fsdecode(exc.stderr).strip(), file=sys.stderr)
        return 2
    print_plan(selection, stages, manifest)
    if args.dry_run:
        return 0
    records: list[tuple[str, str, float, str]] = []
    failed = False
    incomplete = False
    blocked: list[str] = []
    skipped_builds: set[str] = set()
    host_needs_runtime = bool(selection.suites) or any(item.uses_engine for item in selection.native)
    with tempfile.TemporaryDirectory(prefix='chudware-test-lite-') as sandbox:
        env = os.environ.copy()
        env.pop('CHUDWARE_HOSTD_SOCKET', None)
        env.pop('CHUDWARE_HOSTD_PIPE', None)
        env['CHUDWARE_INSTANCE_KEY'] = f'test-lite-{os.getpid()}-{time.time_ns()}'
        if selection.runtime_builds:
            # Keep test clients on the just-built pair without staging over the
            # user's running host or the dist daemon watched by that host.
            runtime = ROOT / selection.runtime_builds[0] / 'bin'
            if not env.get('CHUDWARE_LIBCHUDWARE'):
                env['CHUDWARE_LIBCHUDWARE'] = str(
                    runtime / ('libchudware.dll' if WINDOWS else 'libchudware.so'))
            if not env.get('CHUDWARE_HOSTD_BIN'):
                env['CHUDWARE_HOSTD_BIN'] = str(
                    runtime / ('chudware-hostd.exe' if WINDOWS else 'chudware-hostd'))
        for key, directory in {'HOME': 'home', 'USERPROFILE': 'home', 'APPDATA': 'data',
                               'XDG_DATA_HOME': 'data', 'XDG_CONFIG_HOME': 'config',
                               'XDG_CACHE_HOME': 'cache', 'XDG_RUNTIME_DIR': 'run',
                               'CHUDWARE_CACHE_ROOT': 'agent-cache', 'CHUDWARE_SUBAGENTS_DIR': 'subagents',
                               'CHUDWARE_ECAD_LIB_DIR': 'ecad', 'CHUDWARE_HANDOFF_DIR': 'handoff',
                               'CHUDWARE_BOX_MIRROR_DIR': 'box-mirror', 'CHUDWARE_REVENG_DIR': 'reveng',
                               'CHUDWARE_MFG_STATE_DIR': 'manufacturing'}.items():
            value = Path(sandbox) / directory
            value.mkdir(exist_ok=True)
            env[key] = str(value)
        # Standalone CTest otherwise runs serially. Allow one process per
        # four CPUs for the threaded native tests. Testbox sets its own limit.
        env.setdefault('CTEST_PARALLEL_LEVEL', str(max(1, parallel_jobs() // 4)))
        env.setdefault('OPENBLAS_NUM_THREADS', '1')
        env.setdefault('MKL_NUM_THREADS', '1')
        # xdist already schedules a process per job. Letting each embedded
        # solver claim the machine again stalls the other workers.
        worker_env = env.copy()
        solver_threads = str(worker_solver_threads())
        worker_env.setdefault('CHUDWARE_SIM_THREADS', solver_threads)
        worker_env.setdefault('OMP_NUM_THREADS', solver_threads)
        env.setdefault('OMP_NUM_THREADS', '4')
        build_env = ninja_environment(env) if any(cmd[0] == 'ninja' for _, cmd, _ in stages) else env
        for label, command, test in stages:
            remaining = None if selection.suites else args.budget - (time.monotonic() - started)
            reason = ''
            if failed or (remaining is not None and remaining <= 0):
                reason = 'earlier failure' if failed else 'budget exhausted'
                failed = True
            elif len(command) >= 3 and command[:2] == ['ninja', '-C'] and command[2] in CORE_TREES:
                build_dir = command[2]
                if blocked:
                    reason = f'runtime rebuild already blocked: {blocked[0]}'
                else:
                    users = running_runtime_users(ROOT, build_dir)
                    if users:
                        reason = '; '.join(users)
                        blocked.append(build_dir)
                        print(f'WARNING: skipping {build_dir} build: {reason}', flush=True)
                if reason:
                    skipped_builds.add(build_dir)
            elif label == 'core ctest' and any(command[2] == ctest_dir(b) for b in skipped_builds):
                reason = 'core build was skipped'
            elif blocked and (test is not None or (label == 'host ctest' and host_needs_runtime)):
                reason = f'runtime rebuild skipped: {blocked[0]}'
            if reason:
                records.append((label, 'SKIPPED', 0.0, reason))
                incomplete = True
                continue
            print(f'Running {label}...', flush=True)
            command_env = build_env if command[0] == 'ninja' else env
            if test is not None and '-n' in command:
                command_env = worker_env
            result, elapsed, output = run_command(command, ROOT, command_env, remaining, test is not None)
            records.append((label, result, elapsed, ''))
            if result not in {'PASS', 'NO TESTS'}:
                if selection.suites and command[0] != 'ninja':
                    incomplete = True  # a named suite run still reports the suites after this one
                else:
                    failed = True
                print(f'--- {label}: {result} ---\n{output}', flush=True)
            elif not selection.suites and test in selection.python_tests and result == 'PASS':
                # A batch wall time is not a measurement of any single file.
                timings[test] = elapsed
            if test is not None and result == 'PASS':
                for line in output.splitlines():
                    if line.startswith('SKIPPED [') or re.search(r'\b\d+ (passed|skipped)\b.* in \d', line):
                        print(f'  {line}', flush=True)
    print('\nSuite                                      Result       Seconds')
    for label, result, elapsed, reason in records:
        print(f'{label:<42} {result:<12} {elapsed:7.2f}' + (f'  {reason}' if reason else ''))
    budget = 'unbudgeted suite run' if selection.suites else f'budget {args.budget:g}s'
    total = time.monotonic() - started
    print(f'Total: {total:.2f}s ({budget})')
    if selection.suites and total > args.budget * len(selection.suites):
        # Warm suite runs target --budget seconds each; a cold build legitimately exceeds it.
        print(f'test_lite: WARNING suite run took {total:.0f}s, over the {args.budget:g}s-per-suite '
              'warm target; if the build was warm, split the slow suite in scripts/test_suites.json.')
    if failed or incomplete:
        print('Incomplete or failed; stamp not updated.')
        return 1
    if selection.suites:
        # Explicit suites do not cover all changed files; preserve the change-selection stamp.
        return 0
    try:
        if timings:
            save_json(ROOT / TIMINGS, timings)
        # Mark the scan start, not the finish: edits made during the run stay eligible.
        save_json(ROOT / STAMP, {'pending': sorted(pending)}, started_ns)
    except OSError as exc:
        print(f'test_lite: could not save state: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
