"""Vibration frequency-response solver: modal superposition for sine and random (PSD) input.

Builds on the C++ modal solver's output (``sim_run_modal`` → natural frequencies +
unit-max-normalized mode shapes) — NO new solver dependency. Pure Python + numpy.

Method
------
Harmonic (sine sweep, base excitation):
    Each retained mode n is treated as an independent SDOF oscillator excited through its
    modal participation factor. The absolute-acceleration amplification of a base-excited
    SDOF is the classical transmissibility

        |T(r)| = sqrt( (1 + (2*zeta*r)^2) / ((1 - r^2)^2 + (2*zeta*r)^2) ),   r = f / fn

    (Harris & Piersol [3], Ch. 2, Eq. 2.41). The per-mode response acceleration at the
    point of maximum mode-shape amplitude is

        a_n(f) = (Gamma_n / m_n) * |T_n(f)| * a_base

    where Gamma_n = phi_n^T M r_dir is the participation factor and m_n = phi_n^T M phi_n
    the generalized (modal) mass (Craig & Kurdila [2], Sec. 12.3). The engine returns
    Gamma_n / m_n from its consistent mass matrix. The total adds the modes to the base
    motion with their phases, node by node, and reports the largest node.

Random (PSD base input):
    The same sum of the base motion and the modes, with their phases, squared and integrated over the
    input spectrum W(f) (straight lines on log-log paper, no input outside its ends):

        GRMS^2 = integral of W(f) |T(f)|^2 df

    For one mode under white noise this is (pi / 2) fn Q W (1 + 4 zeta^2) (Crandall & Mark 1963), which is
    Miles' equation at low damping. Miles' equation itself is not used: it leaves out the base motion and
    takes the input to go on at the natural frequency. Under the NASA GEVS levels it gives a part at
    3000 Hz five times too much, and one at 10 Hz 40 % too little.

    Per mode the result gives the acceleration that would bend the part as much if it did not change
    (|1 / (1 - r^2 + 2i zeta r)|^2 over the spectrum), which near a resonance is Miles' value.

References
----------
[1] Crandall, S. H. & Mark, W. D. (1963). "Random Vibration in Mechanical Systems",
    Academic Press. Response of one oscillator to white noise: Sec. 2.2.
[2] Craig, R. R. & Kurdila, A. J. (2006). "Fundamentals of Structural Dynamics",
    2nd ed., Wiley. Modal participation / generalized mass: Sec. 12.3; cantilever
    eigenvalue coefficients (beta_1*L = 1.8751): Table 8.1.
[3] Harris, C. M. & Piersol, A. G. (2002). "Harris' Shock and Vibration Handbook",
    5th ed., McGraw-Hill. SDOF transmissibility: Ch. 2, Eq. 2.41.

A force on the part in place of the base motion:
    The same sums without the motion of the base. The participation of mode n is -phi_n^T F / (m_n g), and a part that
    nothing holds also moves as a whole, a = F / m, which its modes at 0 Hz carry.

Units: mm / kg / N internally; frequencies Hz; accelerations g; PSD g^2/Hz.

Known limitations (stated honestly in every result payload):
  * This module gives accelerations only. Stress, movement and safety factors come from the
    engine (``sim_run_modal`` with ``base_motion``, core/sim/fea_vibration.h).
  * The modes above the solved ones are taken to follow the supports without swinging (``steady_shape``), so
    solve modes to well above the highest excitation frequency.
"""
from __future__ import annotations

import math
from typing import Any, Optional, Sequence

import numpy as np

from . import loose_elements

_CITATION_HARMONIC = ("Craig & Kurdila 2006, Fundamentals of Structural Dynamics 2e, "
                      "Sec. 12.3 (modal participation); Harris & Piersol 2002, Harris' "
                      "Shock and Vibration Handbook 5e, Ch. 2 Eq. 2.41 (transmissibility)")
_CITATION_RANDOM = ("Crandall & Mark 1963, Random Vibration in Mechanical Systems, Sec. 2.2 (one oscillator "
                    "under white noise); Craig & Kurdila 2006, Sec. 12.3 (modal participation)")
_LIMITATIONS = ("Accelerations; stress and movement are in `shaking`. Solve modes to well above "
                "the highest excitation frequency: those above the solved ones count as if they did not resonate.")


# ---------------------------------------------------------------------------
# Building blocks
# ---------------------------------------------------------------------------

def _damping_ratio(value: float) -> float:
    zeta = float(value)
    if not math.isfinite(zeta) or not 0.0 < zeta < 1.0:
        raise ValueError("zeta must be finite and between 0 and 1")
    return zeta


