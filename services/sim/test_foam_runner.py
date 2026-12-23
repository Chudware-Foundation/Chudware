"""Tests for the OpenFOAM runner abstraction (services.sim.foam_runner).

These are pure-Python and do NOT require an OpenFOAM install — they exercise runner
selection, capability-dict shape, path translation, and the LinuxRunner detection/exec
harness against a stub install tree.  A live end-to-end solve is covered by
tools/foam_validation.py (opt-in, needs OpenFOAM).
"""

from __future__ import annotations

import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import types
from pathlib import Path

import pytest

from services.sim import foam_runner as fr

_POSIX = os.name == "posix"


def test_win_drive_translation():
    assert fr._win_drives_prefix(r"C:\a\b") == "/mnt/c/a/b"
    assert fr._win_drives_prefix(r"D:\x\y z") == "/mnt/d/x/y z"
    # already-posix stays untouched
    assert fr._win_drives_prefix("/tmp/case") == "/tmp/case"


def test_capabilities_shape():
    caps = fr.capabilities()
    assert caps["lbm"] is True
    assert set(caps) == {"lbm", "openfoam", "openfoam_kind", "openfoam_version"}
    assert isinstance(caps["openfoam"], bool)
    assert caps["openfoam_kind"] in (None, "native", "wsl", "linux")
    # consistency: kind set <=> openfoam true
    assert (caps["openfoam_kind"] is not None) == caps["openfoam"]


def test_get_runner_cached():
    fr.reset_cache()
    a = fr.get_runner()
    b = fr.get_runner()
    assert a is b  # cached identity
    if a is not None:
        assert a.kind in ("native", "wsl", "linux")
        assert a.available() is True
    fr.reset_cache()


def test_native_runner_offline_safe():
    # Constructing + probing a native runner must never raise even with no install.
    n = fr.NativeRunner(root="C:/definitely/not/here")
    assert n.available() is False
    assert n.to_case_path(r"C:\foo") == r"C:\foo"  # native = no translation


def test_native_runner_launches_the_discovered_utility(tmp_path, monkeypatch):
    project = tmp_path / "OpenFOAM test" / "OpenFOAM-v2412"
    bindir = project / "platforms" / "win64" / "bin"
    bindir.mkdir(parents=True)
    for app in ("simpleFoam.exe", "blockMesh.exe"):
        (bindir / app).touch()
    case = tmp_path / "case"
    case.mkdir()
    other = tmp_path / "other"
    other.mkdir()
    (other / "blockMesh.exe").touch()
    (other / "snappyHexMesh.exe").touch()
    monkeypatch.setenv("PATH", str(other))
    runner = fr.NativeRunner(root=str(project.parent))
    assert runner._discover()
    monkeypatch.setattr(runner, "available", lambda: True)
    calls = []
    monkeypatch.setattr(fr.subprocess, "Popen", lambda argv, **kwargs: calls.append((argv, kwargs)))
    monkeypatch.setattr(runner, "_pump", lambda *args: None)

    runner.run(str(case), "blockMesh", ["-help"])
    argv, kwargs = calls.pop()
    assert argv == [str((bindir / "blockMesh.exe").resolve()), "-help"]
    assert kwargs["cwd"] == str(case)
    assert kwargs["env"]["WM_PROJECT_DIR"] == str(project)
    assert kwargs["env"]["PATH"].split(os.pathsep)[0] == str(bindir)
    assert os.environ["PATH"] == str(other)
    with pytest.raises(fr.FoamError, match="MPI launcher"):
        runner.run(str(case), "simpleFoam", np=2)
    for name in ("mpirun.exe", "mpiexec.exe"):
        launcher = bindir / name
        launcher.touch()
        launcher.chmod(0o755)
        runner.run(str(case), "simpleFoam.exe", np=2)
        argv, _ = calls.pop()
        assert argv == [str(launcher.resolve()), "-n", "2",
                        str((bindir / "simpleFoam.exe").resolve()), "-parallel"]
    with pytest.raises(fr.FoamError, match="snappyHexMesh.exe missing"):
        runner.run(str(case), "snappyHexMesh")
    assert calls == []


def test_linux_runner_offline_safe():
    # A bogus root must probe False without raising, on every platform.
    r = fr.LinuxRunner(root="/definitely/not/here")
    assert r.available() is False
    assert r.to_case_path("/tmp/case") == "/tmp/case"  # posix = no translation


