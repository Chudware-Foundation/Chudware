"""The ``python`` and ``pip`` an agent's shell finds.

Without them the shell runs whatever Python the user happens to have: usually none, or one
without numpy, and agents then spent their time building a gigabyte environment of their own.
Chudware already ships those packages, but a release has no interpreter program
(packaging/stage_python_runtime.py). So the sidecar acts as one (:func:`run`), and
:func:`bin_dir` holds the small commands that start it. What ``pip install`` adds goes into a
folder of its own and never into the installation.
"""

from __future__ import annotations

import io
import os
import runpy
import sys
import types
import zipfile
from pathlib import Path

PROMPT = (
    "`python` in the shell already has numpy, scipy, matplotlib, trimesh, ezdxf, pillow, "
    "openpyxl and reportlab, so do not create an environment for them. "
    "`pip install <name>` adds a package and keeps it for later chats."
)

_PACKAGES_ENV = "CHUDWARE_AGENT_PACKAGES"


def _write(path: Path, data: bytes) -> None:
    """Write *path* unless it already holds *data*: another chat may be running it."""
    try:
        if path.read_bytes() == data:
            return
    except OSError:
        pass
    temporary = path.with_name(f".{path.name}.{os.getpid()}")
    temporary.write_bytes(data)
    temporary.chmod(0o755)
    try:
        os.replace(temporary, path)
    except PermissionError:  # Windows, while it runs: the next chat replaces it
        temporary.unlink()


def _windows_program(command: str, packages: Path, first: list[str]) -> bytes:
    """A program that runs *command* with *first* and its own arguments.

    pip's launcher for installed scripts: it runs the ``#!`` line that follows it on the zip
    archive after that. A .cmd file cannot replace it: it loses arguments that hold line breaks,
    and the copilot's eval tool passes a whole program that way.
    """
    from pip._vendor import distlib

    main = (f"import os, sys\nos.environ.setdefault({_PACKAGES_ENV!r}, {str(packages)!r})\n"
            "from services.agent.agent_python import run\n"
            f"raise SystemExit(run({first!r} + sys.argv[1:]))\n")
    archive = io.BytesIO()
    with zipfile.ZipFile(archive, "w") as out:
        out.writestr(zipfile.ZipInfo("__main__.py"), main)
    launcher = Path(distlib.__file__).with_name("t64.exe").read_bytes()
    return launcher + f"#!{command}\r\n".encode() + archive.getvalue()


def bin_dir(root: Path) -> Path:
    """The folder to put first on the agent's PATH; *root* is the app's data folder."""
    from services.packaged import packaged
    from services.reentry import module_argv

    argv = module_argv("python") if packaged() else [sys.executable, str(Path(__file__).resolve())]
    command = " ".join(f'"{part}"' for part in argv)
    packages = root / "agent-python" / f"packages-{sys.version_info[0]}.{sys.version_info[1]}"
    folder = root / "agent-python" / "bin"
    folder.mkdir(parents=True, exist_ok=True)
    for name, first in (("python", []), ("python3", []), ("pip", ["-m", "pip"]), ("pip3", ["-m", "pip"])):
        if os.name == "nt":
            _write(folder / f"{name}.exe", _windows_program(command, packages, first))
        else:
            _write(folder / name, (f'#!/bin/sh\nexport {_PACKAGES_ENV}="{packages}"\n'
                                   f'exec {" ".join([command, *first])} "$@"\n').encode())
    return folder


def run(arguments: list[str]) -> int:
    """Act as ``python <arguments>``: ``-c``, ``-m``, a script, or a program on stdin."""
    for stream in (sys.stdin, sys.stdout, sys.stderr):
        if stream is not None:
            stream.reconfigure(encoding="utf-8")
    packages = os.environ.get(_PACKAGES_ENV)
    if packages:
        sys.path.insert(0, packages)
    rest = list(arguments)
    while rest and rest[0].startswith("-") and rest[0] not in ("-", "-c", "-m"):
        option = rest.pop(0)
        if option in ("-V", "--version"):
            print(f"Python {sys.version.split()[0]}")
            return 0
        if option in ("-X", "-W") and rest:
            rest.pop(0)
        # The others (-u, -I, -S, -B, ...) change nothing a script here depends on.
        if option == "-u":
            sys.stdout.reconfigure(write_through=True)
    if rest[:1] == ["-m"] and len(rest) > 1:
        module = rest[1]
        if module == "venv":
            print("This Python cannot create environments. Its packages are ready to import, "
                  "and `pip install <name>` adds others.", file=sys.stderr)
            return 1
        if module == "pip" and packages:
            os.environ.setdefault("PIP_TARGET", packages)
            # Building one from source would need an interpreter program to run its build.
            os.environ.setdefault("PIP_ONLY_BINARY", ":all:")
            os.environ.setdefault("PIP_DISABLE_PIP_VERSION_CHECK", "1")
        sys.argv = rest[1:]
        sys.path.insert(0, os.getcwd())
        runpy.run_module(module, run_name="__main__", alter_sys=True)
        return 0
    if rest and rest[0] not in ("-", "-c"):
        sys.argv = rest
        sys.path.insert(0, str(Path(rest[0]).resolve().parent))
        runpy.run_path(rest[0], run_name="__main__")
        return 0
    if rest[:1] == ["-c"]:
        if len(rest) < 2:
            print("Argument expected for the -c option", file=sys.stderr)
            return 2
        source, name, sys.argv = rest[1], "<string>", ["-c", *rest[2:]]
    else:
        source, name, sys.argv = sys.stdin.read(), "<stdin>", rest or [""]
    sys.path.insert(0, "")
    main = types.ModuleType("__main__")
    main.__dict__["__builtins__"] = __builtins__
    sys.modules["__main__"] = main
    exec(compile(source, name, "exec"), main.__dict__)
    return 0


if __name__ == "__main__":
    # Run from source: this folder must not shadow the packages a script imports.
    sys.path[0] = str(Path(__file__).resolve().parents[2])
    raise SystemExit(run(sys.argv[1:]))
