"""OpenFOAM invocation layer — the *only* module that knows native-vs-WSL.

The OpenFOAM CFD bridge (``services.sim.openfoam``) builds a case directory, runs a
sequence of OpenFOAM utilities (blockMesh, snappyHexMesh, simpleFoam, …) and parses the
results.  None of that cares *how* the executables are launched — that is this module's job.

Three runners are provided:

* :class:`NativeRunner` — a native-Windows OpenFOAM build (blueCFD-Core, an ESI/MinGW port
  that keeps the classic ``simpleFoam`` solver names).  This is the user-preferred target:
  no WSL hop, no path translation.  Detected from a vendored ``third_party/openfoam``, the
  ``CHUDWARE_OPENFOAM`` env var, or a ``C:\\Program Files\\blueCFD-Core*`` install.
* :class:`LinuxRunner` — OpenFOAM on a Linux/posix host.  Detected from (in order) an
  already-sourced environment (``simpleFoam`` on PATH), the ``CHUDWARE_OPENFOAM`` env var
  (an install root containing ``etc/bashrc`` OR a flat ``bin/`` layout like the
  conda packages), and the usual system/user install roots (``/usr/lib/openfoam``,
  ``/opt``, ``~/OpenFOAM``, ``~/openfoam*``, conda environments).  Chudware's setup unpacks
  its own OpenFOAM into its tools folder; no root is needed.
* :class:`WslRunner` — OpenFOAM installed inside a WSL2 distro (``apt install openfoam2412``).
  Used as a verified fallback on Windows when no native build is present.  Case directories
  on the Windows filesystem are reached from Linux under ``/mnt/<drive>/…`` (via ``wslpath``).

LICENSE POSTURE (contracts/license_debt.md): OpenFOAM is GPL — every invocation in this
module is a **separate subprocess** (``subprocess.Popen`` of the stock executables); nothing
is linked, imported, vendored, or bundled.  Keep it that way.

Both expose the same small surface so case-generation / post-processing share 100% of the
logic:

    runner = get_runner()                 # NativeRunner | WslRunner | None
    if runner and runner.available():
        runner.run(case_dir, "blockMesh", [], on_line=print)
        runner.run(case_dir, "simpleFoam", ["-parallel"], on_line=print, np=8)

``run`` streams the executable's combined stdout/stderr line-by-line to ``on_line`` (so the
solver's residual history can drive the live progress bar) and raises
:class:`FoamError` on a non-zero exit.
"""

from __future__ import annotations

import copy
import os
import shutil
import shlex
import subprocess
import signal
import threading
from abc import ABC, abstractmethod
from pathlib import Path
from typing import Callable, Dict, List, Optional

from services import child_memory
from services.installer.tool_setup import tools_root
from services.outside_env import outside_env


def _library_key(folder: Path) -> Optional[str]:
    for name in ("libturbulenceModels.so", "libturbulenceModels.dll"):
        try:
            info = (folder / name).stat()
        except OSError:
            continue
        return f"{folder / name} {info.st_size} {info.st_mtime_ns}"
    return None


OnLine = Optional[Callable[[str], None]]


class FoamError(RuntimeError):
    """An OpenFOAM utility exited non-zero (or the runner could not launch it)."""

    def __init__(self, app: str, code: int, tail: str = ""):
        self.app = app
        self.code = code
        self.tail = tail
        super().__init__(f"OpenFOAM '{app}' failed (exit {code})" + (f": {tail}" if tail else ""))


class MissingSolver(FoamError):
    """No sound OpenFOAM on this computer has the program a calculation needs."""

    def __init__(self, app: str, text: str):
        super().__init__(app, -1, text)
        self.args = (text,)


# --------------------------------------------------------------------------- ABC