# ---------------------------------------------------------------- Linux stub install

def _stub_install(tmp: Path) -> Path:
    """Fake an OpenFOAM install tree: etc/bashrc extends PATH to a bin/ of stub apps."""
    (tmp / "etc").mkdir(parents=True)
    bindir = tmp / "bin"
    bindir.mkdir()
    for app, body in (
        ("simpleFoam", 'echo "stub simpleFoam"\n'),
        ("blockMesh", 'echo "stub blockMesh in $(pwd)"\n'),
        ("failFoam", 'echo "boom" >&2\nexit 3\n'),
        ("fatalFoam", 'echo "FOAM FATAL IO ERROR: bad dictionary"\nexit 0\n'),
        ("bannerFoam", 'echo "trapFpe : Enabling floating point exception trapping"\n'),
        ("slowFoam", 'sleep 30\n'),
    ):
        p = bindir / app
        p.write_text("#!/bin/sh\n" + body)
        p.chmod(p.stat().st_mode | stat.S_IEXEC)
    (tmp / "etc" / "bashrc").write_text(
        f'export PATH="{bindir}:$PATH"\nexport WM_PROJECT_VERSION=stub1\n')
    return tmp


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_linux_runner_detects_stub_tree():
    root = _stub_install(Path(tempfile.mkdtemp()))
    r = fr.LinuxRunner(root=str(root))
    assert r.available() is True
    assert r.kind == "linux"
    assert "stub1" in r.version()


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_linux_runner_runs_and_streams():
    root = _stub_install(Path(tempfile.mkdtemp()))
    r = fr.LinuxRunner(root=str(root))
    assert r.available()
    case = tempfile.mkdtemp()
    lines: list[str] = []
    r.run(case, "blockMesh", on_line=lines.append)
    assert any("stub blockMesh" in ln and case in ln for ln in lines)  # ran IN the case dir
    # non-zero exit surfaces as FoamError with the stderr tail
    with pytest.raises(fr.FoamError) as ei:
        r.run(case, "failFoam")
    assert ei.value.code == 3
    assert "boom" in ei.value.tail
    # Some OpenFOAM wrappers return zero even after printing a fatal banner.
    with pytest.raises(fr.FoamError) as fatal:
        r.run(case, "fatalFoam")
    assert "FOAM FATAL IO ERROR" in fatal.value.tail
    # Normal OpenFOAM startup advertises exception trapping; it is not a solver fault.
    r.run(case, "bannerFoam")
    started = time.monotonic()
    with pytest.raises(fr.FoamError, match="timed out"):
        r.run(case, "slowFoam", timeout=0.05)
    assert time.monotonic() - started < 2.0

    # Shell quoting must preserve case paths containing spaces and apostrophes.
    quoted_case = Path(tempfile.mkdtemp()) / "case with ' quote"
    quoted_case.mkdir()
    lines.clear()
    r.run(str(quoted_case), "blockMesh", on_line=lines.append)
    assert any(str(quoted_case) in ln for ln in lines)


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_linux_runner_env_var_root(monkeypatch):
    root = _stub_install(Path(tempfile.mkdtemp()))
    monkeypatch.setenv("CHUDWARE_OPENFOAM", str(root))
    r = fr.LinuxRunner()          # no explicit root: must find it via CHUDWARE_OPENFOAM
    # PATH may already carry a real OpenFOAM; only assert when the stub is what resolves.
    if not fr.LinuxRunner()._probe(""):
        assert r.available() is True