def checked_points(points: Any, name: str, unit: str) -> list[tuple[float, float]]:
    """The points [frequency_hz, level] of an input spectrum, at least two, by rising frequency."""
    out: list[tuple[float, float]] = []
    for index, point in enumerate(points if isinstance(points, (list, tuple)) else []):
        if not isinstance(point, (list, tuple)) or len(point) != 2:
            raise ValueError(f"{name}[{index}] must be [frequency_hz, {unit}]")
        frequency, level = float(point[0]), float(point[1])
        if not (0.0 < frequency < math.inf and 0.0 < level < math.inf):
            raise ValueError(f"{name}[{index}] needs a finite frequency and level, both above 0")
        out.append((frequency, level))
    out.sort(key=lambda p: p[0])
    if len(out) < 2 or out[0][0] == out[-1][0]:
        raise ValueError(f"{name} needs at least two points [frequency_hz, {unit}]; one covers no frequencies")
    return out


def checked_damping(levels: Any) -> list[tuple[float, float]]:
    """Damping ratios by frequency [[Hz, ratio], ...], as measured, by rising frequency."""
    points = checked_points(levels, "damping_levels", "ratio")
    if any(ratio >= 1.0 for _, ratio in points) or len({f for f, _ in points}) < len(points):
        raise ValueError("damping_levels needs ratios between 0 and 1, one for each frequency")
    return points


def _damping_of(freqs, zeta: float, damping_levels: Any) -> np.ndarray:
    """The damping ratio of each mode: ``zeta``, or the one of ``damping_levels`` at its own frequency, straight on
    log-log paper and the nearest one beyond the ends."""
    if damping_levels is None:
        return np.full(len(freqs), _damping_ratio(zeta))
    f, ratio = np.log(np.asarray(checked_damping(damping_levels))).T
    return np.exp(np.interp(np.log(np.maximum(freqs, 1e-300)), f, ratio))


def damping_note(zeta: float, damping_levels: Any = None) -> str:
    """The damping a result rests on, in words."""
    if damping_levels:
        points = checked_damping(damping_levels)
        ratios = [ratio for _, ratio in points]
        return (f"damping by frequency as given, {min(ratios):g} to {max(ratios):g} "
                f"from {points[0][0]:g} to {points[-1][0]:g} Hz")
    return f"zeta={zeta:g} (Q={1.0 / (2.0 * zeta):g}) — assumed modal damping, not measured"


def _modal_basis(freqs, mode_shapes_flat, n_nodes, participation, excitation_dir):
    """Validated (shapes, factor per mode, unit direction) for a base motion.

    ``participation`` is the engine's n_modes*3 array phi^T M r / phi^T M phi, formed with
    the real mass matrix. It cannot be rebuilt from the mode shapes: nodes are not equal
    shares of mass, and treating them as such made the answer depend on where the mesh
    was refined.
    """
    shapes = _reshape_modes(mode_shapes_flat, len(freqs), n_nodes)
    factors = np.asarray(participation, dtype=float)
    if factors.shape != (3 * len(freqs),) or not np.all(np.isfinite(factors)):
        raise ValueError(
            "participation must hold three finite factors per mode; re-run the modal solve")
    direction = np.asarray(excitation_dir, dtype=float)
    if direction.shape != (3,) or not np.all(np.isfinite(direction)):
        raise ValueError("excitation_dir must contain three finite components")
    norm = float(np.linalg.norm(direction))
    if not math.isfinite(norm) or norm == 0.0:
        raise ValueError("excitation_dir must be a non-zero vector")
    direction = direction / norm
    return shapes, factors.reshape(-1, 3) @ direction, direction


def _carried(shapes, gamma, direction, elastic, by_force: bool) -> np.ndarray:
    """The acceleration that every part of the body has whatever the frequency, x, y, z of node after node: that of the
    supports, or under a force that of the free body as a whole."""
    if not by_force:
        return np.tile(direction, shapes.shape[1])
    whole = [n for n in range(len(gamma)) if n not in elastic]
    return -gamma[whole] @ shapes[whole].reshape(len(whole), shapes.shape[1] * 3)


def _unsolved(steady_shape, shapes, gamma, freqs, elastic) -> np.ndarray:
    """What the modes that were not solved add to the acceleration, per (rad/s)^2 and per g of the supports, x, y, z of
    node after node. ``steady_shape`` is how the part bends, in mm, when its supports accelerate steadily by one g: all
    modes together. What the solved ones do of it, taken away, leaves the others. They bend the part with the supports
    and do not resonate below their own frequencies."""
    if steady_shape is None or len(steady_shape) == 0:
        return np.zeros(shapes.shape[1] * 3)
    bent = np.asarray(steady_shape, dtype=float)
    if bent.shape != (shapes.shape[1] * 3,) or not np.all(np.isfinite(bent)):
        raise ValueError("steady_shape must hold three finite numbers per node")
    solved = (gamma[elastic] / (2.0 * math.pi * freqs[elastic]) ** 2) @ shapes[elastic].reshape(len(elastic), -1)
    return -bent / 9806.65 - solved


