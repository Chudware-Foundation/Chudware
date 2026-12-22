# Full-wave electromagnetic simulation (EM sim family)

## PCB Manager

Open a board and select **RF** beside **Checks** in the PCB Manager. The panel
keeps settings and results with that board. Use a normal desktop session with
the shared engine running for live board checks and edits.

- **Impedance** checks one routed net or two distinct nets as a differential
  pair. Enter the target in ohms, tolerance in percent and frequency in GHz.
  Check the minimum and maximum impedance, off-target length, delay and
  insertion loss. An incomplete reference plane prevents a passing result.
  The 2D solver uses the board stackup and excludes bends, vias and connectors.
  Loss is for copper at 20 °C and uses the stackup's loss tangent.
- **Traces** post-processes routed copper. Choose **Whole board** to use declared
  impedance targets, or choose a net and enter its single-ended target.
  **Organic bends** requests tangent arcs on eligible bends. The standard pass
  rounds right angles and adds teardrops. **Apply and save traces** persists the
  edit and other pending board edits. Recheck impedance, fill zones and run DRC.
- **Antenna** previews a patch, monopole, IFA or PIFA at a board origin in mm.
  Enter the physical dielectric thickness, relative permittivity, copper
  thickness and feed impedance. Set **Elements** above one for a linear array.
  Pitch zero uses half a free-space wavelength. Steering is in degrees off
  broadside. The array factor assumes ideal elements and excludes mutual
  coupling. Confirm the copper bounds, feed placement and ground clearance
  before **Place and save antenna**, then fill zones and run DRC.
  **Analyze antenna** repeats the design equations, so its resonance agrees with the
  target by construction. It is not a check of the design. For a single element, request
  a full-wave sweep to see S11 if the solver succeeds. A skipped simulation
  provides no S11 measurement.


Eigenmode/modal analysis of waveguide cross-sections, frequency-domain driven S-parameters,
and broadband time-domain response are available
behind a pluggable solver adapter layer with openEMS (FDTD) as the primary full-wave engine.

- Code: `services/sim/em/`
- RPCs: `em_status`, `em_eigenmode`, `em_driven`, `em_timedomain` — registered by
  `services/worker_main.py` (`_register("em", "services.sim.em.worker_rpc", ...)`) and
  exposed to agents as the same-named tools
- Tests: `services/sim/em/test_em.py`
- License containment: `contracts/license_debt.md` row 9

## Solver matrix (capability x solver)

| Solver | Method | Eigenmode | Driven (S-params) | Time-domain | Linkage | License | Availability |
|--------|--------|-----------|-------------------|-------------|---------|---------|--------------|
| **openems** | 3-D FDTD | — (delegated to FDFD) | yes | yes | python-module (lazy, sim-worker only) | GPLv3 | Installed separately |
| **builtin-fdfd** | 2-D FDFD scalar Helmholtz (numpy/scipy) | yes (rectangular + circular hollow guides) | — | — | builtin | in-repo | Built in |
| **analytic-uniform** | closed-form hollow-guide model | yes (cutoff tables) | uniform straight sections only (refuses geometry) | uniform sections via dispersive IFFT | builtin | in-repo | Built in |
| gmsh-getdp | FEM | — | — | — | external-process | GPL-2+ | Detection and install hint only |
| meep | 3-D FDTD | — | — | — | python-module | GPL-2+ | Detection only |
| elmer | FEM | — | — | — | external-process | GPL-2+ (LGPL lib) | Detection only |

Auto-selection (`solver: "auto"` or omitted): registry preference order is
openems → builtin-fdfd → analytic-uniform → scaffolds; the first *installed* adapter
offering the requested analysis wins. `em_status` reports the live matrix + per-analysis
defaults; the GUI's EM tab uses the probe to enable or grey its commands.

## Architecture

