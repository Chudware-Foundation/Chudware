"""Print the Nuitka flags that keep third-party packages as bytecode.

The release sidecars compile Chudware's own Python to C. Their dependency closure is
more than ten times larger than that code, and compiling it too takes hours without
protecting anything: it is published open source. One flag per installed top-level
package is printed, one per line, for the interpreter this runs under:

    --noinclude-custom-mode=<package>:bytecode

First-party code is not installed into site-packages, so it is never listed.

Compiled code has `importlib.metadata.version("x")` resolved at build time; bytecode asks
at run time. Each installed distribution's METADATA and entry_points.txt are therefore
copied into the directory given as the only argument, and one more flag ships that
directory beside the modules, where importlib.metadata looks for it:

    --include-data-dir=<directory>=.

The same directory carries the repository's own runtime data files (`_DATA`) at their
repository-relative paths. Compiled modules keep a package-relative `__file__`, so code that
reads a file beside itself, or under the repository root, finds it there.

Packages in `_LAZY_SUBMODULES` also get `--include-package=<package>`.

(`--include-distribution-metadata` refuses a distribution whose package is not compiled
in, and one flag per file overflows the Windows command line.)
"""
from __future__ import annotations

import shutil
import site
import sys
from pathlib import Path

# Packages Nuitka's anti-bloat plugin already assigns a mode to; a package holds one mode.
_ANTI_BLOAT = {"setuptools", "pkg_resources", "pytest", "_pytest", "unittest", "IPython",
               "dask", "numba", "pydoc", "pip", "wheel", "Cython", "nuitka"}

# Packages that import their own submodules by name at run time (a module __getattr__ over
# importlib), which Nuitka's import scan cannot follow; they are included whole.
_LAZY_SUBMODULES = ("langchain_core",)

# First-party modules loaded by a computed name, which the import scan misses the same way.
_LAZY_FIRST_PARTY = (
    "--include-package=services.agent.tool_guidance",
    "--include-module=services.mcp.dfm_rows_additive",
    "--include-module=services.mcp.dfm_rows_machining",
    "--include-module=services.mcp.dfm_rows_sheetmetal",
    "--include-module=services.mcp.dfm_rows_molding",
)

_REPO = Path(__file__).resolve().parents[1]

# Files the sidecars open at run time, as globs from the repository root. Prompts and role
# cards are absent: embed_protected_assets.py compiles those in.
# packaging/test_sidecar_data.py fails on a services/ data file that is neither here nor
# listed there as unused by a release.
_DATA = (
    "assets/fonts/Rubik-*.ttf",
    "contracts/copilot_modes.json",
    "core/data/materials/registry.json",
    "services/agent/advisor/context_packs/*.md",
    "services/agent/advisor/margin_policy.json",
    "services/agent/advisor/triggers.yaml",
    "services/agent/recipes/*.yaml",
    "services/agent/routing.yaml",
    "services/agent/skills/builtin/**/*.md",
    "services/agent/tiers.yaml",
    "services/civil/data/culvert_hds5_coefficients.json",
    "services/civil/data/hydrology_nrcs_tables.json",
    "services/dag/templates/*.json",
    "services/ecad/fab/capabilities.json",
    "services/ecad/fab/profiles/*.json",
    "services/ecad/fpga_devices/*.json",
    "services/installer/tools.lock.json",
    "services/parts/data/bolts/*.yaml",
    "services/parts/taxonomy.json",
    "services/piping/data/*.csv",
    "services/research/data/*.json",
    "services/sim/materials.json",
    "services/sim/topology_print_processes.json",
    "services/structural/data/**/*.json",
    "tools/gsl_gnn/ranker_weights.json",
)


def top_level_packages() -> list[str]:
    names: set[str] = set()
    for root in map(Path, site.getsitepackages()):
        if not root.is_dir():
            continue
        for entry in root.iterdir():
            if entry.is_dir() and (entry / "__init__.py").is_file():
                names.add(entry.name)
            elif entry.is_file() and entry.suffix == ".py":
                names.add(entry.stem)
    return sorted(n for n in names if n.isidentifier() and n not in _ANTI_BLOAT)


def stage_metadata(staging: Path) -> int:
    count = 0
    for root in map(Path, site.getsitepackages()):
        for info in sorted(root.glob("*.dist-info")):
            for name in ("METADATA", "entry_points.txt"):
                if (info / name).is_file():
                    (staging / info.name).mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(info / name, staging / info.name / name)
                    count += 1
    return count


def data_files(repo: Path = _REPO) -> list[str]:
    """Repository-relative paths of every runtime data file; a glob matching none raises."""
    found: set[str] = set()
    for pattern in _DATA:
        matches = [p for p in repo.glob(pattern) if p.is_file()]
        if not matches:
            raise FileNotFoundError(f"no runtime data file matches {pattern}")
        found.update(p.relative_to(repo).as_posix() for p in matches)
    return sorted(found)


def stage_data(staging: Path) -> None:
    for name in data_files():
        target = staging / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(_REPO / name, target)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print("usage: nuitka_bytecode_flags.py <metadata-staging-directory>", file=sys.stderr)
        return 2
    packages = top_level_packages()
    staging = Path(argv[1]).resolve()
    if not packages or not stage_metadata(staging):
        print("no installed packages found in site-packages", file=sys.stderr)
        return 1
    stage_data(staging)
    for name in packages:
        print(f"--noinclude-custom-mode={name}:bytecode")
    for name in _LAZY_SUBMODULES:
        if name in packages:
            print(f"--include-package={name}")
    for flag in _LAZY_FIRST_PARTY:
        print(flag)
    print(f"--include-data-dir={staging}=.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