def sdof_transmissibility(freq_hz: float, sweep_hz: Sequence[float], zeta: float) -> np.ndarray:
    """|T(r)| for absolute acceleration under harmonic base excitation."""
    freq_hz = float(freq_hz)
    if not math.isfinite(freq_hz) or freq_hz <= 0.0:
        raise ValueError("freq_hz must be finite and positive")
    zeta = _damping_ratio(zeta)
    sweep = np.asarray(sweep_hz, dtype=float)
    if (sweep.ndim != 1 or sweep.size == 0 or not np.all(np.isfinite(sweep))
            or np.any(sweep <= 0.0)):
        raise ValueError("sweep_hz must contain finite positive frequencies")
    ratio = sweep / freq_hz
    numerator = 1.0 + (2.0 * zeta * ratio) ** 2
    denominator = (1.0 - ratio * ratio) ** 2 + (2.0 * zeta * ratio) ** 2
    result = np.sqrt(numerator / denominator)
    if not np.all(np.isfinite(result)):
        raise ValueError("transmissibility calculation produced non-finite values")
    return result


def _on_log_paper(points: Sequence[tuple[float, float]], hz) -> np.ndarray:
    """Levels at ``hz``, straight between rising points on log-log paper, 0 outside them. At a step, where a
    frequency stands twice, the higher level."""
    f, level = (np.asarray(column, dtype=float) for column in zip(*points))
    at = np.asarray(hz, dtype=float)
    out = np.exp(np.interp(np.log(at), np.log(f), np.log(level)))
    for step in f:
        out = np.where(at == step, level[f == step].max(), out)
    return np.where((at < f[0]) | (at > f[-1]), 0.0, out)


def _reshape_modes(mode_shapes_flat: Sequence[float], n_modes: int, n_nodes: int) -> np.ndarray:
    """Reshape and validate the C++ solver's row-major mode-shape array."""
    if isinstance(n_nodes, bool) or int(n_nodes) != n_nodes or n_nodes <= 0:
        raise ValueError("n_nodes must be a positive integer")
    if n_modes <= 0:
        raise ValueError("at least one natural frequency is required")
    arr = np.asarray(mode_shapes_flat, dtype=float)
    expect = n_modes * int(n_nodes) * 3
    if arr.ndim != 1 or arr.size != expect:
        raise ValueError(f"mode_shapes length {arr.size} != n_modes*n_nodes*3 = {expect}")
    if not np.all(np.isfinite(arr)):
        raise ValueError("mode_shapes must be finite")
    return arr.reshape(n_modes, int(n_nodes), 3)


def with_resonances(sweep_hz: Sequence[float], freqs_hz: Sequence[float]) -> list[float]:
    """The sweep plus every resonance inside it: a peak between two samples is missed whole
    (at 2% damping it is only a few percent of its frequency wide). One frequency is a dwell."""
    sweep = [float(f) for f in sweep_hz]
    if len(sweep) < 2:
        return sweep
    lo, hi = min(sweep), max(sweep)
    return sorted({*sweep, *(float(f) for f in freqs_hz if lo <= float(f) <= hi)})


def _looked_at(at_nodes: Sequence[Any], n_nodes: int, *fields: np.ndarray) -> list[np.ndarray]:
    """Each of ``fields`` (rows of x, y, z per node) at the places ``at_nodes``: a node, or [[node, share], ...] between nodes."""
    out = [np.zeros((len(field), len(at_nodes), 3)) for field in fields]
    for i, place in enumerate(at_nodes):
        for node, share in place if isinstance(place, (list, tuple)) else [(place, 1.0)]:
            if not 0 <= int(node) < n_nodes:
                raise ValueError("the places to look at are not in this mesh; run the study again")
            for field, seen in zip(fields, out):
                seen[:, i] += float(share) * field[:, 3 * int(node):3 * int(node) + 3]
    return [seen.reshape(len(seen), -1) for seen in out]


def _seen_at(axes: np.ndarray, sweep: np.ndarray) -> dict[str, Any]:
    """What an accelerometer that measures along x, y and z shows over the sweep."""
    whole = np.sqrt((axes**2).sum(axis=0))
    top = int(whole.argmax())
    return {"peak_accel_g": float(whole[top]), "peak_freq_hz": float(sweep[top]),
            "xyz_g": axes[:, top].tolist(), "accel_g": whole.tolist()}


# ---------------------------------------------------------------------------
# Harmonic response (modal superposition)
# ---------------------------------------------------------------------------

