#!/usr/bin/env python3
"""Stage the Python runtime the Linux and Windows release sidecars embed.

    stage_python_runtime.py --platform linux-x86_64|windows-x86_64 --runtime DIR
        --launcher FILE --protected-assets FILE [--archive FILE] [--download-dir DIR]
        [--wheelhouse DIR] [--version X.Y.Z]

1. Unpacks the CPython archive pinned in packaging/python-runtime.lock.json
   (python-build-standalone's stripped install_only build) into --runtime, after checking
   its SHA-256. --archive names an already downloaded copy; otherwise it is downloaded
   into --download-dir.
2. Installs requirements.txt and packaging/requirements-sidecar.txt into it with its own
   pip, from PyPI or, with --wheelhouse, only from that folder.
3. Adds Chudware's own Python as sourceless bytecode in <runtime>/app (no .py file), the
   data files it opens at run time (packaging/sidecar_data.py), and a .pth file that puts
   <runtime>/app on sys.path.
4. Precompiles everything else with unchecked-hash bytecode, which is valid wherever the
   installer puts the files and whatever their timestamps; the launcher never writes
   bytecode into the installation. Test suites, IDLE, Tk, packages no sidecar uses and the interpreter program go.
5. Moves all that bytecode into one file, <runtime>/code.bin, which
   packaging/launcher/chudware_code.py imports from: a start opens one file instead of more
   than a thousand, and the packages hold a third fewer files.
6. Builds packaging/launcher/sidecar_launcher.c against the runtime, with the generated
   prompt and role tables (--protected-assets, from embed_protected_assets.py) compiled in
   as marshalled code, and writes it to --launcher.

Nothing is compiled to C, so the whole step takes minutes. The payload checks
(services/installer/payload_manifest.py, packaging/linux/build_appimage.sh,
packaging/windows/build_sidecars.ps1) accept Python files only inside the runtime folder.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "packaging"))

from sidecar_data import data_files  # noqa: E402

LOCK = REPO / "packaging" / "python-runtime.lock.json"
IMPORTER = REPO / "packaging" / "launcher" / "chudware_code.py"
REQUIREMENTS = (REPO / "requirements.txt", REPO / "packaging" / "requirements-sidecar.txt")
# Top-level first-party packages the sidecars import.
FIRST_PARTY = ("services", "tools")
# Folders of the CPython build no sidecar uses: its own test suite, IDLE, Tk and the
# developer files the launcher build reads before they are removed.
_UNUSED_STDLIB = ("idlelib", "test", "tkinter", "turtledemo", "ensurepip")
# Extension modules left out with them: CPython's own test modules, Tk's, which carries
# Tcl/Tk and the X11 client libraries, and the Berkeley DB one behind dbm.ndbm, whose
# Sleepycat licence would oblige every release to offer the Berkeley DB source. dbm.open
# uses dbm.sqlite3 by default.
_UNUSED_EXTENSIONS = ("_tkinter", "_dbm", "_test*", "_ctypes_test", "xx*", "_xx*")
# Test suites inside installed packages. Packages named "testing" (numpy.testing) are
# imported at run time and stay.
_TEST_DIRS = {"tests", "test"}
# The source of python-docx's default.docx, never read at run time. Its
# [Content_Types].xml is the one name an MSIX (an OPC package) keeps for itself.
_UNUSED_PACKAGE_DATA = ("docx/templates/default-docx-template",)
# Python 2 modules that installed packages still carry, as a pattern over their paths:
# olefile's legacy olefile2.py, which nothing imports.
_PYTHON2_MODULES = r"[\\/]olefile[\\/]olefile2\.py$"


# Installed packages no sidecar uses, with their metadata. IPython (which build123d imports)
# loads jedi, and jedi parso, only to complete code typed at its prompt; it looks for jedi first.
_UNUSED_PACKAGES = ("jedi", "parso")


def log(text: str) -> None:
    print(f"==> {text}", flush=True)


def run(argv: list[str], **kwargs) -> None:
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("PYTHON", "PIP_")) and k not in {"VIRTUAL_ENV", "__PYVENV_LAUNCHER__"}}
    subprocess.run(argv, check=True, env=env, **kwargs)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def fetch_archive(platform: str, archive: Path | None, download_dir: Path) -> Path:
    entry = json.loads(LOCK.read_text(encoding="utf-8"))["archives"][platform]
    if archive is None:
        download_dir.mkdir(parents=True, exist_ok=True)
        archive = download_dir / entry["url"].rsplit("/", 1)[1].replace("%2B", "+")
        if not archive.is_file() or sha256(archive) != entry["sha256"]:
            log(f"downloading {entry['url']}")
            partial = archive.with_suffix(".partial")
            with urllib.request.urlopen(entry["url"], timeout=120) as response, partial.open("wb") as out:
                shutil.copyfileobj(response, out, 1 << 20)
            partial.replace(archive)
    actual = sha256(archive)
    if actual != entry["sha256"]:
        raise SystemExit(f"error: {archive} has SHA-256 {actual}, the lock pins {entry['sha256']}")
    return archive


def unpack(archive: Path, runtime: Path) -> None:
    if runtime.exists():
        shutil.rmtree(runtime)
    with tempfile.TemporaryDirectory(dir=runtime.parent) as scratch, tarfile.open(archive) as tar:
        tar.extractall(scratch, filter="data")
        Path(scratch, "python").rename(runtime)


def interpreter(runtime: Path) -> Path:
    return runtime / "python.exe" if os.name == "nt" else runtime / "bin" / "python3"


def stdlib(runtime: Path) -> Path:
    if os.name == "nt":
        return runtime / "Lib"
    return next((runtime / "lib").glob("python3.*"))


def site_packages(runtime: Path) -> Path:
    return stdlib(runtime) / "site-packages"


def install_packages(python: Path, wheelhouse: Path | None) -> None:
    argv = [str(python), "-I", "-m", "pip", "install", "--disable-pip-version-check",
            "--no-warn-script-location", "--no-compile", "--no-cache-dir"]
    if wheelhouse is not None:
        argv += ["--no-index", "--find-links", str(wheelhouse)]
    for requirements in REQUIREMENTS:
        argv += ["-r", str(requirements)]
    log("installing the runtime packages")
    run(argv)


def import_line() -> str:
    """The .pth line that makes the interpreter import from code.bin (chudware_code.py)."""
    return "import sys, chudware_code; chudware_code.install(sys.prefix)"


def stage_first_party(python: Path, runtime: Path) -> None:
    app = runtime / "app"
    if app.exists():
        shutil.rmtree(app)
    sources: list[str] = []
    for package in FIRST_PARTY:
        for path in sorted((REPO / package).rglob("*.py")):
            relative = path.relative_to(REPO)
            parts = relative.parts
            if (any(part in _TEST_DIRS or part == "__pycache__" for part in parts)
                    or path.name.startswith("test_") or path.name == "conftest.py"):
                continue
            sources.append(relative.as_posix())
    listing = app / ".sources"
    app.mkdir(parents=True)
    listing.write_text("\n".join(sources), encoding="utf-8")
    log(f"compiling {len(sources)} first-party modules to sourceless bytecode")
    # Run by the bundled interpreter, so the bytecode matches the one that loads it.
    run([str(python), "-I", "-c", (
        "import py_compile,sys\n"
        "from pathlib import Path\n"
        "repo, app = Path(sys.argv[1]), Path(sys.argv[2])\n"
        "for name in (app / '.sources').read_text(encoding='utf-8').splitlines():\n"
        "    py_compile.compile(str(repo / name), cfile=str((app / name).with_suffix('.pyc')),\n"
        "        dfile=name, doraise=True,\n"
        "        invalidation_mode=py_compile.PycInvalidationMode.UNCHECKED_HASH)\n"
    ), str(REPO), str(app)])
    listing.unlink()
    for name in data_files():
        target = app / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(REPO / name, target)
    (site_packages(runtime) / "chudware-app.pth").write_text(
        f"{import_line()}\n{os.path.relpath(app, site_packages(runtime)).replace(os.sep, '/')}\n",
        encoding="utf-8")
    run([str(python), "-I", "-S", "-c", (
        "import py_compile,sys\n"
        "py_compile.compile(sys.argv[1], cfile=sys.argv[2], dfile='chudware_code.py', doraise=True,\n"
        "    invalidation_mode=py_compile.PycInvalidationMode.UNCHECKED_HASH)\n"
    ), str(IMPORTER), str(site_packages(runtime) / "chudware_code.pyc")])


def strip_unused(runtime: Path) -> None:
    lib = stdlib(runtime)
    for name in _UNUSED_STDLIB:
        shutil.rmtree(lib / name, ignore_errors=True)
    for name in _UNUSED_PACKAGE_DATA:
        shutil.rmtree(site_packages(runtime) / name, ignore_errors=True)
    for name in _UNUSED_PACKAGES:
        shutil.rmtree(site_packages(runtime) / name, ignore_errors=True)
        for path in site_packages(runtime).glob(f"{name}-*.dist-info"):
            shutil.rmtree(path)
    extensions = runtime / "DLLs" if os.name == "nt" else lib / "lib-dynload"
    for name in _UNUSED_EXTENSIONS:
        for path in extensions.glob(f"{name}.*"):
            path.unlink()
    if os.name == "nt":
        # The libraries only Tk's module loaded.
        for pattern in ("tcl*.dll", "tk*.dll", "tcl9tk*.dll", "libtommath*.dll", "zlib1.dll"):
            for path in (runtime / "DLLs").glob(pattern):
                path.unlink()
    for root, dirs, _files in os.walk(lib, topdown=True):
        for name in list(dirs):
            if name in _TEST_DIRS:
                shutil.rmtree(Path(root, name))
                dirs.remove(name)
    if os.name != "nt":
        for pattern in ("tcl*", "tk*", "itcl*", "thread*", "libtcl*", "libtk*"):
            for path in (runtime / "lib").glob(pattern):
                shutil.rmtree(path) if path.is_dir() and not path.is_symlink() else path.unlink()


def remove_build_tools(runtime: Path) -> None:
    """Drop the interpreter program and developer files: the launcher is the program."""
    if os.name == "nt":
        for name in ("Scripts", "include", "libs", "tcl"):
            shutil.rmtree(runtime / name, ignore_errors=True)
        for name in ("python.exe", "pythonw.exe"):
            (runtime / name).unlink(missing_ok=True)
    else:
        for name in ("bin", "include", "share", "lib/pkgconfig"):
            shutil.rmtree(runtime / name, ignore_errors=True)
    # The payload holds no links: a link to a file becomes that file, any other goes.
    for path in sorted(runtime.rglob("*"), reverse=True):
        if path.is_symlink():
            target = path.resolve()
            path.unlink()
            if target.is_file():
                shutil.copy2(target, path)


def precompile(python: Path, runtime: Path) -> None:
    """Precompile the standard library and the installed packages.

    _PYTHON2_MODULES are skipped: they cannot be imported under this interpreter either.
    Any other file that does not compile is reported and left as it is.
    """
    log("precompiling the standard library and packages")
    run([str(python), "-I", "-c", (
        "import compileall,py_compile,re,sys\n"
        "compileall.compile_dir(sys.argv[1], quiet=1, force=True, workers=0,\n"
        "    rx=re.compile(sys.argv[2]),\n"
        "    invalidation_mode=py_compile.PycInvalidationMode.UNCHECKED_HASH)\n"
    ), str(stdlib(runtime)), _PYTHON2_MODULES])


def bundle_code(python: Path, runtime: Path) -> None:
    """Move the runtime's bytecode into code.bin, run by the bundled interpreter."""
    log("moving the bytecode into one file")
    run([str(python), "-I", str(Path(__file__).resolve().parent / "bundle_python_code.py"), str(runtime)])