class FoamRunner(ABC):
    """Abstract OpenFOAM launcher.  Subclasses implement *how* to spawn a utility."""

    kind: str = "?"          # "native" | "wsl"
    version_str: str = ""    # populated by available()

    @abstractmethod
    def available(self) -> bool:
        """True if a working OpenFOAM is reachable through this runner (cached)."""

    @abstractmethod
    def run(self, case_dir: str, app: str, args: Optional[List[str]] = None,
            on_line: OnLine = None, np: int = 1, timeout: Optional[float] = None) -> None:
        """Run OpenFOAM utility ``app`` with ``args`` inside ``case_dir``.

        Streams combined stdout/stderr line by line to ``on_line``.  When ``np`` > 1 and the
        app supports it, the run is launched in parallel (``mpirun -np N app -parallel``).
        Raises :class:`FoamError` on non-zero exit.
        """

    def version(self) -> str:
        self.available()
        return self.version_str

    _sound = False
    _checked = False
    _refused: Dict[str, str]        # install -> why it cannot be used

    def _place(self) -> str:
        """Which install is in use."""
        return self.kind

    def _build_key(self) -> Optional[str]:
        """Path, size and time of the library the check exercises; None if it cannot be told."""
        return None

    def require_sound(self) -> None:
        """Refuse a build that gets an exact flow wrong, and use the next one found instead.

        Any build can fail: it depends on the compiler and its flags whether OpenFOAM's in-place
        transpose of the velocity gradient is right, and when it is wrong the residuals still
        converge (https://github.com/conda-forge/openfoam-feedstock/issues/8, OpenFOAM #3166).
        """
        while not self._sound and self.available():
            try:
                self._check()
                self._sound = True
            except FoamError as exc:
                self._refused[self._place()] = exc.tail
                self._checked = False           # look for another install
        if not self._sound:
            place, reason = next(iter(self._refused.items()), (self.kind, "no OpenFOAM found"))
            if any(Path(p).is_relative_to(_managed_root()) for p in self._refused):
                fix = ("Chudware's own OpenFOAM fails too, so accurate airflow is not available "
                       "on this computer unless you install the v2412 package from openfoam.com; "
                       "run_cfd_flow still works.")
            else:
                from services.installer.tool_setup import not_ready

                fix = (not_ready("OpenFOAM", "Chudware's setup does not install it on this system.")
                       + " Another way is to install the v2412 package from openfoam.com.")
            raise FoamError("simpleFoam", -1, f"{reason} (in {place}). {fix}")

    def _has(self, app: str) -> bool:
        """Whether the install in use has the program ``app``."""
        return True

    def with_program(self, app: str, purpose: str) -> "FoamRunner":
        """This runner, or one for another sound install, that has ``app``; ``purpose`` is what
        it solves, in the words of the refusal. This runner keeps its install."""
        self.require_sound()
        runner = self
        while not runner._has(app):
            other = copy.copy(runner)
            other._refused = {**runner._refused, runner._place(): f"it has no {app}"}
            other._sound = other._checked = False
            try:
                other.require_sound()
            except FoamError:
                raise MissingSolver(app, f"This OpenFOAM ({self._place()}) has no solver for {purpose}. "
                                    "Update Chudware to get one that has it, or install the v2412 "
                                    "package from openfoam.com.") from None
            runner = other
        return runner

    def _check(self) -> None:
        """Run the exact-flow check, unless this very library passed it before."""
        from services.paths import appdata_root
        from services.sim.foam_check import check_build

        passed = appdata_root() / "openfoam-checked.txt"
        key = self._build_key()
        try:
            if key is not None and key in passed.read_text(encoding="utf-8").splitlines():
                return
        except (OSError, ValueError):
            pass
        check_build(self.run)
        if key is not None:
            try:
                passed.parent.mkdir(parents=True, exist_ok=True)
                with open(passed, "a", encoding="utf-8") as out:
                    out.write(key + "\n")
            except OSError:
                pass                            # only costs the next run a few seconds

    # -- shared helper: pump a Popen's output to on_line, keep a tail for errors --
    @staticmethod
    def _pump(proc: "subprocess.Popen[str]", app: str, on_line: OnLine,
              timeout: Optional[float]) -> None:
        tail: List[str] = []
        reader_errors: List[str] = []
        fatal_lines: List[str] = []

        def reader() -> None:
            assert proc.stdout is not None
            try:
                for raw in proc.stdout:
                    line = raw.rstrip("\n")
                    tail.append(line)
                    if len(tail) > 40:
                        tail.pop(0)
                    upper = line.upper()
                    if ("FOAM FATAL" in upper or
                            ("FLOATING POINT EXCEPTION" in upper and "TRAPPING" not in upper) or
                            "SEGMENTATION FAULT" in upper):
                        fatal_lines.append(line)
                    if on_line is not None:
                        try:
                            on_line(line)
                        except Exception:
                            pass  # progress callbacks must never kill the solver
            except Exception as exc:
                reader_errors.append(str(exc))

        t = threading.Thread(target=reader, daemon=True)
        t.start()
        try:
            proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            if os.name == "posix":
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except (OSError, ProcessLookupError):
                    proc.kill()
            else:
                proc.kill()
            proc.wait()
            t.join(timeout=5)
            raise FoamError(app, -1, "timed out")
        t.join(timeout=5)
        if t.is_alive():
            raise FoamError(app, -1, "output reader did not finish")
        if reader_errors:
            raise FoamError(app, -1, "output reader failed: " + reader_errors[-1])
        if proc.returncode != 0 or fatal_lines:
            code = proc.returncode if proc.returncode not in (None, 0) else -1
            if any("FLOATING POINT EXCEPTION" in line.upper() for line in fatal_lines):
                raise FoamError(app, code, "the solution became unstable and blew up, so there is "
                                "no result; try another preset, or use run_cfd_flow")
            raise FoamError(app, code, "\n".join(tail[-12:]))


