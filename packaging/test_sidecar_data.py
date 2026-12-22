"""The release sidecars carry every data file the services open at run time."""
from __future__ import annotations

import re
import subprocess
import sys
from fnmatch import fnmatch
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "packaging"))

import sidecar_data as flags  # noqa: E402

# Tracked services/ files a release sidecar does not need. A new data file must be listed
# here or in sidecar_data._DATA.
_NOT_SHIPPED = (
    "*/AGENTS.md", "*/README.md", "*/test_*", "*/tests/*", "*/fixtures/*", "*/testdata/*",
    "services/installer/*",
    "services/agent/omp_extension.ts",      # staged beside the executables
    "services/agent/prompts/*",             # compiled in by embed_protected_assets.py
    "services/agent/roles/*",               # likewise
    "services/agent/scripts/*",
    "services/civil/data/epanet_*", "services/civil/data/landxml_*",
    "services/civil/data/swmm_*", "services/civil/data/ifc_model.json",
    "services/civil/data/hydrology_noaa_pfds_reference.json",  # reference cases for tests
    "services/ecad/golden/*",
    "services/research/_testdata_*",
)
_CODE = {".py", ".cpp", ".h", ".hpp", ".c"}


def test_every_services_data_file_is_shipped_or_listed():
    tracked = subprocess.run(["git", "ls-files", "services"], cwd=REPO, check=True,
                             capture_output=True, text=True).stdout.splitlines()
    shipped = set(flags.data_files())
    missing = [name for name in tracked
               if Path(name).suffix not in _CODE and name not in shipped
               and not any(fnmatch(name, pattern) for pattern in _NOT_SHIPPED)]
    assert missing == []


def test_copilot_contract_is_staged_where_the_compiled_module_looks(tmp_path):
    from services.agent import copilot_mode_tools

    relative = copilot_mode_tools._contract_path().relative_to(REPO)
    flags.stage_data(tmp_path)
    assert (tmp_path / relative).read_bytes() == (REPO / relative).read_bytes()


def test_files_the_app_reads_are_shipped_and_checked_in_each_package():
    read = {name for path in (REPO / "host" / "src").rglob("*.cpp")
            for name in re.findall(r'runtimeDataFile\("([^"]+)"\)', path.read_text(encoding="utf-8"))}
    assert read and read <= set(flags.data_files())
    for script in ("linux/build_appimage.sh", "windows/build_sidecars.ps1"):
        text = (REPO / "packaging" / script).read_text(encoding="utf-8")
        assert {name for name in read if name not in text} == set(), script