def harmonic_response(
    freqs_hz: Sequence[float],
    mode_shapes_flat: Sequence[float],
    n_nodes: int,
    participation: Sequence[float],
    excitation_dir: Sequence[float],
    sweep_hz: Sequence[float],
    zeta: float = 0.02,
    base_accel_g: float = 1.0,
    sine_levels: Optional[Sequence[Sequence[float]]] = None,
    steady_shape: Optional[Sequence[float]] = None,
    damping_levels: Optional[Sequence[Sequence[float]]] = None,
    at_nodes: Sequence[Any] = (),
    by_force: bool = False,
) -> dict[str, Any]:
    """Harmonic base-excitation response spectrum by modal superposition. ``sine_levels`` [[Hz, g], ...]
    replaces ``base_accel_g``: the response is then looked at inside them only. ``damping_levels``
    [[Hz, ratio], ...] replaces ``zeta``: each mode has the damping at its own frequency. ``at_nodes``: the response there comes too,
    as accelerometers would show it. ``by_force``: a force on the part swings and its supports rest. ``participation`` is then
    the engine's ``force_participation`` as the first axis, and the levels are shares of the force."""
    freqs = np.asarray(freqs_hz, dtype=float)
    if freqs.ndim != 1 or freqs.size == 0 or not np.all(np.isfinite(freqs)):
        raise ValueError("freqs_hz must contain finite natural frequencies")
    if np.any(freqs < 0.0):
        raise ValueError("freqs_hz cannot contain negative frequencies")
    damping = _damping_of(freqs, zeta, damping_levels)
    base_accel_g = float(base_accel_g)
    if not math.isfinite(base_accel_g) or base_accel_g <= 0.0:
        raise ValueError("base_accel_g must be finite and > 0")
    sweep = np.asarray(sweep_hz, dtype=float)
    if (sweep.ndim != 1 or sweep.size == 0 or not np.all(np.isfinite(sweep))
            or np.any(sweep <= 0.0)):
        raise ValueError("sweep_hz must contain finite positive frequencies")
    level = np.full(sweep.size, base_accel_g)
    if sine_levels is not None:
        points = checked_points(sine_levels, "sine_levels", "g")
        corners = [f for f, _ in points if sweep.min() < f < sweep.max()]
        sweep = np.unique(np.concatenate([sweep, corners]))
        sweep = sweep[(sweep >= points[0][0]) & (sweep <= points[-1][0])]
        if sweep.size == 0:
            raise ValueError("sine_levels has no level at the frequencies of sweep_hz")
        level = _on_log_paper(points, sweep)

    shapes, gamma, direction = _modal_basis(
        freqs, mode_shapes_flat, n_nodes, participation, excitation_dir)

    elastic = [n for n, fn in enumerate(freqs) if fn > 0.0]  # a rigid motion is at 0 Hz
    if not elastic:
        raise ValueError("modal result contains no elastic modes")
    if not by_force and not np.any(np.reshape(participation, (-1, 3))[elastic]):
        raise ValueError("no elastic mode participates in any direction; re-run the modal solve")
    # Relative response of mode n to a unit base acceleration, with its phase. The absolute
    # acceleration is the base motion plus the modes, so a stiff part follows its base.
    ratio = sweep[None, :] / freqs[elastic][:, None]
    relative = gamma[elastic][:, None] * ratio**2 / (1.0 - ratio**2 + 2j * damping[elastic][:, None] * ratio)
    basis = shapes[elastic].reshape(len(elastic), -1)
    base = _carried(shapes, gamma, direction, elastic, by_force)[:, None]
    others = _unsolved(steady_shape, shapes, gamma, freqs, elastic)[:, None]
    total = np.empty_like(sweep)
    stays, grows, bends = _looked_at(at_nodes, n_nodes, base.T, others.T, basis)
    for start in range(0, sweep.size, 32):  # bounds memory on large meshes
        coef = relative[:, start:start + 32]
        squared = (2.0 * math.pi * sweep[None, start:start + 32]) ** 2
        power = (base + others * squared + basis.T @ coef.real) ** 2 + (basis.T @ coef.imag) ** 2
        power = power.reshape(n_nodes, 3, -1)
        total[start:start + 32] = np.sqrt(power.sum(axis=1).max(axis=0))
    seen = np.sqrt((stays.T + grows.T * (2.0 * math.pi * sweep) ** 2 + bends.T @ relative.real) ** 2 + (bends.T @ relative.imag) ** 2)
    seen = seen.reshape(len(at_nodes), 3, sweep.size)
    total *= level
    seen *= level
    if not np.all(np.isfinite(total)):
        raise ValueError("harmonic response produced non-finite acceleration")
    per_mode: list[dict[str, Any]] = []
    for n in elastic:
        amp = abs(float(gamma[n])) * float(np.linalg.norm(shapes[n], axis=1).max())
        alone = np.abs(relative[elastic.index(n)] / gamma[n]) if by_force and gamma[n] else sdof_transmissibility(float(freqs[n]), sweep, damping[n])
        peak = (alone * level).max()
        per_mode.append({"mode": n, "freq_hz": float(freqs[n]), "zeta": float(damping[n]), "gamma_over_m": amp,
                         "peak_accel_g": amp * float(peak)})
    peak_idx = int(total.argmax())
    return {
        "sweep_hz": sweep.tolist(),
        "accel_g": total.tolist(),
        "peak_accel_g": float(total[peak_idx]),
        "peak_freq_hz": float(sweep[peak_idx]),
        **({"at": [_seen_at(one, sweep) for one in seen]} if len(at_nodes) else {}),
        "per_mode": per_mode,
        **({"zeta": float(zeta)} if damping_levels is None else {"damping_levels": [list(p) for p in damping_levels]}),
        **({"sine_levels": [list(p) for p in points]} if sine_levels is not None else {} if by_force else {"base_accel_g": base_accel_g}),
        "method": "modal_superposition_sdof",
        "combination": "complex modal sum per node",
        "citation": _CITATION_HARMONIC,
        "limitations": _LIMITATIONS,
    }


