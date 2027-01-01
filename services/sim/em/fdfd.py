"""Built-in 2-D FDFD cross-section eigenmode solver (scalar Helmholtz).

Solves the cutoff eigenproblem of a hollow, perfectly-conducting waveguide:

    -laplacian(psi) = kc^2 * psi      on the cross-section
    TM modes: psi = Ez,  Dirichlet (Ez = 0) on the wall
    TE modes: psi = Hz,  Neumann  (dHz/dn = 0) on the wall

on a uniform finite-difference grid with a boolean in-domain mask, so rectangular
and circular (stair-stepped) cross-sections both work.  Eigenvalues kc^2 map to
cutoff frequencies fc = c * kc / (2*pi*sqrt(eps_r)).

This is a REAL numerical solver (numpy + scipy.sparse), not a mock: it is the
"no external solver installed" eigenmode backend, validated in test_em.py against
the analytic WR-90 TE10 cutoff (6.557 GHz) to < 1 %.

Limits (documented, enforced): 2-D hollow single-conductor cross-sections only —
no dielectric loading profiles, no field singular corners resolution guarantees.
Full-wave 3-D and inhomogeneous problems belong to the openEMS / FEM adapters.
"""

from __future__ import annotations

import math
from typing import Dict, List, Optional

import numpy as np
import scipy.sparse as sp
import scipy.sparse.linalg as spla

from .analytic import C0, rect_mode_table, circ_mode_table


def _laplacian(mask: np.ndarray, hx: float, hy: float, neumann: bool) -> sp.csr_matrix:
    """Negative 5-point Laplacian on the True cells of ``mask`` (cell-centred grid).

    Cell-centred finite volumes: the wall sits ON the cell face.  Neumann wall
    (TE, dHz/dn = 0): the outside-flux term is dropped.  Dirichlet wall (TM,
    Ez = 0 at the face, half a cell away): ghost reflection contributes 2*w to
    the diagonal.
    """
    n = np.count_nonzero(mask)
    cells = np.arange(n, dtype=np.int32)
    idx = np.full(mask.shape, -1, dtype=np.int32)
    idx[mask] = cells
    # A one-cell halo makes grid edges and holes in the guide the same wall.
    idx = np.pad(idx, 1, constant_values=-1)
    diag = np.zeros(n)
    rows, cols, vals = [cells], [cells], [diag]
    wx, wy = 1.0 / hx**2, 1.0 / hy**2
    # Process one direction at a time, retaining the scalar summation order.
    for adjacent, w in ((idx[:-2, 1:-1], wx), (idx[2:, 1:-1], wx),
                        (idx[1:-1, :-2], wy), (idx[1:-1, 2:], wy)):
        neighbor = adjacent[mask]
        inside = neighbor >= 0
        rows.append(cells[inside])
        cols.append(neighbor[inside])
        vals.append(np.full(cols[-1].size, -w))
        diag += np.where(inside, w, 0.0 if neumann else 2.0 * w)
    return sp.csr_matrix((np.concatenate(vals), (np.concatenate(rows), np.concatenate(cols))),
                         shape=(n, n))


def _domain_mask(shape: str, a_m: float, b_m: float, nx: int, ny: int):
    """(mask, hx, hy) for the requested cross-section on an nx x ny cell-centred grid."""
    if shape == "rectangular":
        hx, hy = a_m / nx, b_m / ny
        mask = np.ones((nx, ny), dtype=bool)    # every cell is inside; walls on faces
        return mask, hx, hy
    if shape == "circular":
        r = a_m  # a_m carries the radius
        hx, hy = 2.0 * r / nx, 2.0 * r / ny
        xs = (np.arange(nx) + 0.5) * hx - r
        ys = (np.arange(ny) + 0.5) * hy - r
        X, Y = np.meshgrid(xs, ys, indexing="ij")
        mask = X**2 + Y**2 < r**2
        return mask, hx, hy
    raise ValueError(f"unsupported cross-section shape {shape!r}")


