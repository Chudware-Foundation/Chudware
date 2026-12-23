"""openEMS run as a separate program: XML case files in, probe and field files out.

openEMS (https://openems.de, GPL-3.0-or-later) is a finite-difference time-domain solver for
Maxwell's equations. Chudware writes the case, starts the ``openEMS`` command and reads the text
and VTK files it leaves; none of its code is imported or linked (contracts/licenses.md).

:class:`Case` holds one simulation. Lengths are millimetres, time dependence is exp(+jwt).
"""
from __future__ import annotations

import atexit
import contextlib
import functools
import math
import os
import re
import shutil
import signal
import subprocess
import tempfile
import threading
import time
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Optional, Sequence

import numpy as np

C0 = 299_792_458.0
EPS0 = 8.8541878128e-12
ETA0 = 376.730313668
COPPER_S_PER_M = 5.8e7
UNIT = 1e-3
#: About 100 bytes a cell; refusing here keeps a mistyped size from filling the memory.
MAX_CELLS = 20_000_000
PML_CELLS = 8
MISSING = "openEMS, the full-wave solver, is not installed on this computer"


class OpenEmsError(RuntimeError):
    """openEMS is missing, refused a case or did not finish it."""


_caller = threading.local()


@contextlib.contextmanager
def cancellable(progress: dict):
    """While openEMS runs on this thread, keep its process id in ``progress["solver_pid"]``, which is what
    ``sim_cancel`` ends."""
    _caller.progress = progress
    try:
        yield
    finally:
        del _caller.progress


def find() -> Optional[str]:
    """The ``openEMS`` program: ``CHUDWARE_OPENEMS`` (its folder or file), PATH, or where
    ``tools/provision_em.py`` puts it."""
    name = "openEMS.exe" if os.name == "nt" else "openEMS"
    given = os.environ.get("CHUDWARE_OPENEMS")
    if given:
        base = Path(given).expanduser()
        for path in (base, base / name, base / "bin" / name):
            if path.is_file():
                return str(path)
        return None
    found = shutil.which("openEMS")
    if found:
        return found
    for base in (Path.home() / "opt" / "openEMS", Path.home() / ".local" / "opt" / "openEMS"):
        if (base / "bin" / name).is_file():
            return str(base / "bin" / name)
    return None


def _environment() -> dict:
    """Ours without ``LD_LIBRARY_PATH``, which would put another copy's libraries before the program's
    own; openEMS's launcher script clears it too."""
    return {k: v for k, v in os.environ.items() if k != "LD_LIBRARY_PATH"}


@functools.lru_cache(maxsize=4)
def _version(program: str) -> Optional[str]:
    try:
        run = subprocess.run([program, "--help"], capture_output=True, encoding="utf-8",
                             errors="replace", timeout=30, stdin=subprocess.DEVNULL, env=_environment())
    except (OSError, subprocess.SubprocessError):
        return None
    match = re.search(r"version\s+(v?[0-9][^\s]*)", run.stdout + run.stderr)
    return match[1] if match else None


def status() -> dict:
    """``{installed, version, detail}``; never raises."""
    program = find()
    if program is None:
        from services.installer import tool_setup
        return {"installed": False, "version": None, "detail": tool_setup.not_ready(
            "openEMS", MISSING + ". Chudware sets it up on Windows; there is no ready-made Linux "
            "build yet.", "CHUDWARE_OPENEMS")}
    version = _version(program)
    if version is None:
        return {"installed": False, "version": None, "detail": f"{program} does not start"}
    return {"installed": True, "version": version, "detail": program}