# ---------------------------------------------------------------------------
# Random response
# ---------------------------------------------------------------------------

def random_response(
    freqs_hz: Sequence[float],
    mode_shapes_flat: Sequence[float],
    n_nodes: int,
    participation: Sequence[float],
    excitation_dir: Sequence[float],
    psd_breakpoints: Sequence[Sequence[float]],
    zeta: float = 0.02,
    steady_shape: Optional[Sequence[float]] = None,
    damping_levels: Optional[Sequence[Sequence[float]]] = None,
    at_nodes: Sequence[Any] = (),
    by_force: bool = False,
) -> dict[str, Any]:
    """Root mean square of the acceleration of the node that shakes most under a random base motion.
    ``damping_levels``, ``at_nodes`` and ``by_force`` as in ``harmonic_response``."""
    freqs = np.asarray(freqs_hz, dtype=float)
    if freqs.ndim != 1 or freqs.size == 0 or not np.all(np.isfinite(freqs)):
        raise ValueError("freqs_hz must contain finite natural frequencies")
    if np.any(freqs < 0.0):
        raise ValueError("freqs_hz cannot contain negative frequencies")
    damping = _damping_of(freqs, zeta, damping_levels)
    points = checked_points(psd_breakpoints, "psd_breakpoints", "g2_per_hz")
    low, high = points[0][0], points[-1][0]
    shapes, gamma, direction = _modal_basis(
        freqs, mode_shapes_flat, n_nodes, participation, excitation_dir)
    elastic = [n for n, fn in enumerate(freqs) if fn > 0.0]
    if not elastic:
        raise ValueError("modal result contains no elastic modes")
    if not by_force and not np.any(np.reshape(participation, (-1, 3))[elastic]):
        raise ValueError("no elastic mode participates in any direction; re-run the modal solve")

    # A resonance is about twice the damping wide: many looks across each one, some everywhere.
    around = np.sinh(np.linspace(-9.0, 9.0, 361))
    grid = np.concatenate([[f for f, _ in points], np.geomspace(low, high, 2000),
                           *(freqs[n] * (1.0 + damping[n] * around) for n in elastic)])
    grid = np.unique(grid[(grid >= low) & (grid <= high)])
    width = np.diff(grid)
    share = _on_log_paper(points, grid) * 0.5 * (np.append(width, 0.0) + np.append(0.0, width))

    ratio = grid[None, :] / freqs[elastic][:, None]
    bent = 1.0 / (1.0 - ratio**2 + 2j * damping[elastic][:, None] * ratio)
    # The first two bend with the supports: the base motion itself and the modes that were not solved.
    terms = np.vstack([np.ones(grid.size), (grid / high) ** 2, gamma[elastic][:, None] * ratio**2 * bent])
    products = ((terms * share) @ terms.conj().T).real
    others = _unsolved(steady_shape, shapes, gamma, freqs, elastic) * (2.0 * math.pi * high) ** 2
    basis = np.vstack([_carried(shapes, gamma, direction, elastic, by_force), others, shapes[elastic].reshape(len(elastic), -1)])
    by_axis = np.zeros((n_nodes, 3))
    looked, = _looked_at(at_nodes, n_nodes, basis)
    seen = np.zeros((len(at_nodes), 3))
    sizes, states = np.linalg.eigh(products)
    for size, state in zip(sizes, states.T):
        if size > 0.0:
            by_axis += size * (state[None, :] @ basis).reshape(n_nodes, 3) ** 2
            seen += size * (state @ looked).reshape(-1, 3) ** 2
    total_grms = math.sqrt(float(by_axis.sum(axis=1).max()))
    if not math.isfinite(total_grms):
        raise ValueError("random response produced a non-finite GRMS value")

    per_mode: list[dict[str, Any]] = []
    for row, n in enumerate(elastic):
        fn = float(freqs[n])
        amp = abs(float(gamma[n])) * float(np.linalg.norm(shapes[n], axis=1).max())
        grms_sdof = math.sqrt(float((share * np.abs(bent[row]) ** 2).sum()))
        per_mode.append({
            "mode": n,
            "freq_hz": fn,
            "psd_at_fn_g2_per_hz": float(_on_log_paper(points, fn)),
            "Q": 1.0 / (2.0 * float(damping[n])),
            "gamma_over_m": amp,
            "grms_sdof": grms_sdof,
            "grms": amp * grms_sdof,
        })
    return {
        "per_mode": per_mode,
        "total_grms": total_grms,
        **({"at": [{"grms": math.sqrt(float(one.sum())), "xyz_grms": np.sqrt(one).tolist()} for one in seen]}
           if len(at_nodes) else {}),
        "input_rms_share" if by_force else "input_grms": math.sqrt(float(share.sum())),
        "psd_top_hz": high,
        **({"Q": 1.0 / (2.0 * zeta), "zeta": float(zeta)} if damping_levels is None
           else {"damping_levels": [list(p) for p in damping_levels]}),
        "method": "modal_superposition_psd",
        "combination": "complex modal sum per node, squared and integrated over the spectrum",
        "citation": _CITATION_RANDOM,
        "limitations": _LIMITATIONS,
    }


