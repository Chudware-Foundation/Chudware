"""The release runtime's code.bin: what bundle_python_code.py writes, chudware_code.py imports."""
import compileall
import json
import py_compile
import subprocess
import sys
from importlib.machinery import EXTENSION_SUFFIXES
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bundle_python_code  # noqa: E402

LAUNCHER = Path(__file__).resolve().parent / "launcher"


@pytest.fixture
def runtime(tmp_path: Path) -> Path:
    root = tmp_path / "runtime"
    library = root / "Lib"
    files = {
        "plain.py": "VALUE = 1\ndef fail():\n    raise ValueError('here')\n",
        "early.py": "",
        "pkg/__init__.py": "from pkg.sub import VALUE\n",
        "pkg/sub.py": "VALUE = 2\n",
        "pkg.py": "raise AssertionError('the package comes first')\n",
        "pkg/data.txt": "data",
        "pkg/native.py": "PURE = True\n",
        "pkg/native" + EXTENSION_SUFFIXES[0]: "",
        "space/inner.py": "VALUE = 3\n",
    }
    for name, text in files.items():
        path = library / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    compileall.compile_dir(library, quiet=1, invalidation_mode=py_compile.PycInvalidationMode.UNCHECKED_HASH)
    source = tmp_path / "source.py"
    source.write_text("VALUE = 4\n", encoding="utf-8")
    for name in ("services/__init__.pyc", "services/deep/mod.pyc", "services/a/b/mod.pyc"):
        py_compile.compile(str(source), cfile=str(root / "app" / name), dfile=name, doraise=True)
    bundle_python_code.bundle(root, library, {library / "early.py"})
    return root


def _python(runtime: Path, code: str):
    """Run *code* with the runtime's folders on sys.path and its code.bin installed."""
    done = subprocess.run([sys.executable, "-I", "-B", "-c", (
        "import json, sys\n"
        "launcher, root = sys.argv[1:]\n"
        "sys.path.insert(0, launcher)\n"
        "import chudware_code\n"
        "installed = chudware_code.install(root)\n"
        "sys.path[:1] = [root + '/Lib', root + '/app']\n") + code, str(LAUNCHER), str(runtime)],
        capture_output=True, text=True)
    assert done.returncode == 0, done.stderr
    return json.loads(done.stdout)


def test_the_file_replaces_the_bytecode_but_not_the_sources(runtime):
    left = {path.relative_to(runtime).as_posix() for path in runtime.rglob("*.pyc")}
    # Left: what loads before code.bin does, and files the import system never picks.
    assert {Path(name).name.partition(".")[0] for name in left} == {"early", "native", "pkg"}
    assert not (runtime / "app").exists()  # nothing but bytecode was there
    assert (runtime / "Lib/plain.py").is_file() and (runtime / "Lib/pkg/data.txt").is_file()


def test_modules_come_from_the_file_with_their_usual_places(runtime):
    # Different sources beside it prove where the code comes from.
    (runtime / "Lib/plain.py").write_text("VALUE = 'source'\ndef fail():\n    raise ValueError('here')\n")
    result = _python(runtime, (
        "import plain, pkg, pkg.sub, space.inner, services, services.deep.mod, services.a.b.mod, pkgutil, traceback\n"
        "from importlib import resources\n"
        "try: plain.fail()\n"
        "except ValueError: trace = traceback.format_exc()\n"
        "print(json.dumps([installed, plain.VALUE, pkg.VALUE, space.inner.VALUE, services.deep.mod.VALUE + services.a.b.mod.VALUE,\n"
        "    pkg.__file__, list(pkg.__path__), services.__file__, plain.__file__ in trace,\n"
        "    \"raise ValueError('here')\" in trace, resources.files(pkg).joinpath('data.txt').read_text(),\n"
        "    sorted(m.name for m in pkgutil.iter_modules(pkg.__path__))]))\n"))
    package = runtime / "Lib" / "pkg"
    assert result[:5] == [True, 1, 2, 3, 8]
    assert [Path(result[5]), [Path(p) for p in result[6]], Path(result[7])] == [
        package / "__init__.py", [package], runtime / "app/services/__init__.pyc"]
    assert result[8:] == [True, True, "data", ["native", "sub"]]


def test_an_extension_module_still_comes_before_a_source_of_the_same_name(runtime):
    assert _python(runtime, (
        "import importlib.util\n"
        "print(json.dumps(importlib.util.find_spec('pkg.native').origin))")).endswith(EXTENSION_SUFFIXES[0])


@pytest.mark.parametrize("damage", ["missing", "other python", "cut short"])
def test_without_a_fitting_file_the_normal_import_stays(runtime, damage):
    file = runtime / "code.bin"
    data = file.read_bytes()
    file.unlink()
    if damage == "other python":
        file.write_bytes(data[:16] + b"\0\0\0\0" + data[20:])
    elif damage == "cut short":
        file.write_bytes(data[:10])
    assert _python(runtime, "import plain\nprint(json.dumps([installed, plain.VALUE]))") == [False, 1]