```
GUI SimManager ── st.rpc / WorkerClient ──> chudware-hostd ── WorkerBridge ──> services/worker_main.py
               (legacy in-process mode, CHUDWARE_ENGINE_DAEMON=0: local stdio worker pipe)
                                                        │  em_* WORKER_METHODS
                                                        v
                                        services/sim/em/worker_rpc.py
                                                        │ select_adapter(analysis, solver)
                                                        v
                    adapters.py registry ── EmAdapter subclasses
                    ├─ openems_adapter.py   build_plan() [pure] → _execute() [GPL seam] → shape
                    ├─ BuiltinFdfdAdapter   fdfd.py (scipy.sparse eigsh, cell-centred FD)
                    ├─ AnalyticAdapter      analytic.py (Pozar closed forms, IFFT TD)
                    └─ Getdp/Meep/Elmer     detection-only scaffolds
```

Key seams:

- `OpenEmsAdapter.build_plan(spec)` is pure (spec → mesh lines / modal ports / boundaries /
  Gaussian excitation plan); plan-builder unit tests run without the solver.
- The openEMS/CSXCAD lazy imports occur in `OpenEmsAdapter.available()` and
  `OpenEmsAdapter._execute()`, and in `antenna_bridge.openems_available()` and
  `antenna_bridge._openems_run_antenna()`. A subprocess cutover must address the
  availability probes and antenna bridge as well as execution.
- Results are shaped like the existing sim results (`{"ok": ..., "solver": ..., summary
  arrays}`): S-params as `freq_ghz` + `s11_db`/`s21_db` + complex `[re, im]` pairs; mode
  tables as `{type, name, fc_ghz, kc_per_m, analytic_err_pct, field?}`; time domain as
  `t_ns` + `ports.port1_v/port2_v`.

## RPC contract

All methods return `{"ok": bool, ...}`; failures return `{"ok": false, "error", "solvers"}`
(the capability report rides along so callers can explain what to install).

```jsonc
em_status {}
  -> { ok, solvers: [{name, kind, license, linkage, capabilities, installed,
                      version, detail, install}],
       defaults: {eigenmode, driven, timedomain}, analyses: [...] }

em_eigenmode { standard: "WR-90" | waveguide: {shape: "rectangular"|"circular",
               a_mm, b_mm | radius_mm, eps_r?},
               n_modes?: 6, resolution?: 80, fields?: false, solver?: "auto" }
  -> { ok, solver, cross_section, modes: [{type, name, m?, n?, fc_ghz, fc_hz,
       kc_per_m, analytic_fc_hz?, analytic_err_pct?, field?}], solver_detail }

em_driven { standard|waveguide, length_mm?: 50, mode?: "TE10",
            f_start_ghz?, f_stop_ghz?, n_freq?: 201,
            geometry?: {stl_path}, solver?: "auto" }
  -> { ok, solver, mode, fc_ghz, length_mm, freq_ghz[], s11_db[], s21_db[],
       s11[[re,im]], s21[[re,im]], solver_detail }

em_timedomain { standard|waveguide, length_mm?, mode?, f0_ghz?, bw_ghz?, solver? }
  -> { ok, solver, mode, fc_ghz, excitation{f0_ghz,bw_ghz,shape},
       t_ns[], ports{port1_v[], port2_v[]}, spectrum?{...em_driven payload} }
```

Geometry intake v1: `geometry.stl_path` feeds openEMS as a PEC polyhedron
(CSXCAD `AddPolyhedronReader`) — export the doc body with `export_part` first.
The adapter does not directly accept document solids or material assignments.

## How far to trust it

