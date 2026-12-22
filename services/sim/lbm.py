"""Result record and flow-direction helpers of the external-flow solvers.

The built-in wind tunnel itself is native: core/sim/tunnel_run.cpp and flow_run.cpp. The OpenFOAM
bridge (foam_case.py, foam_post.py) uses what is here, so both solvers turn the same angles into
the same flow direction (core/sim/flow_run.cpp, compose_flow_dir).
"""

from __future__ import annotations

import dataclasses
from typing import List, Optional, Tuple

import numpy as np
import trimesh


@dataclasses.dataclass
class FlowResult:
    """Physical results from a wind-tunnel run.

    All forces in Newtons, areas in mm², angles/coords in mm (world space).

    Slice arrays are 2D float32 velocity-magnitude fields in lattice-cell
    coordinates.  ``slice_transforms`` maps each slice to a 4×4 world
    transform (mm) so C19 can position quads.

    Streamlines are lists of (N,3) arrays of points (mm) + (N,) speed arrays (m/s).
    """
    drag_n:             float
    lift_n:             float
    cd:                 float
    frontal_area_mm2:   float
    reynolds_note:      str
    trace:              List[Tuple[int, float]]    # (step, window-mean drag_n)
    slices:             List[np.ndarray]           # [x_mid, y_mid, z_mid] 2D vmag arrays
    slice_transforms:   List[np.ndarray]           # 3 × (4,4) float64 world→lattice transforms
    streamline_points:  List[np.ndarray]           # list of (N,3) float32 WORLD mm coords
    streamline_speeds:  List[np.ndarray]           # list of (N,) float32 m/s
    diverged:           bool
    steps_run:          int

    # ── New aerodynamic outputs (serialised by worker.py) ──
    side_n:             float = 0.0   # side force (N), world side_dir
    cl:                 float = 0.0   # lift coefficient
    ld:                 float = 0.0   # lift/drag ratio (0 if |drag|<1e-9)
    reynolds:           float = 0.0   # physical Reynolds number U*L/nu
    ref_area_mm2:       float = 0.0   # area actually used for coefficients
    cp_min:             float = 0.0
    cp_max:             float = 0.0
    vmax_mps:           float = 0.0
    solver_notes:       List[str] = dataclasses.field(default_factory=list)

    # ── In-process overlay-packaging carriers (NOT serialised) ──
    # The forward transform maps world->domain:  p_domain = R @ p_world + offset  (mm).
    transform_R:        Optional[np.ndarray] = None   # (3,3) float64
    transform_offset:   Optional[np.ndarray] = None   # (3,)  float64 (mm)
    voxel_mm:           float = 0.0
    rho_grid:           Optional[np.ndarray] = None    # (Nx,Ny,Nz) float32 lattice density
    vmag_grid_mps:      Optional[np.ndarray] = None    # (Nx,Ny,Nz) float32 speed (m/s)
    solid_mask:         Optional[np.ndarray] = None    # (Nx,Ny,Nz) bool
    u_lat:              float = 0.0                     # lattice inlet speed
    # Slice geometry already converted to WORLD coords, as grid polylines.
    slice_world_polys:  List[np.ndarray] = dataclasses.field(default_factory=list)  # (N,3) mm
    slice_world_speeds: List[np.ndarray] = dataclasses.field(default_factory=list)  # (N,) m/s

    # Optional pre-packaged overlay AICM path.  The LBM solver leaves this None and the worker
    # packages an overlay from the lattice carriers above; the OpenFOAM bridge (which has no
    # lattice) instead writes its own overlay and sets this so the worker uses it directly.
    overlay_path:       Optional[str] = None
    # Scalar fields available in `overlay_path` (e.g. ["pressure_cp","velocity"] for aero or
    # ["temperature","velocity"] for thermal).  Empty -> the worker derives the LBM defaults.
    scalar_fields:      List[str] = dataclasses.field(default_factory=list)
    converged:           bool = False
    residual:            float = -1.0   # relative drift between half-window mean drag
    mass_imbalance:      float = -1.0


def _rotation_align_to_x(dir_vec: np.ndarray) -> np.ndarray:
    """Return a 3x3 rotation R such that R @ dir_vec == +X (dir_vec assumed unit)."""
    x_axis = np.array([1.0, 0.0, 0.0])
    axis = np.cross(dir_vec, x_axis)
    norm = np.linalg.norm(axis)
    if norm < 1e-10:
        if np.dot(dir_vec, x_axis) > 0:
            return np.eye(3)
        # Anti-parallel: 180 deg about Y
        return trimesh.transformations.rotation_matrix(np.pi, [0, 1, 0])[:3, :3]
    axis /= norm
    angle = np.arccos(np.clip(np.dot(dir_vec, x_axis), -1.0, 1.0))
    return trimesh.transformations.rotation_matrix(angle, axis)[:3, :3]


def _align_to_x(mesh: trimesh.Trimesh, dir_vec: np.ndarray) -> Tuple[trimesh.Trimesh, np.ndarray]:
    """Rotate mesh so that dir_vec aligns with +X axis.

    Returns (rotated_mesh, R) where R is the 3x3 rotation applied (R @ dir_vec == +X).
    """
    R = _rotation_align_to_x(np.asarray(dir_vec, dtype=np.float64))
    mesh = mesh.copy()
    T = np.eye(4)
    T[:3, :3] = R
    mesh.apply_transform(T)
    return mesh, R


def _compose_flow_dir(base: np.ndarray, aoa_deg: float, sideslip_deg: float) -> np.ndarray:
    """Compose the incoming flow unit vector from a base axis + AoA + sideslip.

    World is Z-up.  side0 = normalize(cross(+Z, base)) (fallback +Y if base ~ Z).
    up0 = normalize(cross(base, side0)).  alpha (AoA) rotates base in the (base, up0) plane;
    beta (sideslip) rotates in the (base, side0) plane.  Returns a unit vector.
    """
    f0 = np.asarray(base, dtype=np.float64)
    f0 = f0 / (np.linalg.norm(f0) + 1e-12)
    z = np.array([0.0, 0.0, 1.0])
    side0 = np.cross(z, f0)
    if np.linalg.norm(side0) < 1e-9:
        side0 = np.array([0.0, 1.0, 0.0])
    side0 = side0 / np.linalg.norm(side0)
    up0 = np.cross(f0, side0)
    up0 = up0 / (np.linalg.norm(up0) + 1e-12)

    a = np.radians(float(aoa_deg))
    b = np.radians(float(sideslip_deg))
    # AoA: tilt toward up0; sideslip: yaw toward side0.
    flow = (np.cos(a) * np.cos(b)) * f0 + np.sin(a) * up0 + np.cos(a) * np.sin(b) * side0
    return flow / (np.linalg.norm(flow) + 1e-12)
