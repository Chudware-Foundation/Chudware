"""Move a staged runtime's bytecode into its code.bin (packaging/launcher/chudware_code.py).

    <runtime>/python -I packaging/bundle_python_code.py <runtime>

stage_python_runtime.py runs it with the bundled interpreter, after everything is compiled.
"""
from __future__ import annotations

import os
import subprocess
import sys
from importlib.machinery import EXTENSION_SUFFIXES
from importlib.util import cache_from_source
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "launcher"))
import chudware_code  # noqa: E402

_PYC_HEADER = 16


def early_modules() -> set[Path]:
    """Source files the interpreter imports before a .pth line can run, and what the importer
    itself needs. Their .pyc files stay: code.bin is not open yet."""
    listed = subprocess.run(
        [sys.executable, "-I", "-S", "-c",
         "import sys; sys.path.insert(0, sys.argv[1])\n"
         "import chudware_code, mmap, site\n"
         "print('\\n'.join(filter(None, (getattr(m, '__file__', None) for m in list(sys.modules.values())))))",
         str(HERE / "launcher")], check=True, capture_output=True, text=True, encoding="utf-8").stdout
    # Which codec starts depends on the user's language, so all of them count.
    encodings = Path(os.__file__).parent / "encodings"
    return {Path(line).resolve() for line in listed.splitlines()} | {
        path.resolve() for path in encodings.glob("*.py")}


def modules(runtime: Path, library: Path):
    """(folder, module, is package, file name, .pyc) of everything importable, in the order
    the import system would pick them: a package, then an extension module, then a file."""
    app = runtime / "app"
    rows = {}
    # Chudware's own modules change in every release and come last, so an update that Windows
    # downloads as changed blocks leaves the part before them alone.
    for order, root in enumerate((library, app)):
        for path in root.rglob("*.pyc" if root == app else "*.py"):
            pyc = path if root == app else Path(cache_from_source(path))
            if "__pycache__" in path.relative_to(root).parts or not pyc.is_file():
                continue
            folder, module, package, name = path.parent, path.stem, False, path.name
            if module == "__init__":
                folder, module, package, name = folder.parent, folder.name, True, f"{folder.name}/{name}"
            elif any((folder / (module + suffix)).is_file() for suffix in EXTENSION_SUFFIXES):
                continue
            if "." in module or (path.stem == "__init__" and path.parent == root):
                continue
            key = (order, folder.relative_to(runtime).as_posix(), module)
            if key not in rows or package:
                rows[key] = (package, name, pyc)
    for (_, folder, module), (package, name, pyc) in sorted(rows.items(), key=lambda row: row[0]):
        yield folder, module, package, name, pyc


def bundle(runtime: Path, library: Path, early: set[Path]) -> int:
    """Write code.bin and remove the .pyc files it replaces, except those of *early*."""
    found = list(modules(runtime, library))
    chudware_code.write(str(runtime), (
        (folder, module, package, name, pyc.read_bytes()[_PYC_HEADER:])
        for folder, module, package, name, pyc in found))
    for folder, _module, _package, name, pyc in found:
        if (runtime / folder / name) not in early:
            pyc.unlink()
    # An installer copies only files, so leave no empty folder that would hide a difference.
    for folder in sorted((path for path in runtime.rglob("*") if path.is_dir()), reverse=True):
        if not any(folder.iterdir()):
            folder.rmdir()
    return len(found)


if __name__ == "__main__":
    staged = Path(sys.argv[1]).resolve()
    count = bundle(staged, Path(os.__file__).resolve().parent, early_modules())
    print(f"{count} modules in {chudware_code.NAME}")