# ---------------------------------------------------------------------------
# Spec verdict
# ---------------------------------------------------------------------------

def _past_the_modes(response: Optional[dict[str, Any]], top_hz: Any) -> str:
    """Why a response up to ``top_hz`` lacks resonances, or "" when the solved modes cover it."""
    modes = [m["freq_hz"] for m in (response or {}).get("per_mode") or []]
    if not modes or not top_hz or top_hz <= max(modes):
        return ""
    return (f"the input reaches {top_hz:g} Hz but the highest of the {len(modes)} solved modes is "
            f"{max(modes):g} Hz, so resonances above it are missing")


def _harmonic_gap(harmonic: Optional[dict[str, Any]]) -> str:
    return _past_the_modes(harmonic, max((harmonic or {}).get("sweep_hz") or [0.0]))


def _random_gap(random: Optional[dict[str, Any]]) -> str:
    return _past_the_modes(random, (random or {}).get("psd_top_hz"))


def band_warning(harmonic: Optional[dict[str, Any]], random: Optional[dict[str, Any]]) -> str:
    """The caution for an input that reaches past the solved modes, or ""."""
    gaps = [(gap, name) for gap, name in ((_harmonic_gap(harmonic), "peak response"),
                                          (_random_gap(random), "random response")) if gap]
    if not gaps:
        return ""
    return (f"{gaps[0][0]} from the {' and the '.join(name for _, name in gaps)}. Solve more modes "
            "(n_modes) until the last one is past the band. Before that no limit on it can pass.")


#: Limits of a vibration spec on the engine's safety factors, and where those are in its block.
SAFETY_LIMITS = {"min_safety_factor": "min_fos", "min_endurance_factor": "endurance_fos", "min_life_factor": "life_factor"}


def _own_factor(block: dict[str, Any], name: str) -> Optional[float]:
    """A safety factor of the part's own places: elsewhere, where the lowest one follows the mesh."""
    rest = loose_elements.elsewhere(block, name)
    value = rest if rest is not None else block.get(name)
    return float(value) if isinstance(value, (int, float)) and math.isfinite(value) else None


def _joint_factors(block: dict[str, Any], name: str) -> list[Optional[float]]:
    """The same of each weld and bolt of a kind of shaking: None where a note says why a weld's life is not known."""
    welds = [weld.get("crack") or {} for weld in (block.get("welds") or {}).get("welds") or []
             if weld.get("crack") or weld.get("note")]
    return [_own_factor(joint, name) for joint in [*welds, *((block.get("bolts") or {}).get("bolts") or [])]]