def threads() -> int:
    given = os.environ.get("CHUDWARE_OPENEMS_THREADS", "")
    return int(given) if given.isdigit() and int(given) else max(1, min(8, (os.cpu_count() or 2) // 2))


def graded_lines(anchors: Sequence[float], sizes: Sequence[float], coarsest: float,
                 growth: float = 0.3) -> np.ndarray:
    """Mesh lines through every anchor. Cells are ``sizes[i]`` at anchor i and grow with distance
    from it by ``growth`` until ``coarsest``."""
    order = np.argsort(anchors)
    at, size = np.asarray(anchors, float)[order], np.minimum(np.asarray(sizes, float)[order], coarsest)
    lines = [at[0]]
    for a, b in zip(at, at[1:]):
        if b - a < 1e-9:
            continue
        x = np.linspace(a, b, 401)
        h = np.minimum(coarsest, (size[:, None] + growth * np.abs(x - at[:, None])).min(0))
        need = np.concatenate([[0.0], np.cumsum((1 / h[1:] + 1 / h[:-1]) / 2 * np.diff(x))])
        count = max(1, math.ceil(need[-1] - 1e-6))
        lines += list(np.interp(np.arange(1, count) * need[-1] / count, need, x)) + [b]
    return np.asarray(lines)


class Case:
    """One openEMS simulation."""

    def __init__(self, centre_hz: float, half_band_hz: float, boundaries: Sequence[str],
                 end_db: float = -50.0, max_steps: int = 400_000, background_er: float = 1.0):
        self.centre_hz, self.half_band_hz = float(centre_hz), float(half_band_hz)
        self.boundaries = list(boundaries)  # xmin xmax ymin ymax zmin zmax: PEC, PMC, MUR or PML_8
        self.end_db, self.max_steps = float(end_db), int(max_steps)
        self.background_er = float(background_er)
        self.lines: list[np.ndarray] = [np.empty(0)] * 3
        self.surface: Optional[tuple] = None
        self._properties = ET.Element("Properties")

    # ---------------------------------------------------------------- materials and shapes

    def _property(self, tag: str, name: str, **attributes) -> ET.Element:
        node = ET.SubElement(self._properties, tag, Name=name,
                             **{k: v if isinstance(v, str) else repr(v) for k, v in attributes.items()})
        ET.SubElement(node, "Primitives")
        return node

    def metal(self, name: str) -> ET.Element:
        """A perfect conductor."""
        return self._property("Metal", name)

    def sheet(self, name: str, thickness_mm: float, conductivity: float = COPPER_S_PER_M) -> ET.Element:
        """Smooth metal foil with its resistance and skin effect; for flat shapes only."""
        return self._property("ConductingSheet", name, Conductivity=float(conductivity),
                              Thickness=float(thickness_mm) * UNIT)

    def dielectric(self, name: str, er: float, conductivity: float = 0.0) -> ET.Element:
        node = self._property("Material", name, Isotropy="1")
        ET.SubElement(node, "Property", Epsilon=repr(float(er)), Mue="1",
                      Kappa=repr(float(conductivity)), Sigma="0")
        return node

    @staticmethod
    def box(owner: ET.Element, lo: Sequence[float], hi: Sequence[float], priority: int = 0) -> None:
        shape = ET.SubElement(owner.find("Primitives"), "Box", Priority=str(priority))
        for tag, point in (("P1", lo), ("P2", hi)):
            ET.SubElement(shape, tag, **{k: repr(float(v)) for k, v in zip("XYZ", point)})

    @staticmethod
    def polygon(owner: ET.Element, points: Sequence[Sequence[float]], z: float, priority: int = 0) -> None:
        """A flat polygon at height ``z``."""
        shape = ET.SubElement(owner.find("Primitives"), "Polygon", Priority=str(priority), NormDir="2",
                              Elevation=repr(float(z)), QtyVertices=str(len(points)))
        for x, y in points:
            ET.SubElement(shape, "Vertex", X1=repr(float(x)), X2=repr(float(y)))

    @staticmethod
    def stl(owner: ET.Element, path: str, priority: int = 0) -> None:
        ET.SubElement(owner.find("Primitives"), "PolyhedronReader", Priority=str(priority),
                      FileName=str(Path(path).resolve()), FileType="STL")

    # ---------------------------------------------------------------- sources and probes

    def excite(self, name: str, lo, hi, field: Sequence[float], weight: Optional[Sequence[str]] = None,
               origin: Optional[Sequence[float]] = None, delay_s: float = 0.0) -> None:
        """Add ``field`` (V/m) to E in a box, optionally shaped by three functions of x, y, z."""
        node = self._property("Excitation", name, Number="0", Enabled="1", Type="0", Delay=float(delay_s),
                              Excite=",".join(repr(float(v)) for v in field), PropDir="0,0,0")
        if weight:
            ET.SubElement(node, "Weight", **dict(zip("XYZ", weight)))
        if origin:
            ET.SubElement(node, "WeightOrigin", **{k: repr(float(v)) for k, v in zip("XYZ", origin)})
        self.box(node, lo, hi)

    def probe(self, name: str, kind: int, lo, hi, normal: int = -1, sign: float = 1.0,
              mode: Optional[Sequence[str]] = None, origin: Optional[Sequence[float]] = None) -> None:
        """``kind``: 0 voltage along a line, 1 current through a face, 10 and 11 the E and H
        amplitude of a waveguide ``mode``."""
        node = self._property("ProbeBox", name, Number="0", Type=str(kind), Weight=float(sign),
                              NormDir=str(normal))
        if mode:
            ET.SubElement(node, "ModeFunction", **dict(zip("XYZ", mode)))
        if origin:
            ET.SubElement(node, "ModeOrigin", **{k: repr(float(v)) for k, v in zip("XYZ", origin)})
        self.box(node, lo, hi)

    def lumped_port(self, name: str, lo, hi, ohm: float, drive: float = 1.0, delay_s: float = 0.0) -> None:
        """A resistor from ``lo`` up to ``hi`` along z, with a source across it when ``drive``."""
        self.box(self._property("LumpedElement", f"{name}_r", Direction="2", Caps="1", R=float(ohm)),
                 lo, hi, 5)
        if drive:
            self.excite(f"{name}_e", lo, hi, (0, 0, -float(drive)), delay_s=delay_s)
        middle = [(a + b) / 2 for a, b in zip(lo, hi)]
        self.probe(f"{name}_u", 0, (*middle[:2], lo[2]), (*middle[:2], hi[2]), sign=-1.0)
        self.probe(f"{name}_i", 1, (*lo[:2], middle[2]), (*hi[:2], middle[2]), normal=2)

    def record_surface(self, lo, hi, hz: Sequence[float]) -> None:
        """Keep E and H on a closed box round everything that radiates, for :func:`far_field`."""
        self.surface = (list(lo), list(hi), [int(round(f)) for f in hz])
        for name, kind in (("surface_e", 10), ("surface_h", 11)):
            node = self._property("DumpBox", name, Number="0", Type="0", Weight="1", NormDir="-1",
                                  DumpType=str(kind), DumpMode="1", FileType="0")
            ET.SubElement(node, "FD_Samples").text = ",".join(map(str, self.surface[2]))
            for axis in range(3):
                for value in (lo[axis], hi[axis]):
                    a, b = list(lo), list(hi)
                    a[axis] = b[axis] = value
                    self.box(node, a, b)

    # ---------------------------------------------------------------- run

    @property
    def cells(self) -> int:
        return math.prod(len(axis) for axis in self.lines)

    def write(self, path: Path) -> None:
        root = ET.Element("openEMS")
        fdtd = ET.SubElement(root, "FDTD", NumberOfTimesteps=str(self.max_steps),
                             endCriteria=repr(10 ** (self.end_db / 10)),
                             f_max=repr(self.centre_hz + self.half_band_hz))
        ET.SubElement(fdtd, "Excitation", Type="0", f0=repr(self.centre_hz), fc=repr(self.half_band_hz))
        ET.SubElement(fdtd, "BoundaryCond", **{
            side: kind for side, kind in zip(("xmin", "xmax", "ymin", "ymax", "zmin", "zmax"), self.boundaries)})
        space = ET.SubElement(root, "ContinuousStructure", CoordSystem="0")
        grid = ET.SubElement(space, "RectilinearGrid", DeltaUnit=repr(UNIT), CoordSystem="0")
        for name, axis in zip("XYZ", self.lines):
            ET.SubElement(grid, f"{name}Lines", Qty=str(len(axis))).text = ",".join(repr(float(v)) for v in axis)
        ET.SubElement(space, "BackgroundMaterial", Epsilon=repr(self.background_er), Mue="1", Kappa="0", Sigma="0")
        space.append(self._properties)
        ET.ElementTree(root).write(path, encoding="utf-8", xml_declaration=True)

    def run(self, timeout_s: float = 1800.0) -> "Run":
        program = find()
        if program is None:
            raise OpenEmsError(status()["detail"])
        if any(len(axis) < 2 or np.any(np.diff(axis) <= 0) for axis in self.lines):
            raise OpenEmsError("the mesh needs at least two rising lines on each axis")
        if self.cells > MAX_CELLS:
            raise OpenEmsError(f"the model needs {self.cells / 1e6:.0f} million cells; "
                               f"the limit is {MAX_CELLS // 1_000_000} million")
        with tempfile.TemporaryDirectory(prefix="chudware_em_") as folder:
            self.write(Path(folder) / "case.xml")
            log, begun = Path(folder) / "log.txt", time.monotonic()
            with open(log, "wb") as out:
                try:
                    solver = subprocess.Popen(
                        [program, "case.xml", "--engine=multithreaded", f"--numThreads={threads()}",
                         "--exact-endcriteria"], cwd=folder, stdin=subprocess.DEVNULL, stdout=out,
                        stderr=subprocess.STDOUT, env=_environment(),
                        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                    def stop():
                        solver.kill()
                        solver.wait()

                    atexit.register(stop)  # a run handed to a background job must not outlive us
                    out.close()  # Windows cannot delete the folder while the log is open here
                    progress = getattr(_caller, "progress", {})
                    progress["solver_pid"] = solver.pid
                    try:
                        code = solver.wait(timeout_s)
                    finally:
                        progress.pop("solver_pid", None)
                        stop()
                        atexit.unregister(stop)
                except subprocess.TimeoutExpired:
                    raise OpenEmsError(f"openEMS did not finish {self.cells / 1e6:.1f} million cells "
                                       f"in {timeout_s:.0f} s") from None
                except OSError as exc:
                    raise OpenEmsError(f"openEMS did not start: {exc}") from exc
            text = log.read_text(encoding="utf-8", errors="replace")
            if code in (-signal.SIGTERM, signal.SIGTERM):  # what os.kill leaves on Linux, and on Windows
                raise OpenEmsError("the simulation was cancelled before it finished; there is no result")
            if code or "Time for" not in text:
                raise OpenEmsError(f"openEMS stopped with code {code}: {' '.join(text.split())[-400:]}")
            return Run(self, Path(folder), text, time.monotonic() - begun)


class Run:
    """What one finished simulation left behind, read before its folder is deleted."""

    def __init__(self, case: Case, folder: Path, log: str, seconds: float):
        self.case, self.log, self.seconds = case, log, seconds
        self.probes = {}
        for node in case._properties.iter("ProbeBox"):
            name = node.get("Name")
            try:
                data = np.loadtxt(folder / name, comments="%", ndmin=2)
            except (OSError, ValueError) as exc:
                raise OpenEmsError(f"openEMS left no usable record for {name}: {exc}") from exc
            if len(data) < 2 or not np.isfinite(data[:, :2]).all():
                raise OpenEmsError(f"openEMS returned invalid values for {name}")
            self.probes[name] = (data[:, 0], data[:, 1])
        steps = re.search(r"Time for (\d+) iterations", log)
        self.steps = int(steps[1])
        #: False when the fields had not died away: the spectra are then smeared.
        self.settled = "Max. number of timesteps was reached" not in log
        self.faces = _read_faces(folder, case.surface) if case.surface else None

    def warnings(self) -> list[str]:
        return [line.strip() for line in self.log.splitlines()
                if re.search(r"warning|unused", line, re.IGNORECASE)]

    def spectrum(self, name: str, hz) -> np.ndarray:
        """Single-sided spectrum of a probe, scaled like openEMS scales recorded fields."""
        t, value = self.probes[name]
        hz = np.atleast_1d(np.asarray(hz, float))
        return 2 * (t[1] - t[0]) * np.exp(-2j * np.pi * np.outer(hz, t)) @ value

    def port(self, name: str, hz) -> tuple[np.ndarray, np.ndarray]:
        """(voltage, current into the structure) at a port."""
        return self.spectrum(f"{name}_u", hz), self.spectrum(f"{name}_i", hz)


# ------------------------------------------------------------------------- far field


def _read_faces(folder: Path, surface: tuple) -> list[list[tuple]]:
    """For each frequency, six (axis, side, three coordinate arrays in m, E, H)."""
    from vtkmodules.util.numpy_support import vtk_to_numpy
    from vtkmodules.vtkCommonCore import vtkObject
    from vtkmodules.vtkIOXML import vtkXMLRectilinearGridReader

    def find(name: str, hz: float, part: str) -> Path:
        # The Linux build writes f=2450000000, the Windows one f=2450000000.000000.
        for path in folder.glob(f"{name}_f=*_{part}.vtr"):
            with contextlib.suppress(ValueError):
                if math.isclose(float(path.name[len(name) + 3:-len(part) - 5]), hz, rel_tol=1e-6):
                    return path
        raise ValueError("no such file")

    def read(path: Path):
        reader = vtkXMLRectilinearGridReader()
        reader.SetFileName(str(path))
        shown = vtkObject.GetGlobalWarningDisplay()
        vtkObject.GlobalWarningDisplayOff()  # a damaged file is reported below, in words
        try:
            reader.Update()
        finally:
            vtkObject.SetGlobalWarningDisplay(shown)
        grid = reader.GetOutput()
        axes = [vtk_to_numpy(c()).astype(float) for c in
                (grid.GetXCoordinates, grid.GetYCoordinates, grid.GetZCoordinates)]
        values = vtk_to_numpy(grid.GetPointData().GetArray(0)).astype(float)
        return axes, values.reshape(*(len(a) for a in axes[::-1]), 3).transpose(2, 1, 0, 3)

    out = []
    for hz in surface[2]:
        faces = []
        for index in range(6):
            field = []
            for name in ("surface_e", "surface_h"):
                try:
                    axes, size = read(find(f"{name}_{index}", hz, "abs"))
                    _, angle = read(find(f"{name}_{index}", hz, "arg"))
                except (AttributeError, ValueError) as exc:
                    raise OpenEmsError(f"openEMS left no usable field record {name}_{index} at {hz} Hz") from exc
                field.append(size * np.exp(1j * angle))
            faces.append((index // 2, index % 2, axes, *field))
        out.append(faces)
    return out


def far_field(faces: list[tuple], hz: float, step_deg: float = 3.0) -> dict:
    """Radiation from E and H on a closed box (Balanis, Antenna Theory, 12.2 and 12.10).

    ``radiated_w`` is the power flowing out through the box, ``sphere_w`` the same power summed
    over the far field; they differ by the error of the recording.
    """
    k = 2 * np.pi * hz / C0
    theta = np.radians(np.arange(0, 180 + step_deg / 2, step_deg))
    phi = np.radians(np.arange(0, 360, step_deg))
    t, p = (a.ravel() for a in np.meshgrid(theta, phi, indexing="ij"))
    ray = np.array([np.sin(t) * np.cos(p), np.sin(t) * np.sin(p), np.cos(t)])
    n_current, l_current = np.zeros((3, t.size), complex), np.zeros((3, t.size), complex)
    power = 0.0
    for axis, side, axes, e, h in faces:
        u, v = (a for a in range(3) if a != axis)
        normal = np.zeros(3)
        normal[axis] = 2 * side - 1

        def weights(x):
            step = np.diff(x)
            return (np.append(step, 0) + np.insert(step, 0, 0)) / 2

        e, h = e.squeeze(axis), h.squeeze(axis)
        area = np.outer(weights(axes[u]), weights(axes[v]))
        power += 0.5 * float((np.real(np.cross(e, h.conj())) @ normal * area).sum())
        along_u = np.exp(1j * k * np.outer(ray[u], axes[u]))
        along_v = np.exp(1j * k * np.outer(ray[v], axes[v]))
        shift = np.exp(1j * k * ray[axis] * axes[axis][0])
        for total, source in ((n_current, np.cross(normal, h)), (l_current, -np.cross(normal, e))):
            for c in range(3):
                total[c] += shift * ((along_u @ (source[..., c] * area)) * along_v).sum(1)
    to_theta = np.array([np.cos(t) * np.cos(p), np.cos(t) * np.sin(p), -np.sin(t)])
    to_phi = np.array([-np.sin(p), np.cos(p), np.zeros_like(p)])
    e_theta = (l_current * to_phi).sum(0) + ETA0 * (n_current * to_theta).sum(0)
    e_phi = (l_current * to_theta).sum(0) - ETA0 * (n_current * to_phi).sum(0)
    intensity = (k ** 2 / (32 * np.pi ** 2 * ETA0) * (abs(e_theta) ** 2 + abs(e_phi) ** 2)
                 ).reshape(theta.size, phi.size)
    ring = intensity.mean(1) * np.sin(theta) * 2 * np.pi
    sphere = float(((ring[1:] + ring[:-1]) / 2).sum() * (theta[1] - theta[0]))
    peak = np.unravel_index(int(intensity.argmax()), intensity.shape)
    return {"theta_deg": np.degrees(theta), "phi_deg": np.degrees(phi), "intensity": intensity,
            "radiated_w": power, "sphere_w": sphere,
            "directivity_dbi": 10 * math.log10(4 * np.pi * intensity[peak] / sphere),
            "peak_theta_deg": float(np.degrees(theta[peak[0]])), "peak_phi_deg": float(np.degrees(phi[peak[1]]))}
