"""Repository files the release sidecars open at run time, shipped at their repository paths.

Compiled modules keep a package-relative ``__file__``, so code that reads a file beside
itself, or under the repository root, finds it in the staged tree.
packaging/stage_python_runtime.py (Linux, Windows) and packaging/nuitka_bytecode_flags.py
(macOS) stage these.
"""
from __future__ import annotations

import shutil
from pathlib import Path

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