def _checked_by(monkeypatch, verdict):
    """Replace the live flow check with ``verdict(install root)``; returns the roots checked."""
    checked = []

    def check_build(run):
        root = run.__self__._bashrc.removesuffix("/etc/bashrc")
        checked.append(root)
        if not verdict(root):
            raise fr.FoamError("simpleFoam", -1, "channel flow reads 0.557, exact 1")

    monkeypatch.setitem(sys.modules, "services.sim.foam_check",
                        types.SimpleNamespace(check_build=check_build))
    return checked


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_a_bad_build_is_refused_every_time_with_a_reason(tmp_path, monkeypatch):
    from services.sim import openfoam

    runner = fr.LinuxRunner(root=str(_stub_install(tmp_path / "bad")))
    monkeypatch.setattr(openfoam, "get_runner", lambda: runner)
    _checked_by(monkeypatch, lambda root: False)
    for _ in range(2):
        with pytest.raises(fr.FoamError, match="0.557.*bad/etc/bashrc.*Chudware sets it up"):
            openfoam._require_runner()


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_a_bad_build_gives_way_to_the_one_setup_installed(tmp_path, monkeypatch):
    """The user need not remove a bad package: the official build in the tools folder is used."""
    bad = _stub_install(tmp_path / "bad")
    good = _stub_install(tmp_path / "tools/openfoam" / fr._MANAGED_PROJECT)
    monkeypatch.setattr(fr, "tools_root", lambda: tmp_path / "tools")
    monkeypatch.setenv("CHUDWARE_OPENFOAM", str(bad))
    checked = _checked_by(monkeypatch, lambda root: root == str(good))
    runner = fr.LinuxRunner()
    runner.require_sound()
    assert checked == [str(bad), str(good)]
    assert str(good) in runner.version()
    runner.require_sound()
    assert len(checked) == 2


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_a_build_without_the_heat_solver_gives_way_or_says_so(tmp_path, monkeypatch):
    """The linux-tools-2 package has no chtMultiRegionSimpleFoam; the run ended in "command not found"."""
    from services.sim import openfoam

    solver, purpose = "chtMultiRegionSimpleFoam", "heat in solids and air together"
    lacking = _stub_install(tmp_path / "tools/openfoam" / fr._MANAGED_PROJECT)
    monkeypatch.setattr(fr, "tools_root", lambda: tmp_path / "tools")
    monkeypatch.setenv("CHUDWARE_OPENFOAM", str(lacking))
    monkeypatch.setenv("PATH", "/usr/bin:/bin")
    others = []
    monkeypatch.setattr(fr.LinuxRunner, "_bashrc_candidates",
                        staticmethod(lambda root=None: [Path(r) / "etc/bashrc" for r in ([root] if root else others)]))
    checked = _checked_by(monkeypatch, lambda root: "wrong" not in root)

    # Nothing else, and then only a copy that has the solver but computes wrongly: refuse before meshing.
    wrong = _stub_install(tmp_path / "wrong")
    good = _stub_install(tmp_path / "good")
    for root in (wrong, good):
        (root / "bin" / solver).write_text("#!/bin/sh\n")
        (root / "bin" / solver).chmod(0o755)
    ran = []
    monkeypatch.setattr(fr.LinuxRunner, "run", lambda self, case, app, *a, **k: ran.append(app))
    monkeypatch.setattr("services.sim.foam_cht.build_cht_case",
                        lambda *a, **k: types.SimpleNamespace(app=solver, solid_regions=("s",)))
    for found in ([], [str(wrong)]):
        others[:] = found
        runner = fr.LinuxRunner()
        monkeypatch.setattr(openfoam, "get_runner", lambda: runner)
        with pytest.raises(fr.MissingSolver, match=r"^This OpenFOAM .* has no solver for heat in solids and air"):
            openfoam.run_openfoam_cht("part.stl", (1, 0, 0), 2.0, "coarse", None, 0.0, 0.0, "air", {})
    assert ran == []

    others[:] = [str(wrong), str(good)]
    runner = fr.LinuxRunner()
    chosen = runner.with_program(solver, purpose)
    assert chosen._bashrc == str(good / "etc/bashrc") and checked[-1] == str(good)
    assert runner._bashrc == str(lacking / "etc/bashrc")            # airflow keeps setup's copy
    assert runner.with_program("simpleFoam", purpose) is runner


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_a_good_build_is_checked_once_until_its_library_changes(tmp_path, monkeypatch):
    root = _stub_install(tmp_path / "of")
    library = root / "libturbulenceModels.so"
    library.write_bytes(b"one")
    with open(root / "etc/bashrc", "a") as rc:
        rc.write(f"export FOAM_LIBBIN={root}\n")
    monkeypatch.setattr("services.paths.appdata_root", lambda: tmp_path / "data")
    checked = _checked_by(monkeypatch, lambda root: True)
    for _ in range(2):                              # two jobs, each its own process
        fr.LinuxRunner(root=str(root)).require_sound()
    assert len(checked) == 1
    library.write_bytes(b"another build")
    fr.LinuxRunner(root=str(root)).require_sound()
    assert len(checked) == 2


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_parallel_runs_use_the_mpi_setup_installed(tmp_path, monkeypatch):
    """Setup's OpenFOAM brings its own Open MPI and puts it in the environment by itself."""
    monkeypatch.setattr(fr, "tools_root", lambda: tmp_path / "tools")
    monkeypatch.delenv("CHUDWARE_OPENFOAM", raising=False)
    project = _stub_install(tmp_path / "tools/openfoam/OpenFOAM-v2412")
    mpi = tmp_path / "tools/openfoam/ThirdParty-v2412/bin"
    mpi.mkdir(parents=True)
    (mpi / "mpirun").write_text('#!/bin/sh\necho "$0|$OMPI_MCA_btl_vader_backing_directory|$*"\n')
    (mpi / "mpirun").chmod(0o755)
    with open(project / "etc/bashrc", "a") as rc:
        rc.write(f"export PATH={mpi}:$PATH\n")
    lines: list[str] = []
    fr.LinuxRunner().run(str(tmp_path), "simpleFoam", np=2, on_line=lines.append)
    assert lines == [f"{mpi}/mpirun|{tmp_path}|-np 2 simpleFoam -parallel"]