def write_protected_assets_header(python: Path, source: Path, header: Path) -> None:
    run([str(python), "-I", "-c", (
        "import marshal,sys\n"
        "from pathlib import Path\n"
        "source, header = Path(sys.argv[1]), Path(sys.argv[2])\n"
        "data = marshal.dumps(compile(source.read_text(encoding='utf-8'), 'chudware_protected_assets', 'exec'))\n"
        "rows = (', '.join(str(b) for b in data[i:i + 32]) for i in range(0, len(data), 32))\n"
        "header.write_text('/* Generated by packaging/stage_python_runtime.py. */\\n'\n"
        "    'static const unsigned char kProtectedAssetsCode[] = {\\n' + ',\\n'.join(rows) + '\\n};\\n'\n"
        "    f'static const size_t kProtectedAssetsSize = {len(data)};\\n', encoding='ascii')\n"
    ), str(source), str(header)])


def python_link_inputs(runtime: Path) -> tuple[Path, Path]:
    if os.name == "nt":
        include = runtime / "include"
        library = next((runtime / "libs").glob("python3[0-9]*.lib"))
        return include, library
    include = next((runtime / "include").glob("python3.*"))
    library = next(p for p in (runtime / "lib").glob("libpython3.*.so.1.0"))
    return include, library


def build_launcher(runtime: Path, protected_assets: Path, launcher: Path, version: str,
                   python: Path) -> None:
    log("building the sidecar launcher")
    with tempfile.TemporaryDirectory() as scratch:
        work = Path(scratch)
        write_protected_assets_header(python, protected_assets, work / "chudware_protected_assets.h")
        include, library = python_link_inputs(runtime)
        configure = ["cmake", "-S", str(REPO / "packaging" / "launcher"), "-B", str(work / "build"),
                     f"-DCHUDWARE_PYTHON_INCLUDE={include}", f"-DCHUDWARE_PYTHON_LIBRARY={library}",
                     f"-DCHUDWARE_PROTECTED_ASSETS_INCLUDE={work}", f"-DCHUDWARE_VERSION={version}",
                     "-DCMAKE_BUILD_TYPE=Release"]
        if os.name == "nt":
            configure += ["-A", "x64"]
        run(configure, stdout=subprocess.DEVNULL)
        run(["cmake", "--build", str(work / "build"), "--config", "Release"], stdout=subprocess.DEVNULL)
        name = "chudware-sidecar.exe" if os.name == "nt" else "chudware-sidecar"
        built = next(p for p in (work / "build").rglob(name) if p.is_file())
        launcher.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(built, launcher)
        launcher.chmod(0o755)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--platform", required=True, choices=("linux-x86_64", "windows-x86_64"))
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--launcher", type=Path, required=True)
    parser.add_argument("--protected-assets", type=Path, required=True)
    parser.add_argument("--archive", type=Path)
    parser.add_argument("--download-dir", type=Path, default=REPO / "build" / "python-runtime")
    parser.add_argument("--wheelhouse", type=Path)
    parser.add_argument("--version", default="0.0.0")
    args = parser.parse_args(argv)
    if (args.platform == "windows-x86_64") != (os.name == "nt"):
        raise SystemExit("error: stage the runtime on the platform it is for")

    runtime = args.runtime.resolve()
    runtime.parent.mkdir(parents=True, exist_ok=True)
    unpack(fetch_archive(args.platform, args.archive, args.download_dir), runtime)
    python = interpreter(runtime)
    install_packages(python, args.wheelhouse)
    stage_first_party(python, runtime)
    build_launcher(runtime, args.protected_assets.resolve(), args.launcher.resolve(), args.version, python)
    strip_unused(runtime)
    precompile(python, runtime)
    bundle_code(python, runtime)
    remove_build_tools(runtime)
    log(f"staged the Python runtime in {runtime}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