def evaluate_vibration_spec(
    spec: Optional[dict[str, Any]],
    harmonic: Optional[dict[str, Any]],
    random: Optional[dict[str, Any]],
    shaking: Optional[dict[str, Any]] = None,
) -> Optional[dict[str, Any]]:
    """Evaluate finite, non-negative limits and fail closed, also when the input reaches past the
    solved modes: the missing resonances could be the ones over the limit. ``shaking`` is the
    engine's block with the safety factors."""
    if not spec:
        return None
    checks: list[dict[str, Any]] = []
    passed = True

    def limit_value(key: str) -> Optional[float]:
        nonlocal passed
        try:
            value = float(spec[key])
        except (TypeError, ValueError):
            value = math.nan
        if not math.isfinite(value) or value < 0.0:
            checks.append({"check": key, "limit": None, "actual": None,
                           "passed": False,
                           "reason": f"{key} must be a finite non-negative limit"})
            passed = False
            return None
        return value

    if "max_peak_accel_g" in spec:
        limit = limit_value("max_peak_accel_g")
        if limit is not None:
            if harmonic is None or not harmonic.get("sweep_hz"):
                checks.append({"check": "max_peak_accel_g", "limit": limit, "actual": None,
                               "passed": False, "reason": "harmonic response not computed"})
                passed = False
            else:
                actual = float(harmonic.get("peak_accel_g", math.nan))
                ok = math.isfinite(actual) and actual <= limit
                check = {"check": "max_peak_accel_g", "limit": limit,
                         "actual": actual if math.isfinite(actual) else None, "passed": ok}
                if not math.isfinite(actual):
                    check["reason"] = "harmonic response is non-finite"
                elif ok and (gap := _harmonic_gap(harmonic)):
                    ok = check["passed"] = False
                    check["reason"] = gap
                checks.append(check)
                passed = passed and ok
    if "max_grms" in spec:
        limit = limit_value("max_grms")
        if limit is not None:
            if random is None or not random.get("ok", True) or "total_grms" not in random:
                checks.append({"check": "max_grms", "limit": limit, "actual": None,
                               "passed": False,
                               "reason": "random (PSD) response not computed — "
                                         "provide psd_breakpoints"})
                passed = False
            else:
                actual = float(random.get("total_grms", math.nan))
                ok = math.isfinite(actual) and actual <= limit
                check = {"check": "max_grms", "limit": limit,
                         "actual": actual if math.isfinite(actual) else None, "passed": ok}
                if not math.isfinite(actual):
                    check["reason"] = "random response is non-finite"
                elif ok and (gap := _random_gap(random)):
                    ok = check["passed"] = False
                    check["reason"] = gap
                checks.append(check)
                passed = passed and ok
    for key, name in SAFETY_LIMITS.items():
        if key not in spec or (limit := limit_value(key)) is None:
            continue
        # A shock comes once, so it has no factor for endless life. The random input has a duration, and a sine has an
        # end when it is known how often and how fast it sweeps.
        kinds = {"endurance_fos": ("sine", "random"), "life_factor": ("sine", "random")}.get(name, ("sine", "random", "shock"))
        blocks = [(shaking or {}).get(kind) for kind in kinds]
        if name == "life_factor" and blocks[0] and "sweeps" not in blocks[0]:
            stands = [_own_factor(blocks[0], "endurance_fos"), *_joint_factors(blocks[0], "endurance_fos")]
            if all(v is None or v >= 1.0 for v in stands):
                blocks[0] = None  # it never tires the part
        together = (shaking or {}).get("life") if name == "life_factor" else None
        # The sine, the random vibration and the tests before tire the same part: their shares count together.
        values = [_own_factor(block, name) for block in ([together] if together else blocks) if block is not None
                  and not (name == "min_fos" and name not in block and block.get("directional"))]
        if name == "endurance_fos":  # a weld or bolt that cracks fails the part too
            values += [v for block in blocks if block for v in _joint_factors(block, name)]
        # A core or a ply has a factor of its own, where its strengths are known, and never a known life.
        layers = [block["directional"] for block in blocks if block and block.get("directional")]
        if name != "min_fos":  # a facing of plain metal that is only judged for wrinkling keeps its life
            layers = [layer for layer in layers if any(row.get("direction") != "wrinkling" for row in layer.get("stresses") or [{}])]
        values += [layer.get("fos") if name == "min_fos" and layer.get("all_judged") else None for layer in layers]
        ok = bool(values) and all(v is not None and v >= limit for v in values)
        known = [v for v in values if v is not None]
        check = {"check": key, "limit": limit, "actual": min(known) if known else None, "passed": ok}
        if not values or len(known) < len(values):
            check["reason"] = (shaking or {}).get("no_safety_factor") or (
                ("a material with directions needs its strength_mpa for this" if name == "min_fos" else
                 "no life is known for a material with directions") if layers else
                "a life factor needs random vibration with its duration_s or a sine with its sweep_oct_min, and the "
                "material's ultimate_mpa and endurance_mpa"
                if name == "life_factor" else "no such safety factor was computed")
        elif ok and (gap := _harmonic_gap(harmonic) or _random_gap(random)):
            ok = check["passed"] = False
            check["reason"] = gap
        elif ok and name == "min_fos" and (beside := min((layer.get("fos_raw", limit) for layer in layers), default=limit)) < limit:
            ok = check["passed"] = False
            check["reason"] = (f"a core, a ply or a thin facing has a factor of only {beside:.3g} beside a held face (directional.fos_raw): "
                               "see the warning")
        elif ok and name != "min_fos" and any(block and loose_elements.block_name(block, "endurance_fos") == "inner_corner"
                                              for block in ((shaking or {}).get("sine"), (shaking or {}).get("random"))):
            ok = check["passed"] = False
            check["reason"] = ("a changing load cracks the part at the sharp inner corner first, and this value leaves the corner out: "
                               "give it its real radius")
        checks.append(check)
        passed = passed and ok
    for joint, what in (("bolts", "a bolt or its joint"), ("welds", "a weld"), ("directional", "a core, a ply or a thin facing")):
        slack = [kind for kind in ("sine", "random", "shock")
                 if (((shaking or {}).get(kind) or {}).get(joint) or {}).get("verdict") == "fail"]
        if checks and slack:
            checks.append({"check": joint, "passed": False,
                           "reason": f"{what} does not hold in the {' and the '.join(slack)}: see "
                                     f"shaking.*.{joint}. The other values assume that it does"})
            passed = False
    if not checks:
        return {"passed": False, "checks": [],
                "reason": "vibration_spec had no recognized keys (use max_peak_accel_g, max_grms, "
                          "min_safety_factor, min_endurance_factor and/or min_life_factor)"}
    return {"passed": passed, "checks": checks}