[SOLVER_VERIFICATION.md](../simulation/SOLVER_VERIFICATION.md#electromagnetics) states what each
electromagnetic solver assumes, what it was compared with, the largest error found and how to run the
comparison again. In short: trace impedance, loss, crosstalk, DC power networks and waveguide modes were
checked against exact or separate solutions. Antenna sizes are a starting point for a prototype. The
driven and time-domain waveguide results describe an ideal straight guide, so S11 is zero by assumption.
The openEMS route has not been checked, and no full-wave solver ships with Chudware.

A live openEMS WR-90 run (`test_live_openems_if_installed`) asserts ~0 dB S21 in the
propagating band and runs automatically wherever openEMS is present.

## Install recipes

openEMS has **no PyPI wheel** (`pip install openEMS` fails by design) — it is a C++ build
with Python bindings:

```bash
# Fedora build deps
sudo dnf install cmake gcc-c++ git tinyxml-devel hdf5-devel vtk-devel \
    boost-devel CGAL-devel fparser-devel python3-devel cython
git clone --recursive https://github.com/thliebig/openEMS-Project.git
cd openEMS-Project && ./update_openEMS.sh ~/opt/openEMS --python
# then make sure the venv the sim worker uses can import openEMS + CSXCAD
```

Secondary solvers:

```bash
pip install gmsh                       # meshing half of the FEM path (BSD-style wheel, GPL engine)
sudo dnf install getdp                 # GetDP FEM solver (or https://getdp.info binaries)
sudo dnf install elmerfem              # ElmerSolver
conda install -c conda-forge pymeep    # Meep FDTD (conda-only distribution)
```

`em_status` picks any of these up automatically once importable/on PATH (detection-only
adapters report `installed: true, detail: "adapter not implemented yet"` until their
adapters land).

## GUI wiring

Wired. The Simulate workspace's **EM** ribbon tab (`host/src/ui/ribbon_def.cpp`,
`sim_em_*` commands) routes to `SimManager::handleEmCommand`
(`host/src/ui/sim_manager.cpp`). The first EM command probes `em_status` once
asynchronously; if the call fails or reports an error code (e.g. the worker does not
serve `em_*`), the whole `sim_em_*` set is greyed with an "EM solver not installed"
tooltip. Otherwise the EM panel opens and issues `em_eigenmode` / `em_driven` /
`em_timedomain`. EM runs are stateless one-shot analyses, not doc-persisted studies
(`host/src/ui/sim_manager.h`).

## PCB antennas and phased arrays

Preview the copper before placing a design. This example assumes a 2.45 GHz
four-element patch array on 1.6 mm dielectric with 35 µm copper. Substitute the
actual dielectric thickness to the reference plane, dielectric constant and copper thickness.

```python
spec = dict(kind="patch", freq_hz=2.45e9, substrate_er=4.4,
            substrate_h_mm=1.6, copper_t_mm=0.035,
            array_count=4, spacing_mm=0, steer_deg=30)
ecad_antenna_design(**spec, origin_x=40, origin_y=40)
ecad_antenna_analyze(**spec)
```

Check `geometry.bbox_mm` against the outline, obstacles and keepouts.
Repeat the design call with `place=True`, the board's `doc_id` and its current
`base_revision` to place the feeds, tracks, ground and radiator copper in one edit.
The origin is the first element's reference point. For one element omit the array
parameters. Other element types are `monopole`, `ifa` and `pifa`. The latter is a
planar meander approximation. A shorted inverted F needs intentional net-tie
review. A coplanar feed requires side grounds at the calculated gap.
After placement, fill zones and inspect DRC, the ground return, antenna keepouts,
and per-feed impedance and loss at the operating frequency.

Elements run along +X. Positive angles scan from broadside toward +X.
Zero spacing selects half the free-space wavelength. For the example,
the relative transmit phases at ANT1 through ANT4 are 0°, 270°, 180°, 90°
with the exp(+jωt) convention. Supply a feed network or individual drivers
and account for line delay separately. The ideal equal-amplitude array factor
samples −90° through +90° in one-degree steps, normalized to the coherent peak
and floored at −80 dB. Check `grating_lobes_deg` for other coherent directions.
See Analog Devices on [array factor](https://www.analog.com/en/resources/analog-dialogue/articles/phased-array-antenna-patterns-part1.html)
and [grating lobes](https://www.analog.com/en/resources/analog-dialogue/articles/phased-array-antenna-patterns-part2.html).

Monopole and inverted-F lengths are fitted to wave simulations of a board whose ground is about a
third of a wavelength on a side. Join the antenna's ground to the board's, leave room for a matching
network, and trim: after a measurement, set `velocity_factor` to its old value times measured over
wanted frequency. For an inverted-F use the square root of that ratio, because it shifts about twice as
fast as its length changes.

Resonance is an isolated-element estimate that repeats the design equations. The optional openEMS model
approximates a single radiator and has not been verified. A null `s11_min_db` means there is no simulated match result.
The array factor excludes individual radiation patterns, mutual coupling, feed
network losses and the rest of the board. Validate the assembled system separately.