def solve_eigenmodes(shape: str, a_m: float, b_m: float, n_modes: int = 6,
                     resolution: int = 80, eps_r: float = 1.0,
                     want_fields: bool = False) -> Dict:
    """Cutoff eigenmodes (TE and TM) of a hollow guide cross-section.

    shape      : "rectangular" (a_m x b_m) or "circular" (radius = a_m; b_m ignored)
    resolution : grid cells across the larger dimension (default 80; 40..200 sane)
    Returns {"modes": [...], "solver_detail": {...}} — modes sorted by fc, each
    {type, name, fc_hz, kc_per_m, [field]}; rectangular modes are labeled (m,n)
    by matching kc against the analytic table.
    """
    if shape not in ("rectangular", "circular"):
        raise ValueError(f"unsupported cross-section shape {shape!r}")
    try:
        a_m = float(a_m)
        b_m = float(b_m)
        eps_r = float(eps_r)
    except (TypeError, ValueError, OverflowError) as exc:
        raise ValueError("a_m, b_m, and eps_r must be finite positive numbers") from exc
    for value, name in ((a_m, "a_m"), (b_m, "b_m"), (eps_r, "eps_r")):
        if not math.isfinite(value) or value <= 0.0:
            raise ValueError(f"{name} must be finite and greater than zero")
    def bounded_integer(value, name):
        if isinstance(value, bool):
            raise ValueError(f"{name} must be an integer in [1, 512]")
        try:
            numeric = float(value)
            integer = int(value)
        except (TypeError, ValueError, OverflowError) as exc:
            raise ValueError(f"{name} must be an integer") from exc
        if not math.isfinite(numeric) or numeric != integer:
            raise ValueError(f"{name} must be an integer")
        return integer
    n_modes = bounded_integer(n_modes, "n_modes")
    resolution = bounded_integer(resolution, "resolution")
    if not 1 <= n_modes <= 40:
        raise ValueError("n_modes must be an integer in [1, 40]")
    if not 24 <= resolution <= 512:
        raise ValueError("resolution must be an integer in [24, 512]")
    if shape == "circular":
        b_eff = a_m
        nx = ny = int(resolution)
    elif a_m >= b_m:
        b_eff = b_m
        nx = int(resolution)
        ny = max(12, int(round(nx * b_m / a_m)))
    else:
        b_eff = b_m
        ny = int(resolution)
        nx = max(12, int(round(ny * a_m / b_m)))
    mask, hx, hy = _domain_mask(shape, a_m, b_eff, nx, ny)
    k = max(n_modes + 2, 8)

    def _eigs(neumann: bool) -> tuple:
        A = _laplacian(mask, hx, hy, neumann=neumann)
        # smallest eigenvalues via shift-invert (A is SPD / PSD)
        sigma = -1e-6 if neumann else None
        if neumann:
            vals, vecs = spla.eigsh(A, k=min(k + 1, A.shape[0] - 2), sigma=sigma,
                                    which="LM")
        else:
            vals, vecs = spla.eigsh(A, k=min(k, A.shape[0] - 2), sigma=1e-6,
                                    which="LM")
        order = np.argsort(vals)
        return vals[order], vecs[:, order]

    modes: List[dict] = []
    for te, neumann in ((True, True), (False, False)):
        vals, vecs = _eigs(neumann)
        for col, lam in enumerate(vals):
            if te and lam < 1e-4 * vals[-1]:
                continue  # drop the trivial constant Hz mode (kc = 0)
            if lam <= 0:
                continue
            kc = math.sqrt(float(lam))
            fc = C0 * kc / (2.0 * math.pi * math.sqrt(eps_r))
            entry = {"type": "TE" if te else "TM", "name": None,
                     "fc_hz": fc, "kc_per_m": kc}
            if want_fields:
                full = np.zeros(mask.shape)
                full[mask] = vecs[:, col]
                peak = np.abs(full).max() or 1.0
                # downsample to a <=32x16 preview
                sx = max(1, mask.shape[0] // 32)
                sy = max(1, mask.shape[1] // 16)
                entry["field"] = np.round(full[::sx, ::sy] / peak, 4).tolist()
            modes.append(entry)

    # TEmn and TMmn of a rectangular guide share a cutoff, so the solver's rounding would decide which
    # comes first, and which one the limit cuts off. TE goes first, as in the analytic table.
    modes.sort(key=lambda md: md["fc_hz"] * (1.0 if md["type"] == "TE" else 1.0 + 1e-9))
    modes = modes[:n_modes]
    if not modes or any(not math.isfinite(md["fc_hz"]) or md["fc_hz"] <= 0.0
                        for md in modes):
        raise RuntimeError("FDFD eigensolver produced no finite positive modes")
    _label_modes(modes, shape, a_m, b_eff, eps_r)
    return {
        "modes": modes,
        "solver_detail": {"method": "FDFD scalar Helmholtz (5-point FD)",
                          "grid": [int(nx), int(ny)], "cells": int(mask.sum()),
                          "shape": shape},
    }


def _label_modes(modes: List[dict], shape: str, a_m: float, b_m: float,
                 eps_r: float) -> None:
    """Name each mode after the closed-form mode of the same rank within its type, if the two
    cutoffs agree to 2 %; ``TE?`` otherwise.

    Rank, not nearest cutoff: TE41 and TE12 of a circular guide are 0.3 % apart, closer than the
    grid resolves. Circular modes with n >= 1 come in pairs, one per polarisation.
    """
    table = (rect_mode_table(a_m, b_m, 40, eps_r) if shape == "rectangular"
             else circ_mode_table(a_m, 24, eps_r))
    for kind in ("TE", "TM"):
        exact = [ref for ref in table if ref["type"] == kind
                 for _ in range(2 if shape == "circular" and ref["m"] else 1)]
        found = [md for md in modes if md["type"] == kind]
        for i, md in enumerate(found):
            ref = exact[i] if i < len(exact) else None
            err = abs(ref["fc_hz"] - md["fc_hz"]) / ref["fc_hz"] if ref else 1.0
            md["name"] = f"{kind}?"
            if err < 0.02:
                md.update(name=ref["name"], analytic_fc_hz=ref["fc_hz"],
                          analytic_err_pct=round(100.0 * err, 3))