def axis_name(direction: Sequence[float]) -> str:
    """X, Y, Z, or the numbers of a slanted direction."""
    d = np.asarray(direction, dtype=float)
    d = d / np.linalg.norm(d)
    k = int(np.argmax(np.abs(d)))
    return "XYZ"[k] if abs(d[k]) > 1.0 - 1e-9 else "(" + ", ".join(f"{x:.3g}" for x in d) + ")"


def name_places(places: Sequence[dict[str, Any]], *responses: Optional[dict[str, Any]]) -> None:
    """Writes into each entry of ``at`` where it is, from the engine's ``shaking.response_at``."""
    for response in responses:
        for one in [response, *((response or {}).get("axes") or [])]:
            for place, seen in zip(places, (one or {}).get("at") or []):
                seen["at_mm"] = place["at_mm"]


def respond_along(
    axes: Sequence[Sequence[float]],
    steady_shapes: Sequence[Optional[Sequence[float]]],
    *,
    spec: Optional[dict[str, Any]],
    shaking: Optional[dict[str, Any]],
    sweep_hz: Sequence[float],
    base_accel_g: float,
    sine_levels: Any,
    psd: Any,
    **basis: Any,
) -> tuple[dict[str, Any], Optional[dict[str, Any]], Optional[dict[str, Any]]]:
    """The sine, the random response and the verdict of a part shaken along each of ``axes``, one after the other. With
    several, the strongest response stands for all, with its ``direction`` and a line for each axis in ``axes``, and every
    limit holds along each. ``steady_shapes`` is one per axis, ``shaking`` the engine's block, ``basis`` the modes."""
    if len(steady_shapes) != len(axes) or (len(axes) > 1 and shaking and len(shaking.get("axes") or []) != len(axes)):
        raise ValueError("the solve and the shaking directions do not belong together; run the study again")
    sines = [harmonic_response(excitation_dir=d, steady_shape=u, sweep_hz=sweep_hz, base_accel_g=base_accel_g,
                               sine_levels=sine_levels, **basis) for d, u in zip(axes, steady_shapes)]
    randoms = [random_response(excitation_dir=d, steady_shape=u, psd_breakpoints=psd, **basis)
               for d, u in zip(axes, steady_shapes)] if psd else []
    if len(axes) == 1:
        random = randoms[0] if randoms else None
        return sines[0], random, evaluate_vibration_spec(spec, sines[0], random, shaking)
    names = [axis_name(d) for d in axes]

    def strongest(found: list[dict[str, Any]], *keys: str) -> dict[str, Any]:
        top = max(range(len(found)), key=lambda i: found[i][keys[0]])
        return {**found[top], "direction": list(axes[top]),
                "axes": [{"name": name, **{k: one[k] for k in (*keys, "at") if k in one}} for name, one in zip(names, found)]}

    whole = {k: v for k, v in (shaking or {}).items() if k in ("life", "no_safety_factor")}
    verdict = None
    if spec:
        checks: list[dict[str, Any]] = []
        verdict = {"passed": False, "checks": checks}
        for i, name in enumerate(names):
            own = {**((shaking or {}).get("axes") or [{}] * len(axes))[i], **whole}
            one = evaluate_vibration_spec(spec, sines[i], randoms[i] if randoms else None, own) or {}
            if not one.get("checks"):  # no limit that is known, along any axis
                verdict = one
                break
            for check in one["checks"]:
                if check["check"] == "min_life_factor" and "life" in whole:
                    if i == 0:  # the same for all of them
                        checks.append(check)
                else:
                    checks.append({**check, "axis": name})
        else:
            verdict["passed"] = all(c["passed"] for c in checks)
    return strongest(sines, "peak_accel_g", "peak_freq_hz"), strongest(randoms, "total_grms") if randoms else None, verdict
