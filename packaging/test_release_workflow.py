"""release.yml attests exactly what it uploads, with no more rights than that takes."""
from __future__ import annotations

from pathlib import Path

import pytest

yaml = pytest.importorskip("yaml")

REPO = Path(__file__).resolve().parents[1]
JOBS = yaml.safe_load((REPO / ".github/workflows/release.yml").read_text(encoding="utf-8"))["jobs"]


@pytest.mark.parametrize("job", ["linux", "windows"])
def test_every_uploaded_release_file_is_attested_unchanged(job: str):
    steps = JOBS[job]["steps"]
    upload = next(index for index, step in enumerate(steps)
                  if step.get("with", {}).get("name") == f"release-{job}")
    attest = steps[upload - 1]  # nothing in between can change a file
    assert attest["uses"].startswith("actions/attest@")
    assert attest["with"]["subject-path"].split() == steps[upload]["with"]["path"].split()
    assert attest.get("if") == steps[upload].get("if")


def test_only_the_build_jobs_can_attest():
    rights = {name: job.get("permissions", {}) for name, job in JOBS.items()}
    assert {name for name, right in rights.items() if "id-token" in right} == {"linux", "windows"}
    assert {name for name, right in rights.items() if right.get("attestations") == "write"} == {"linux", "windows"}
    assert rights["linux"] == {"contents": "read", "id-token": "write", "attestations": "write"}
    assert rights["windows"] == {**rights["linux"], "actions": "read"}


def test_the_release_is_checked_the_way_the_guide_says():
    steps = JOBS["publish"]["steps"]
    names = [step["name"] for step in steps]
    check = steps[names.index("Check the build attestations")]
    assert names.index("Check the build attestations") < names.index("Create the GitHub Release")
    guide = (REPO / "docs/reference/ENTERPRISE_DEPLOYMENT.md").read_text(encoding="utf-8")
    for command in (check["run"].replace("${GITHUB_REPOSITORY}", "Chudware-Foundation/Chudware").replace('"', ""), guide):
        assert "gh attestation verify" in command
        assert "--repo Chudware-Foundation/Chudware" in command
        assert "--signer-workflow Chudware-Foundation/Chudware/.github/workflows/release.yml" in command
    # The public key an administrator pins is the one the release jobs sign with.
    key = "10NNxn9NbhHNTIztm167zPLhR3tZSdUtdoW2ykOgEPY="
    assert key in (REPO / ".github/workflows/release.yml").read_text(encoding="utf-8")
    assert f"MCowBQYDK2VwAyEA{key}" in guide
