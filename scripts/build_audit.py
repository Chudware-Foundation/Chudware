#!/usr/bin/env python3
"""Fail on changes that slow every build down or ship a slower release.

Releases and gates are fast only because ccache serves almost every object from the
previous build (docs/dev/fast-builds.md). One careless line undoes that for every
translation unit it reaches, and nothing fails: builds just take an hour again and
nobody knows why. Checked over tracked first-party sources:

  date-macro         __DATE__, __TIME__ or __TIMESTAMP__ in C/C++. ccache cannot
                     cache a file that expands them, and the value differs per build.
  per-build-define   a compile definition or compiler flag in CMake that carries a
                     value that changes per version, commit, date or CI run
                     (CHUDWARE_VERSION*, CHUDWARE_GIT_SHA, CHUDWARE_BUILD_DATE,
                     string(TIMESTAMP), GITHUB_RUN_*...). It lands on every command
                     line of the target, so every object misses. Per-build values
                     belong only in the generated version headers, which a few
                     small sources include (scripts/test_build_id_sources.py).

and over the release build itself:

  release-flags      every shipped Linux and Windows release build is configured as
                     CMAKE_BUILD_TYPE=Release with CHUDWARE_LTO=ON and
                     CHUDWARE_DEVELOPER_BUILD=OFF (release.yml and the presets it
                     uses). Build-time savings must never come from the app's own speed.

Stdlib only and no repository imports, so it runs in scripts/check.py in well under a
second.
"""
from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".mm", ".m"}
FIRST_PARTY = ("core/", "host/", "services/", "packaging/", "tools/", "web/")
VENDORED = re.compile(r"(^|/)(third_party|extern|vendor|vendored|build[^/]*)/")

DATE_MACRO = re.compile(r"\b__(?:DATE|TIME|TIMESTAMP)__\b")
LINE_COMMENT = re.compile(r"//.*")
BLOCK_COMMENT = re.compile(r"/\*.*?\*/", re.S)
STRING = re.compile(r'"(?:\\.|[^"\\\n])*"')

# CMake commands whose arguments end up on compiler command lines.
FLAG_COMMANDS = re.compile(
    r"\b(add_compile_definitions|add_definitions|target_compile_definitions|"
    r"add_compile_options|target_compile_options|set_source_files_properties|"
    r"set_property|set_target_properties)\s*\(",
    re.I,
)
SET_FLAGS = re.compile(r"\bset\s*\(\s*CMAKE_(?:C|CXX)_FLAGS\w*\b", re.I)
PER_BUILD = re.compile(
    r"\$\{(?:CHUDWARE_VERSION\w*|CHUDWARE_GIT_SHA|CHUDWARE_BUILD_DATE|CHUDWARE_BUILD_DIRTY|"
    r"PROJECT_VERSION\w*|\w*_VERSION_STRING|\w*TIMESTAMP\w*|\w*BUILD_TIME\w*|\w*BUILD_DATE\w*)\}"
    r"|\$ENV\{(?:GITHUB_RUN_\w+|GITHUB_SHA|GITHUB_REF\w*|BUILD_NUMBER|CI_\w+)\}",
    re.I,
)


def tracked() -> list[str]:
    out = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT, check=True,
                         capture_output=True).stdout.decode("utf-8", "replace")
    return [p for p in out.split("\0") if p]


def call_text(text: str, start: int) -> str:
    """The CMake call starting at the '(' at or after start, to its matching ')'."""
    i = text.index("(", start)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "(":
            depth += 1
        elif text[j] == ")":
            depth -= 1
            if depth == 0:
                return text[start:j + 1]
    return text[start:]


def strip_cmake_comments(text: str) -> str:
    return "\n".join(re.sub(r"(^|\s)#.*", r"\1", line) for line in text.splitlines())


def source_findings(path: str, text: str) -> list[str]:
    if "__DATE__" not in text and "__TIME" not in text:
        return []
    code = BLOCK_COMMENT.sub(lambda m: "\n" * m.group().count("\n"), text)
    findings = []
    for number, line in enumerate(code.splitlines(), 1):
        line = STRING.sub('""', LINE_COMMENT.sub("", line))
        if DATE_MACRO.search(line):
            findings.append(f"{path}:{number}: date-macro: {line.strip()}")
    return findings