# --------------------------------------------------------------------------- WSL


def _win_drives_prefix(win_path: str) -> str:
    """Translate ``C:\\a\\b`` -> ``/mnt/c/a/b`` (fallback if wslpath is unavailable)."""
    p = win_path.replace("\\", "/")
    if len(p) >= 2 and p[1] == ":":
        return f"/mnt/{p[0].lower()}{p[2:]}"
    return p


class WslRunner(FoamRunner):
    """Run OpenFOAM inside a WSL2 distro.  Case dirs live on the Windows FS (``/mnt/...``)."""

    kind = "wsl"

    # Probed once, then cached.  bashrc differs by install (ESI vs Foundation vs version).
    _BASHRC_GLOBS = (
        "/usr/lib/openfoam/openfoam*/etc/bashrc",   # ESI apt (openfoam2412-default)
        "/opt/openfoam*/etc/bashrc",                # ESI tarball / older
        "/opt/OpenFOAM-*/etc/bashrc",               # Foundation tarball
    )

    def __init__(self, distro: Optional[str] = None):
        self.distro = distro            # None => default distro
        self._checked = False
        self._ok = False
        self._bashrc = ""
        self._refused = {}

    def _place(self) -> str:
        return f"WSL {self._bashrc}"

    # -- low-level: build a `wsl ... bash -lc` argv --
    def _wsl_argv(self, bash_cmd: str) -> List[str]:
        argv = ["wsl"]
        if self.distro:
            argv += ["-d", self.distro]
        argv += ["-e", "bash", "-lc", bash_cmd]
        return argv

    def _sourced(self, body: str) -> str:
        """Wrap a shell body so the OpenFOAM environment is sourced first."""
        return f"source {self._bashrc} >/dev/null 2>&1; {body}"

    def _has(self, app: str) -> bool:
        return subprocess.run(self._wsl_argv(self._sourced(f"which {shlex.quote(app)}")),
                              capture_output=True, timeout=30).returncode == 0

    def available(self) -> bool:
        if self._checked:
            return self._ok
        self._checked, self._ok = True, False
        if shutil.which("wsl") is None:
            return False
        # locate a bashrc
        find = ("for g in /usr/lib/openfoam/openfoam*/etc/bashrc "
                "/opt/openfoam*/etc/bashrc /opt/OpenFOAM-*/etc/bashrc; do "
                "[ -f \"$g\" ] && { echo \"$g\"; break; }; done")
        try:
            r = subprocess.run(self._wsl_argv(find), capture_output=True,
                               encoding="utf-8", errors="replace", timeout=30)
        except Exception:
            return False
        bashrc = (r.stdout or "").strip().splitlines()
        if not bashrc:
            return False
        self._bashrc = bashrc[0]
        if self._place() in self._refused:
            return False
        # confirm simpleFoam resolves once sourced, capture version
        probe = self._sourced("which simpleFoam >/dev/null 2>&1 && echo $WM_PROJECT_VERSION")
        try:
            r = subprocess.run(self._wsl_argv(probe), capture_output=True,
                               encoding="utf-8", errors="replace", timeout=30)
        except Exception:
            return False
        out = (r.stdout or "").strip().splitlines()
        if r.returncode == 0 and out:
            self._ok = True
            self.version_str = f"OpenFOAM {out[-1]} (WSL)"
        return self._ok

    def to_case_path(self, win_path: str) -> str:
        """Windows path -> WSL path via ``wslpath`` (fallback to /mnt heuristic)."""
        try:
            quoted = shlex.quote(win_path)
            r = subprocess.run(self._wsl_argv(f"wslpath -u {quoted}"),
                               capture_output=True, encoding="utf-8", errors="replace", timeout=20)
            p = (r.stdout or "").strip()
            if p:
                return p
        except Exception:
            pass
        return _win_drives_prefix(win_path)

    def run(self, case_dir: str, app: str, args: Optional[List[str]] = None,
            on_line: OnLine = None, np: int = 1, timeout: Optional[float] = None) -> None:
        if not self.available():
            raise FoamError(app, -1, "no OpenFOAM in WSL")
        args = args or []
        wsl_case = self.to_case_path(case_dir)
        app_argv = [app, *args]
        if np > 1:
            app_argv = ["mpirun", "-np", str(np), app, "-parallel", *args]
        cmd = f"cd {shlex.quote(wsl_case)} && {shlex.join(app_argv)}"
        try:
            proc = subprocess.Popen(
                self._wsl_argv(self._sourced(cmd)),
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                encoding="utf-8", errors="replace", bufsize=1,
            )
        except OSError as exc:
            raise FoamError(app, -1, str(exc)) from exc
        self._pump(proc, app, on_line, timeout)


