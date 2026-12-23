#!/usr/bin/env python3
"""The hash locks of the Python packages a Windows or Linux release ships and is built with.

    python packaging/python_lock.py update [--upgrade]
        Write both lock files again after a change to the requirements. Needs uv, and asks
        PyPI. Versions already locked stay unless a requirement or --upgrade moves them.
    python packaging/python_lock.py check
        Fail when the requirements changed and the locks did not (part of scripts/check.py).
    python packaging/python_lock.py install [--python PY] [--tools] [--wheelhouse DIR]
        Install the shipped packages (and with --tools the build's own) into PY.

requirements-runtime.lock   what ships: requirements.txt and requirements-sidecar.txt
requirements-tools.lock     what only the release build runs: requirements-release.txt

Every package in them, direct or not, has one version and the SHA-256 of each file PyPI
publishes for it. pip refuses any other file, so a release cannot pick up a package that was
changed or added after the lock was reviewed. The macOS job installs without the locks.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
PYTHON_VERSION = "3.14"
RUNTIME = REPO / "packaging" / "requirements-runtime.lock"
TOOLS = REPO / "packaging" / "requirements-tools.lock"
INPUTS = {
    RUNTIME: (REPO / "requirements.txt", REPO / "packaging" / "requirements-sidecar.txt"),
    TOOLS: (REPO / "packaging" / "requirements-release.txt",),
}


def declared(lock: Path) -> list[str]:
    """The requirements *lock* answers, without comments and without included files."""
    lines = []
    for path in INPUTS[lock]:
        for line in path.read_text(encoding="utf-8").splitlines():
            line = re.sub(r"(^|\s)#.*", "", line).strip()
            if line and not line.startswith("-r "):
                lines.append(line)
    return lines


def source_requirements() -> list[str]:
    """Requirements that name a source archive and its SHA-256 instead of an index package."""
    return [line for line in declared(RUNTIME) if " @ " in line]


def digest(lock: Path) -> str:
    return hashlib.sha256("\n".join(declared(lock)).encode()).hexdigest()


def update(lock: Path, upgrade: bool) -> None:
    with tempfile.TemporaryDirectory() as scratch:
        work = Path(scratch)
        (work / "in.txt").write_text(
            "\n".join(line for line in declared(lock) if " @ " not in line) + "\n", encoding="utf-8")
        if lock.is_file():
            (work / "out.txt").write_bytes(lock.read_bytes())
        argv = ["uv", "pip", "compile", "--no-config", "--universal", "--generate-hashes",
                "--python-version", PYTHON_VERSION, "--no-header", "--no-annotate", "--quiet",
                "--output-file", "out.txt", "in.txt"]
        # Both locks go into one environment on the build machine, so they must agree.
        (work / "other.txt").write_text(
            "\n".join(declared(TOOLS)) if lock == RUNTIME else RUNTIME.read_text(encoding="utf-8"),
            encoding="utf-8")
        argv += ["--constraints", "other.txt"]
        if upgrade:
            argv.append("--upgrade")
        subprocess.run(argv, cwd=work, check=True)
        body = (work / "out.txt").read_text(encoding="utf-8")
    names = " and ".join(path.relative_to(REPO).as_posix() for path in INPUTS[lock])
    lock.write_text(
        f"# Generated from {names} by `python packaging/python_lock.py update`.\n"
        f"# requirements sha256: {digest(lock)}\n{body}", encoding="utf-8", newline="\n")
    print(lock.relative_to(REPO).as_posix())


def stale() -> list[str]:
    return [lock.relative_to(REPO).as_posix() for lock in INPUTS
            if not lock.is_file()
            or f"# requirements sha256: {digest(lock)}\n" not in lock.read_text(encoding="utf-8")]


def install(python: Path | str, *, tools: bool = False, wheelhouse: Path | None = None,
            options: tuple[str, ...] = ()) -> None:
    """Install the locked packages with *python*'s own pip."""
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("PYTHON", "PIP_")) and k not in {"VIRTUAL_ENV", "__PYVENV_LAUNCHER__"}}
    pip = [str(python), "-I", "-m", "pip", "install", "--disable-pip-version-check",
           "--require-hashes", *options]
    if wheelhouse is not None:
        pip += ["--no-index", "--find-links", str(wheelhouse)]
    locks = [RUNTIME, TOOLS] if tools else [RUNTIME]
    # Wheels only: building a source archive would run code whose own build requirements pip
    # fetches without checking a hash.
    subprocess.run([*pip, "--only-binary", ":all:", *(f"--requirement={lock}" for lock in locks)],
                   check=True, env=env)
    # The pinned source archives are built by the setuptools that was just installed.
    with tempfile.TemporaryDirectory() as scratch:
        listed = Path(scratch, "source.txt")
        listed.write_text("\n".join(source_requirements()) + "\n", encoding="utf-8")
        subprocess.run([*pip, "--no-deps", "--no-build-isolation", f"--requirement={listed}"],
                       check=True, env=env)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    updater = commands.add_parser("update")
    updater.add_argument("--upgrade", action="store_true")
    commands.add_parser("check")
    installer = commands.add_parser("install")
    installer.add_argument("--python", default=sys.executable)
    installer.add_argument("--tools", action="store_true")
    installer.add_argument("--wheelhouse", type=Path)
    args = parser.parse_args(argv)
    if args.command == "update":
        for lock in (RUNTIME, TOOLS):
            update(lock, args.upgrade)
    elif args.command == "check":
        if out_of_date := stale():
            print(f"{', '.join(out_of_date)} out of date: the requirements changed. "
                  "Run `python packaging/python_lock.py update` (needs uv) and commit the result.")
            return 1
        print("The Python package locks match the requirements.")
    else:
        install(args.python, tools=args.tools, wheelhouse=args.wheelhouse, options=("--no-compile",))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