def cmake_findings(path: str, text: str) -> list[str]:
    code = strip_cmake_comments(text)
    findings = []
    for match in list(FLAG_COMMANDS.finditer(code)) + list(SET_FLAGS.finditer(code)):
        call = call_text(code, match.start())
        value = PER_BUILD.search(call)
        if not value:
            continue
        command = match.group(0).split("(")[0].strip().lower()
        if command.startswith("set_") \
                and not re.search(r"COMPILE_(DEFINITIONS|OPTIONS|FLAGS)", call, re.I):
            continue  # a property that reaches the linker or packaging, not the compiler
        number = code.count("\n", 0, match.start()) + 1
        findings.append(f"{path}:{number}: per-build-define: {value.group(0)} in "
                        f"{' '.join(call.split())[:120]}")
    return findings


RELEASE_REQUIREMENTS = [
    # (what, text release.yml must contain)
    ("Linux release turns developer paths off", "-DCHUDWARE_DEVELOPER_BUILD=OFF\n            -DCHUDWARE_LTO=ON"),
    ("Linux host builds Release", 'cmake -S host -B "${HOST_BUILD_DIR}" -G Ninja -DCMAKE_BUILD_TYPE=Release'),
    ("Windows release turns developer paths off", "'-DCHUDWARE_DEVELOPER_BUILD=OFF',"),
    ("Windows release passes its LTO setting", '"-DCHUDWARE_LTO=$env:WINDOWS_LTO"'),
    ("Windows LTO is on for the owner's machines",
     "(vars.RELEASE_RUNNERS == 'self-hosted' || vars.RELEASE_RUNNERS == 'windows') && 'ON' || 'OFF'"),
    ("Windows host builds Release", "cmake -S host -B $env:HOST_BUILD_DIR -G Ninja -DCMAKE_BUILD_TYPE=Release"),
]
RELEASE_PRESETS = {"linux-core": {"CMAKE_BUILD_TYPE": "Release", "CHUDWARE_LTO": "ON"},
                   "windows-occt": {"CMAKE_BUILD_TYPE": "Release"}}


def release_findings(workflow: str, presets: dict) -> list[str]:
    findings = [f".github/workflows/release.yml: release-flags: {what}: missing `{text}`"
                for what, text in RELEASE_REQUIREMENTS if text not in workflow]
    configured = {p.get("name"): p.get("cacheVariables", {}) for p in presets.get("configurePresets", [])}
    for name, wanted in RELEASE_PRESETS.items():
        for key, value in wanted.items():
            if str(configured.get(name, {}).get(key, "")) != value:
                findings.append(f"CMakePresets.json: release-flags: preset {name} must set {key}={value}")
    return findings


def audit(paths: list[str], read=lambda p: (ROOT / p).read_text(encoding="utf-8", errors="replace")) -> list[str]:
    findings: list[str] = []
    for path in paths:
        if not path.startswith(FIRST_PARTY) or VENDORED.search(path):
            continue
        name = path.rsplit("/", 1)[-1]
        if Path(name).suffix in SOURCE_SUFFIXES:
            findings += source_findings(path, read(path))
        elif name == "CMakeLists.txt" or name.endswith(".cmake"):
            findings += cmake_findings(path, read(path))
    return findings


def main() -> int:
    import json
    findings = audit(tracked()) + release_findings(
        (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8"),
        json.loads((ROOT / "CMakePresets.json").read_text(encoding="utf-8")))
    if findings:
        print("These would slow every build down or ship a slower release (docs/dev/fast-builds.md):")
        for finding in findings:
            print(f"  {finding}")
        print("Move per-build values into the generated version headers, which only a few small "
              "sources include, and read them at run time.")
        return 1
    print("build_audit: clean — cache-safe sources and flags; releases build Release with LTO")
    return 0


if __name__ == "__main__":
    sys.exit(main())