def _setups_copy(tmp_path, monkeypatch) -> Path:
    """Chudware's own OpenFOAM package in the tools folder of this test, or skip."""
    # Tests get an empty data folder, so the package is linked into it from where it really is:
    # the folder named by CHUDWARE_OPENFOAM, or the one setup fills for this user.
    named = os.environ.get("CHUDWARE_OPENFOAM")
    package = Path(named).parent if named else Path.home() / ".local/share/Chudware/tools/openfoam"
    if not all((package / name).is_dir() for name in ("OpenFOAM-v2412/etc", "ThirdParty-v2412")):
        pytest.skip("Chudware's own OpenFOAM package is not on this computer")
    root = tmp_path / "tools/openfoam"
    root.parent.mkdir()
    root.symlink_to(package)
    monkeypatch.setattr(fr, "tools_root", lambda: root.parent)
    monkeypatch.delenv("CHUDWARE_OPENFOAM", raising=False)
    return root


def _solve_exact_flow(runner, case: Path, on_line) -> None:
    from services.sim import foam_check, foam_case

    case.mkdir()
    foam_check._write_case(case, "simpleFoam")
    foam_case._write_decompose(case, 2)
    runner.run(str(case), "blockMesh")
    runner.run(str(case), "decomposePar")
    runner.run(str(case), "simpleFoam", np=2, on_line=on_line)
    runner.run(str(case), "reconstructPar")
    assert foam_check._mean_speeds(case) == pytest.approx(
        [foam_check.EXACT_MEAN] * len(foam_check.CASES), rel=foam_check.TOLERANCE)


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_the_openfoam_setup_installed_solves_an_exact_flow_on_two_processes(tmp_path, monkeypatch):
    """The real program from the tools folder, started with its own MPI, not the computer's."""
    root = _setups_copy(tmp_path, monkeypatch)
    runner = fr.LinuxRunner()
    assert runner.available() and runner._bashrc == str(root / "OpenFOAM-v2412/etc/bashrc")
    launcher = subprocess.run(["bash", "-c", runner._setup() + "command -v mpirun"],
                              capture_output=True, text=True).stdout.strip()
    assert Path(launcher).resolve().is_relative_to((root / "ThirdParty-v2412").resolve())

    lines: list[str] = []
    _solve_exact_flow(runner, tmp_path / "case", lines.append)
    assert any(line.split() == ["nProcs", ":", "2"] for line in lines)


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="reads /proc")
def test_openfoam_does_not_load_the_packaged_apps_libraries(tmp_path, monkeypatch):
    """The app's launcher puts its own libraries first on LD_LIBRARY_PATH. Here its C++ runtime is
    not even a library, so a solver that looks there cannot start; libgcc_s is a good copy, which
    would load without a sound."""
    from services import packaged

    _setups_copy(tmp_path, monkeypatch)
    runtime = tmp_path / "app/usr/lib/cxxrt-99"
    runtime.mkdir(parents=True)
    (runtime / "libstdc++.so.6").write_bytes(b"not a library")
    system = next(Path(d) / "libgcc_s.so.1" for d in ("/lib64", "/lib/x86_64-linux-gnu", "/usr/lib")
                  if (Path(d) / "libgcc_s.so.1").is_file())
    shutil.copy(system, runtime)
    monkeypatch.setattr(packaged, "payload_dir", lambda: tmp_path / "app/usr/bin")
    monkeypatch.setenv("LD_LIBRARY_PATH", f"{runtime}:{runtime.parent}:/the/users/own")
    case, loaded = tmp_path / "case", {}

    def look(line: str) -> None:
        if loaded or not line.startswith("Time = "):
            return
        for process in Path("/proc").glob("[0-9]*"):
            try:
                if (process / "comm").read_text().strip() == "simpleFoam" and \
                        (process / "cwd").resolve() == case.resolve():
                    loaded[process.name] = (process / "maps").read_text()
            except OSError:
                pass                            # another user's process, or one that just ended

    _solve_exact_flow(fr.LinuxRunner(), case, look)
    assert len(loaded) == 2
    for maps in loaded.values():
        assert "libgcc_s" in maps and str(tmp_path / "app") not in maps


