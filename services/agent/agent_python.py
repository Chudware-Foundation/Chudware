"""The ``python`` and ``pip`` an agent's shell finds.

Without them the shell runs whatever Python the user happens to have: usually none, or one
without numpy, and agents then spent their time building a gigabyte environment of their own.
Chudware already ships those packages, but a release has no interpreter program
(packaging/stage_python_runtime.py). So the sidecar acts as one (:func:`run`), and
:func:`bin_dir` holds the small commands that start it. What ``pip install`` adds goes into a
folder of its own and never into the installation.
"""

from __future__ import annotations

import os
import runpy
import sys
import types
from pathlib import Path

PROMPT = (
    "`python` in the shell already has numpy, scipy, matplotlib, trimesh, ezdxf, pillow, "
    "openpyxl and reportlab, so do not create an environment for them. "
    "`pip install <name>` adds a package and keeps it for later chats."
)

_PACKAGES_ENV = "CHUDWARE_AGENT_PACKAGES"


def _write(path: Path, text: str) -> None:
    """Write *path* unless it already says this: another chat may be running it."""
    data = text.encode("utf-8")
    try:
        if path.read_bytes() == data:
            return
    except OSError:
        pass
    temporary = path.with_name(f".{path.name}.{os.getpid()}")
    temporary.write_bytes(data)
    temporary.chmod(0o755)
    os.replace(temporary, path)


def bin_dir(root: Path) -> Path:
    """The folder to put first on the agent's PATH; *root* is the app's data folder."""
    from services.packaged import packaged
    from services.reentry import module_argv

    command = module_argv("python") if packaged() else [sys.executable, str(Path(__file__).resolve())]
    folder = root / "agent-python" / "bin"
    folder.mkdir(parents=True, exist_ok=True)
    quoted = " ".join(f'"{part}"' for part in command)
    for name, first in (("python", ""), ("python3", ""), ("pip", " -m pip"), ("pip3", " -m pip")):
        shell = quoted.replace("\\", "/") if os.name == "nt" else quoted
        _write(folder / name, f'#!/bin/sh\nexec {shell}{first} "$@"\n')
        if os.name == "nt":
            _write(folder / f"{name}.cmd", f"@{quoted}{first} %*\r\n")
    return folder


def environment(root: Path, path: str) -> dict[str, str]:
    """What an agent process needs in its environment for these commands; *path* is its PATH."""
    packages = root / "agent-python" / f"packages-{sys.version_info[0]}.{sys.version_info[1]}"
    return {"PATH": os.pathsep.join(filter(None, (str(bin_dir(root)), path))),
            _PACKAGES_ENV: str(packages)}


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
    del sys.path[0]
    raise SystemExit(run(sys.argv[1:]))
