"""release.yml publishes only for an exact release tag, keeps a stable release a draft, and
attests exactly what it uploads, with no more rights than that takes."""
from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest

yaml = pytest.importorskip("yaml")

REPO = Path(__file__).resolve().parents[1]
JOBS = yaml.safe_load((REPO / ".github/workflows/release.yml").read_text(encoding="utf-8"))["jobs"]
PUBLISHING = "needs.plan.outputs.publish == 'true'"
# On Windows a bare `bash` can be WSL's; Git's sh is bash too.
BASH = shutil.which("sh" if os.name == "nt" else "bash")
needs_bash = pytest.mark.skipif(not BASH, reason="needs bash")


def step(job: str, name: str) -> dict:
    return next(item for item in JOBS[job]["steps"] if item["name"] == name)


def run_step(job: str, name: str, cwd: Path, **env: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([BASH, "-c", step(job, name)["run"]], cwd=cwd, env={**os.environ, **env},
                          text=True, capture_output=True, timeout=60)


def plan(tag: str, tmp_path: Path, repo: str = "Chudware-Foundation/Chudware", store: str = "set") -> dict | None:
    output = tmp_path / "output"
    output.write_text("")
    done = run_step("plan", "Resolve version", REPO, TAG=tag, GITHUB_REPOSITORY=repo,
                    GITHUB_OUTPUT=output.as_posix(), STORE_NAME=store, STORE_PUBLISHER=store,
                    STORE_DISPLAY_NAME=store)
    if done.returncode:
        assert "::error::" in done.stdout, done.stderr
        assert output.read_text() == ""
        return None
    return dict(line.split("=", 1) for line in output.read_text().splitlines())


@needs_bash
@pytest.mark.parametrize("tag, version, channel, publish", [
    ("v0.4.0", "0.4.0", "stable", "true"),
    ("v0.4.0-beta.1", "0.4.0-beta.1", "beta", "true"),
    ("v0.4.0-rc.12", "0.4.0-rc.12", "beta", "true"),
    ("v0.4.0-rehearsal.1", "0.4.0-rehearsal.1", "rehearsal", "false"),
    ("v0.4.0-store.2", "0.4.0", "store", "false"),
])
def test_the_tag_decides_what_is_published(tag, version, channel, publish, tmp_path):
    planned = plan(tag, tmp_path)
    assert (planned["tag"], planned["version"], planned["channel"], planned["publish"]) == (
        tag, version, channel, publish)
    # A fork builds the same thing and publishes none of it.
    assert plan(tag, tmp_path, repo="someone/Chudware") == {**planned, "publish": "false"}


@needs_bash
@pytest.mark.parametrize("tag", [
    "v0.4", "v0.4.0.1", "v00.4.0", "0.4.0", "v0.4.0-", "v0.4.0-rehearsal", "v0.4.0-rehearsal.0",
    "v0.4.0-rehersal.1", "v0.4.0-rehearsal.1.2", "v0.4.0-beta", "v0.4.0-beta.1-rehearsal.1",
    "v0.4.0-store", "v0.4.0+build", "v0.4.0 ", "v0.4.0\nx", "xv0.4.0",
])
def test_any_other_tag_stops_the_run(tag, tmp_path):
    assert plan(tag, tmp_path) is None


@needs_bash
def test_a_store_build_needs_its_identity(tmp_path):
    assert plan("v0.4.0-store.1", tmp_path, store="") is None


def test_nothing_leaves_a_run_that_may_not_publish():
    leaves = [(job, item) for job, body in JOBS.items() for item in body.get("steps", [])
              if item.get("uses", "").startswith("actions/attest@")
              or "gh release create" in item.get("run", "")]
    assert sorted(job for job, _ in leaves) == ["linux", "publish", "windows"]
    assert all(item["if"] == PUBLISHING for _, item in leaves)
    assert step("publish", "Check the build attestations")["if"] == PUBLISHING
    writers = [name for name, job in JOBS.items() if job.get("permissions", {}).get("contents") == "write"]
    assert writers == ["publish"]
    # The browser image has a workflow of its own, which every other v* tag starts.
    image = yaml.safe_load((REPO / ".github/workflows/self-host.yml").read_text(encoding="utf-8"))
    assert "!v*-rehearsal.*" in image[True]["push"]["tags"]  # YAML reads the key `on` as true


def test_a_rehearsal_does_everything_else_a_release_does():
    # Every other condition only sets the Store apart, so a rehearsal runs the step.
    for name, job in JOBS.items():
        for item in [job, *job.get("steps", [])]:
            condition = str(item.get("if", ""))
            if "outputs.channel" in condition or "outputs.publish" in condition:
                assert (condition == PUBLISHING or "outputs.channel != 'store'" in condition
                        or condition in ("needs.plan.outputs.channel == 'store'",
                                         "needs.plan.outputs.channel == 'rehearsal'")), (name, condition)
    assert JOBS["linux"]["env"]["RELEASE_CHANNEL"] == (
        "${{ needs.plan.outputs.channel == 'rehearsal' && 'stable' || needs.plan.outputs.channel }}")


@needs_bash
@pytest.mark.parametrize("channel, flag", [
    ("stable", "--draft"), ("beta", "--prerelease"), ("rehearsal", None), ("store", None), ("", None)])
def test_a_stable_release_is_a_draft_until_someone_publishes_it(channel, flag, tmp_path):
    (tmp_path / "dist").mkdir()
    (tmp_path / "dist/SHA256SUMS").touch()
    summary = tmp_path / "summary"
    summary.touch()
    calls = tmp_path / "calls"
    calls.touch()
    # `gh release view` finds nothing; every call is noted down.
    stub = tmp_path / "bin/gh"
    stub.parent.mkdir()
    stub.write_text(f'#!/bin/sh\necho "$*" >> "{calls.as_posix()}"\n[ "$2" != view ]\n', newline="\n")
    stub.chmod(0o755)
    done = run_step("publish", "Create the GitHub Release", tmp_path, CHANNEL=channel, TAG="v0.4.0",
                    RELEASE_VERSION="0.4.0", GITHUB_REPOSITORY="Chudware-Foundation/Chudware",
                    RUNNER_TEMP=tmp_path.as_posix(), GITHUB_STEP_SUMMARY=summary.as_posix(),
                    PATH=f"{stub.parent}{os.pathsep}{os.environ['PATH']}")
    made = [line for line in calls.read_text().splitlines() if line.startswith("release create")]
    if flag is None:
        assert done.returncode != 0 and calls.read_text() == ""
        return
    assert done.returncode == 0, done.stderr
    assert len(made) == 1 and made[0].startswith(f"release create v0.4.0 {flag} ")
    assert "--verify-tag" in made[0] and made[0].endswith("dist/SHA256SUMS")
    # The page to publish it from says the same as the summary of the run.
    command = "gh release edit v0.4.0 --repo Chudware-Foundation/Chudware --draft=false --latest"
    assert (command in summary.read_text()) == (channel == "stable")
    assert command in (REPO / "docs/reference/RELEASING.md").read_text(encoding="utf-8")


@pytest.mark.parametrize("job", ["linux", "windows"])
def test_every_uploaded_release_file_is_attested_unchanged(job: str):
    steps = JOBS[job]["steps"]
    upload = next(index for index, step in enumerate(steps)
                  if step.get("with", {}).get("name") == f"release-{job}")
    attest = steps[upload - 1]  # nothing in between can change a file
    assert attest["uses"].startswith("actions/attest@")
    assert attest["with"]["subject-path"].split() == steps[upload]["with"]["path"].split()
    assert attest["if"] == PUBLISHING
    # Every channel that publishes uploads too.
    assert steps[upload].get("if") in (None, "needs.plan.outputs.channel != 'store'")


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