# --------------------------------------------------------------------------- linux

_MANAGED_PROJECT = "OpenFOAM-v2412"


def _managed_root() -> Path:
    """Where setup unpacks OpenFOAM and the libraries it needs."""
    return tools_root() / "openfoam"


class LinuxRunner(FoamRunner):
    """Run OpenFOAM natively on a Linux/posix host — strictly as subprocesses.

    Detection (no root needed, cached after the first probe):

      1. ``CHUDWARE_OPENFOAM`` env var: an install root holding ``etc/bashrc``.
      2. The build that Chudware's setup unpacked into its tools folder.
      3. Already-sourced environment: ``simpleFoam`` resolvable on PATH.
      4. Well-known roots, system and user-space::

            /usr/lib/openfoam/openfoam*   /opt/openfoam*   /opt/OpenFOAM-*
            ~/OpenFOAM/OpenFOAM-*         ~/openfoam*      ~/.local/openfoam*
            ~/.local/share/mamba/envs/*   ~/micromamba/envs/*   ~/.local/share/micromamba/envs/*
            ~/.conda/envs/*               ~/miniconda3/envs/*   ~/mambaforge/envs/*

    Every utility is launched as ``bash -c "source <bashrc>; cd <case> && app"`` (or
    directly when the environment is pre-sourced).  Nothing is linked or imported.

    A build that fails the exact-flow check is skipped for the next one found.
    """

    kind = "linux"

    def __init__(self, root: Optional[str] = None):
        self._root = root           # explicit install root (tests / CHUDWARE_OPENFOAM)
        self._checked = False
        self._ok = False
        self._bashrc = ""           # "" => rely on the already-sourced PATH
        self._refused = {}

    @staticmethod
    def _bashrc_candidates(root: Optional[str] = None) -> List[Path]:
        if root:
            r = Path(root).expanduser()
            return [r / "etc" / "bashrc", *sorted(r.glob("OpenFOAM-*/etc/bashrc"))]
        home = Path.home()
        cands: List[Path] = []
        globs = (
            "/usr/lib/openfoam/openfoam*/etc/bashrc",
            "/opt/openfoam*/etc/bashrc",
            "/opt/OpenFOAM-*/etc/bashrc",
        )
        for g in globs:
            cands += sorted(Path("/").glob(g.lstrip("/")))
        for rel in ("OpenFOAM/OpenFOAM-*", "openfoam*", ".local/openfoam*",
                    ".local/share/mamba/envs/*", "micromamba/envs/*",
                    ".local/share/micromamba/envs/*", ".conda/envs/*",
                    "miniconda3/envs/*", "mambaforge/envs/*"):
            for d in sorted(home.glob(rel)):
                b = d / "etc" / "bashrc"
                if b.is_file():
                    cands.append(b)
        return [c for c in cands if c.is_file()]

    def _probe(self, bashrc: str) -> Optional[str]:
        """Return the version string if ``simpleFoam`` resolves with this bashrc ('' = PATH)."""
        pre = f"source {shlex.quote(bashrc)} >/dev/null 2>&1; " if bashrc else ""
        cmd = pre + "command -v simpleFoam >/dev/null 2>&1 && echo ${WM_PROJECT_VERSION:-unknown}"
        try:
            r = subprocess.run(["bash", "-c", cmd], capture_output=True, env=outside_env(),
                               encoding="utf-8", errors="replace", timeout=30)
        except Exception:
            return None
        out = (r.stdout or "").strip().splitlines()
        if r.returncode == 0 and out:
            return out[-1]
        return None

    def _installs(self) -> List[str]:
        """Every install to try, best first; "" is the environment this process already has."""
        root = self._root or os.environ.get("CHUDWARE_OPENFOAM")
        # A missing file must not be tried: sourcing it fails silently, and whatever is on PATH
        # would be reported under its name.
        found = [str(b) for b in self._bashrc_candidates(root) if b.is_file()] if root else []
        if self._root is None:
            managed = _managed_root() / _MANAGED_PROJECT / "etc" / "bashrc"
            found += [str(managed)] if managed.is_file() else []
            found += [""] if shutil.which("simpleFoam") is not None else []
            found += [str(b) for b in self._bashrc_candidates()]
        return list(dict.fromkeys(found))

    def available(self) -> bool:
        if self._checked:
            return self._ok
        self._checked, self._ok = True, False
        if os.name != "posix" or shutil.which("bash") is None:
            return False
        for bashrc in self._installs():
            if (bashrc or "PATH") in self._refused:
                continue
            ver = self._probe(bashrc)
            if ver is not None:
                self._ok, self._bashrc = True, bashrc
                self.version_str = f"OpenFOAM {ver} (linux{', ' + bashrc if bashrc else ''})"
                return True
        return False

    def _place(self) -> str:
        return self._bashrc or "PATH"

    def _build_key(self) -> Optional[str]:
        done = subprocess.run(["bash", "-c", self._setup() + 'echo "$FOAM_LIBBIN"'],
                              capture_output=True, env=outside_env(), encoding="utf-8", errors="replace", timeout=30)
        return _library_key(Path((done.stdout or "").strip() or "/nonexistent"))

    def _has(self, app: str) -> bool:
        # Beside simpleFoam: a program of the same name elsewhere on PATH is another install's.
        beside = f'test -x "$(dirname "$(command -v simpleFoam)")"/{shlex.quote(app)}'
        return subprocess.run(["bash", "-c", self._setup() + beside], env=outside_env(), timeout=30).returncode == 0

    def _setup(self) -> str:
        """Shell text that puts this install in the environment."""
        return f"source {shlex.quote(self._bashrc)} >/dev/null 2>&1; " if self._bashrc else ""

    def to_case_path(self, path: str) -> str:
        return path                 # native posix: no translation

    def run(self, case_dir: str, app: str, args: Optional[List[str]] = None,
            on_line: OnLine = None, np: int = 1, timeout: Optional[float] = None) -> None:
        if not self.available():
            raise FoamError(app, -1, "no OpenFOAM on this Linux host")
        args = args or []
        app_argv = [app, *args]
        if np > 1:
            app_argv = ["mpirun", "-np", str(np), app, "-parallel", *args]
        # A full /dev/shm kills Open MPI with a bus error: keep its shared files in the case.
        shared = "".join(f"export OMPI_MCA_btl_{name}_backing_directory={shlex.quote(case_dir)}; "
                         for name in ("vader", "sm")) if np > 1 else ""
        body = f"{self._setup()}{shared}cd {shlex.quote(case_dir)} && {shlex.join(app_argv)}"
        try:
            proc = subprocess.Popen(
                child_memory.disposable_argv(["bash", "-c", body]),
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=outside_env(),
                encoding="utf-8", errors="replace", bufsize=1, start_new_session=True,
            )
        except OSError as exc:
            raise FoamError(app, -1, str(exc)) from exc
        self._pump(proc, app, on_line, timeout)