@pytest.mark.skipif(not _POSIX, reason="LinuxRunner is posix-only")
def test_a_missing_folder_does_not_pass_for_the_one_on_path(tmp_path, monkeypatch):
    on_path = _stub_install(tmp_path / "path")
    monkeypatch.setenv("PATH", f"{on_path / 'bin'}{os.pathsep}{os.environ['PATH']}")
    monkeypatch.setattr(fr, "tools_root", lambda: tmp_path / "tools")
    monkeypatch.setenv("CHUDWARE_OPENFOAM", str(tmp_path / "gone"))
    runner = fr.LinuxRunner()
    assert runner.available() and "gone" not in runner.version()


def test_windows_falls_back_to_the_build_setup_installed(tmp_path, monkeypatch):
    """The same check runs on Windows; run here with its file layout, not with its programs."""
    def native(root: Path) -> Path:
        project = root / "OpenFOAM-v2412"
        (project / "platforms/win64/bin").mkdir(parents=True)
        (project / "platforms/win64/bin/simpleFoam.exe").touch()
        return project

    own, ours = native(tmp_path / "own"), native(tmp_path / "tools/openfoam")
    monkeypatch.setattr(fr, "tools_root", lambda: tmp_path / "tools")
    monkeypatch.setenv("CHUDWARE_OPENFOAM", str(tmp_path / "own"))
    monkeypatch.setattr(fr.NativeRunner, "available", lambda self: self._checked or self._discover())
    monkeypatch.setattr("services.paths.appdata_root", lambda: tmp_path / "data")
    good = {str(ours)}

    def check_build(run):
        if run.__self__._proj_dir not in good:
            raise fr.FoamError("simpleFoam", -1, "channel flow is wrong")

    monkeypatch.setitem(sys.modules, "services.sim.foam_check",
                        types.SimpleNamespace(check_build=check_build))
    runner = fr.NativeRunner()
    runner.require_sound()
    assert (runner._proj_dir, list(runner._refused)) == (str(ours), [str(own)])

    good.clear()                                    # nothing left to offer: say so plainly
    with pytest.raises(fr.FoamError, match="wrong .*own fails too|own OpenFOAM fails too"):
        fr.NativeRunner().require_sound()


def test_a_blow_up_ends_in_one_plain_sentence():
    """It used to end in twelve lines of stack trace."""
    import subprocess
    import sys

    log = ("trapFpe: Floating point exception trapping enabled (FOAM_SIGFPE).\\nTime = 13\\n"
           "Signal: Floating point exception (8)\\n[ 1] libOpenFOAM.so(+0x94) [0x7f]")
    proc = subprocess.Popen([sys.executable, "-c", f"print('{log}'); raise SystemExit(136)"],
                            stdout=subprocess.PIPE, text=True)
    with pytest.raises(fr.FoamError) as err:
        fr.FoamRunner._pump(proc, "simpleFoam", None, 60.0)
    assert "blew up, so there is no result" in str(err.value)
    assert "\n" not in str(err.value) and "0x" not in str(err.value)
