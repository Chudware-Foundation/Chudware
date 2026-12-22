"""The hash locks answer the current requirements files, and pip is told to insist on them."""
from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import python_lock  # noqa: E402

REPO = python_lock.REPO
LOCKS = (python_lock.RUNTIME, python_lock.TOOLS)
_ENTRY = re.compile(r"(?m)^([A-Za-z0-9][\w.-]*)==([^\s;\\]+)[^\n]*\\\n((?:    --hash=sha256:[0-9a-f]{64}(?: \\)?\n)+)")


def entries(lock: Path) -> dict[str, str]:
    text = lock.read_text(encoding="utf-8")
    found = {name.lower().replace("_", "-"): version for name, version, _hashes in _ENTRY.findall(text)}
    names = re.findall(r"(?m)^(?![\s#])(\S+)", text)
    assert len(found) == len(names), f"{lock.name} has an entry without a version or a hash"
    return found


@pytest.mark.parametrize("lock", LOCKS, ids=lambda lock: lock.name)
def test_the_lock_answers_the_current_requirements(lock: Path):
    assert python_lock.stale() == []
    locked = entries(lock)
    for line in python_lock.declared(lock):
        if " @ " in line:
            continue
        name = re.match(r"[\w.-]+", line)[0].lower().replace("_", "-")
        assert name in locked, line
        exact = re.search(r"==([^\s;]+)", line.split(";")[0])
        if exact:
            assert re.sub(r"(\.0)+$", "", locked[name]) == re.sub(r"(\.0)+$", "", exact[1]), line


def test_a_changed_requirement_makes_its_lock_stale(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    changed = tmp_path / "requirements.txt"
    text = (REPO / "requirements.txt").read_text(encoding="utf-8")
    sidecar = python_lock.INPUTS[python_lock.RUNTIME][1]
    monkeypatch.setitem(python_lock.INPUTS, python_lock.RUNTIME, (changed, sidecar))
    changed.write_text(text + "\n# a comment changes nothing\n", encoding="utf-8")
    assert python_lock.main(["check"]) == 0
    changed.write_text(text + "\nnew-package==1.0\n", encoding="utf-8")
    assert python_lock.stale() == ["packaging/requirements-runtime.lock"]
    assert python_lock.main(["check"]) == 1


def test_both_locks_name_the_same_versions():
    runtime, tools = (entries(lock) for lock in LOCKS)
    assert {name: version for name, version in tools.items() if name in runtime} == {
        name: version for name, version in runtime.items() if name in tools}


def test_source_archives_carry_their_hash():
    sources = python_lock.source_requirements()
    assert [line.split(" @ ")[0] for line in sources] == ["omp-rpc"]
    for line in sources:
        assert re.search(r"^\S+ @ https://\S+#sha256=[0-9a-f]{64}(&|$)", line)


def test_every_install_needs_hashes(monkeypatch: pytest.MonkeyPatch, tmp_path: Path):
    monkeypatch.setenv("PIP_INDEX_URL", "https://example.invalid/simple")
    calls = []
    monkeypatch.setattr(python_lock.subprocess, "run",
                        lambda argv, **kwargs: calls.append((argv, kwargs)))
    python_lock.install("python", tools=True, wheelhouse=tmp_path)
    assert len(calls) == 2
    for argv, kwargs in calls:
        assert "--require-hashes" in argv and "--no-index" in argv
        assert kwargs["check"] is True
        assert "PIP_INDEX_URL" not in kwargs["env"]
    assert "--only-binary" in calls[0][0]
    assert "--no-build-isolation" in calls[1][0]


def test_pip_refuses_a_file_with_another_hash(tmp_path: Path):
    """What the lock is for, with the real pip: same name and version, other bytes."""
    import zipfile

    wheel = tmp_path / "parts-1.0-py3-none-any.whl"
    with zipfile.ZipFile(wheel, "w") as archive:
        archive.writestr("parts.py", "")
        archive.writestr("parts-1.0.dist-info/METADATA", "Metadata-Version: 2.1\nName: parts\nVersion: 1.0\n")
        archive.writestr("parts-1.0.dist-info/WHEEL", "Wheel-Version: 1.0\nRoot-Is-Purelib: true\nTag: py3-none-any\n")
        archive.writestr("parts-1.0.dist-info/RECORD", "")
    lock = tmp_path / "parts.lock"
    lock.write_text(f"parts==1.0 --hash=sha256:{'0' * 64}\n", encoding="utf-8")
    done = subprocess.run(
        [sys.executable, "-m", "pip", "install", "--no-index", "--find-links", str(tmp_path),
         "--target", str(tmp_path / "site"), "--require-hashes", "-r", str(lock)],
        capture_output=True, text=True)
    assert done.returncode != 0
    assert "THESE PACKAGES DO NOT MATCH THE HASHES" in done.stderr
    assert not (tmp_path / "site").exists()


def test_the_release_installs_from_the_locks():
    workflow = (REPO / ".github" / "workflows" / "release.yml").read_text(encoding="utf-8")
    jobs = dict(zip(*[iter(re.split(r"(?m)^  ([\w-]+):\n", workflow)[1:])] * 2))
    for name in ("linux", "windows"):
        assert "python_lock.py install --tools" in jobs[name]
        assert "-r requirements" not in jobs[name]
    assert "--require-hashes" in jobs["publish"]


def test_the_release_jobs_install_from_the_locks():
    yaml = pytest.importorskip("yaml")
    jobs = yaml.safe_load((REPO / ".github/workflows/release.yml").read_text(encoding="utf-8"))["jobs"]
    for job in ("linux", "windows"):
        assert any("python_lock.py install --tools" in step.get("run", "").replace("\\", "/")
                   for step in jobs[job]["steps"]), job
    assert any("--require-hashes" in step.get("run", "") and "requirements-tools.lock" in step["run"]
               for step in jobs["publish"]["steps"])