# --------------------------------------------------------------------------- native


class NativeRunner(FoamRunner):
    """Run a native-Windows OpenFOAM build (blueCFD-Core, ESI/MinGW port).

    blueCFD ships its executables under ``<root>/OpenFOAM-<ver>/platforms/<arch>/bin`` and a
    MinGW runtime under ``<root>/mingw64/bin``.  We replicate the environment its ``setvars``
    script would set (``WM_PROJECT_DIR`` + PATH) in the child process, so we can call the
    ``.exe`` directly with ``cwd=case_dir`` instead of launching its interactive shell.
    """

    kind = "native"

    def __init__(self, root: Optional[str] = None):
        self._root = root
        self._checked = False
        self._ok = False
        self._bin_dirs: List[str] = []
        self._proj_dir = ""
        self._refused = {}

    def _place(self) -> str:
        return self._proj_dir

    @staticmethod
    def _candidate_roots() -> List[Path]:
        roots: List[Path] = []
        here = Path(__file__).resolve()
        # repo third_party/openfoam (vendored)
        for up in here.parents:
            cand = up / "third_party" / "openfoam"
            if cand.exists():
                roots.append(cand)
                break
        env = os.environ.get("CHUDWARE_OPENFOAM")
        if env:
            roots.append(Path(env))
        for base in (r"C:\Program Files", r"C:\\"):
            b = Path(base)
            if b.exists():
                roots += sorted(b.glob("blueCFD-Core*"))
        roots.append(_managed_root())
        return roots

    def _discover(self) -> bool:
        roots = [Path(self._root)] if self._root else self._candidate_roots()
        for root in roots:
            if not root.exists():
                continue
            # blueCFD nests an OpenFOAM-<ver> dir; vendored layouts may be flatter.
            proj_dirs = sorted(root.glob("OpenFOAM-*")) or [root]
            for proj in proj_dirs:
                if str(proj) in self._refused:
                    continue
                exes = list(proj.glob("platforms/*/bin/simpleFoam.exe"))
                if not exes:
                    exes = list(proj.glob("**/bin/simpleFoam.exe"))
                if exes:
                    bindir = exes[0].parent
                    mingw = list(root.glob("**/mingw64/bin")) + list(root.glob("**/usr/bin"))
                    self._proj_dir = str(proj)
                    self._bin_dirs = [str(bindir)] + [str(m) for m in mingw]
                    return True
        return False

    def _build_key(self) -> Optional[str]:
        folder = Path(self._bin_dirs[0]) if self._bin_dirs else Path()
        return _library_key(folder) or _library_key(folder.parent / "lib")

    def _has(self, app: str) -> bool:
        return (Path(self._bin_dirs[0]) / f"{app}.exe").is_file()

    def _child_env(self) -> dict:
        env = dict(os.environ)
        env["WM_PROJECT_DIR"] = self._proj_dir
        env["PATH"] = os.pathsep.join(self._bin_dirs + [env.get("PATH", "")])
        return env

    def available(self) -> bool:
        if self._checked:
            return self._ok
        self._checked, self._ok = True, False
        if os.name != "nt":
            return False
        if not self._discover():
            return False
        self._ok = True
        ver = Path(self._proj_dir).name.replace("OpenFOAM-", "")
        self.version_str = f"OpenFOAM {ver} (native)"
        return True

    def to_case_path(self, win_path: str) -> str:
        return win_path        # native: no translation

    def run(self, case_dir: str, app: str, args: Optional[List[str]] = None,
            on_line: OnLine = None, np: int = 1, timeout: Optional[float] = None) -> None:
        if not self.available():
            raise FoamError(app, -1, "no native OpenFOAM")
        args = args or []
        # Windows resolves a bare command before the child's PATH takes
        # effect. Use the detected installation even when the parent has a
        # different OpenFOAM release (or none) on PATH.
        def installed(name: str) -> Optional[str]:
            return next((str(path.resolve()) for folder in self._bin_dirs
                         if (path := Path(folder) / name).is_file()), None)

        name = app if app.lower().endswith(".exe") else app + ".exe"
        exe = installed(name)
        if not exe:
            raise FoamError(app, -1, f"{name} missing from {self._proj_dir}")
        if np > 1:
            # The official Windows build brings Microsoft's mpiexec; blueCFD has an mpirun.
            launcher = (shutil.which("mpiexec.exe", path=os.pathsep.join(self._bin_dirs))
                        or installed("mpirun.exe"))
            if not launcher:
                raise FoamError(app, -1, "no OpenFOAM MPI launcher found")
            argv = [launcher, "-n", str(np), exe, "-parallel", *args]
        else:
            argv = [exe, *args]
        try:
            proc = subprocess.Popen(
                argv, cwd=case_dir, env=self._child_env(),
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                encoding="utf-8", errors="replace", bufsize=1,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
            )
        except OSError as exc:
            raise FoamError(app, -1, str(exc)) from exc
        self._pump(proc, app, on_line, timeout)


# --------------------------------------------------------------------------- selection

_CACHED: Optional[FoamRunner] = None
_CACHE_SET = False


def get_runner(prefer: str = "native") -> Optional[FoamRunner]:
    """Return the best available runner, or ``None`` if no OpenFOAM.

    Windows: native blueCFD preferred, WSL fallback.  Linux/posix: :class:`LinuxRunner`.
    Cached after the first call.  ``prefer="wsl"`` flips the Windows order (tests / overrides).
    """
    global _CACHED, _CACHE_SET
    if _CACHE_SET:
        return _CACHED
    if os.name == "posix":
        order: List[FoamRunner] = [LinuxRunner()]
    else:
        native = NativeRunner()
        wsl = WslRunner()
        order = [native, wsl] if prefer != "wsl" else [wsl, native]
    chosen: Optional[FoamRunner] = None
    for r in order:
        try:
            if r.available():
                chosen = r
                break
        except Exception:
            continue
    _CACHED = chosen
    _CACHE_SET = chosen is not None  # setup may still be installing it
    return chosen


def capabilities() -> dict:
    """Capability summary for the ``sim_caps`` RPC (host gates the solver selector on this)."""
    r = get_runner()
    return {
        "lbm": True,
        "openfoam": r is not None,
        "openfoam_kind": r.kind if r else None,
        "openfoam_version": r.version() if r else "",
    }


def reset_cache() -> None:
    """Drop the cached runner (tests / after provisioning a new install)."""
    global _CACHED, _CACHE_SET
    _CACHED = None
    _CACHE_SET = False
