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
  broadside. The plotted array factor assumes ideal elements and excludes mutual
  coupling. Confirm the copper bounds, feed placement and ground clearance
  before **Place and save antenna**, then fill zones and run DRC.
  **Analyze antenna** repeats the design equations, so its resonance agrees with the
  target by construction. Tick **Request full-wave S11** to have openEMS simulate the copper:
  that result is the check.



Eigenmode analysis of waveguide cross-sections, S-parameters and pulse response of waveguide
sections, and full-wave simulation of PCB antennas, behind a pluggable solver layer. openEMS (FDTD)
is the full-wave engine and runs as a separate program.

- Code: `services/sim/em/`
- RPCs: `em_status`, `em_eigenmode`, `em_driven`, `em_timedomain` — registered by
  `services/worker_main.py` (`_register("em", "services.sim.em.worker_rpc", ...)`) and
  exposed to agents as the same-named tools
- Tests: `services/sim/em/`, `services/mcp/test_em_tools.py`, `services/mcp/test_antenna_tools.py`
- Evidence: `benchmarks/electromagnetics/openems_checks.py` and `openems_designs.py`

## Solver matrix (capability x solver)

| Solver | Method | Eigenmode | Driven (S-params) | Time-domain | Linkage | License | Availability |
|--------|--------|-----------|-------------------|-------------|---------|---------|--------------|
| **openems** | 3-D FDTD | — | rectangular guide, with or without a metal body (STL) | the same | separate program: XML case in, field files out | GPL-3.0-or-later | Set up with Chudware on Windows; see below for Linux |
| **builtin-fdfd** | 2-D FDFD scalar Helmholtz (numpy/scipy) | yes (rectangular + circular hollow guides) | — | — | builtin | in-repo | Built in |
| **analytic-uniform** | closed-form hollow-guide model | yes (cutoff tables) | uniform straight sections only (refuses geometry) | uniform sections via dispersive IFFT | builtin | in-repo | Built in |
| gmsh-getdp | FEM | — | — | — | external-process | GPL-2+ | Detection and install hint only |
| meep | 3-D FDTD | — | — | — | python-module | GPL-2+ | Detection only |
| elmer | FEM | — | — | — | external-process | GPL-2+ (LGPL lib) | Detection only |

Auto-selection (`solver: "auto"` or omitted): a straight guide goes to its exact answer
(analytic-uniform); a guide with a body in it goes to openEMS, and is refused without it. `em_status`
reports the live matrix and the defaults; the GUI's EM tab uses it to enable or grey its commands.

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
                    ├─ openems_adapter.py   build_plan() [pure] → case → openems.py → shape
                    ├─ BuiltinFdfdAdapter   fdfd.py (scipy.sparse eigsh, cell-centred FD)
                    ├─ AnalyticAdapter      analytic.py (Pozar closed forms, IFFT TD)
                    └─ Getdp/Meep/Elmer     detection-only scaffolds

ecad_antenna_* tools ──> antenna_bridge.py ──> antenna_model.py ──> openems.py ──> openEMS process
```

Key seams:

- `fdfd.py` assembles the five-point stencil for all active cells one direction at a time.
  At each wall face, TE drops the outward flux and TM adds twice the face weight to the
  diagonal. The same rule applies at the grid edge and along a stair-stepped circular wall.
- `OpenEmsAdapter.build_plan(spec)` is pure (spec → mesh lines / modal ports / boundaries /
  Gaussian excitation plan); plan-builder unit tests run without the solver.
- `openems.py` is the only way to the solver. `Case` writes openEMS's XML, starts the program, reads its
  probe and field files, and computes the far field. No openEMS or CSXCAD module enters a Chudware process.
  The program is found through `CHUDWARE_OPENEMS`, the set-up helper programs, `~/opt/openEMS`, then `PATH`.
- `antenna_model.py` turns the copper of `services/ecad/antenna.py` into a case, so the simulated shape is
  the one that is placed on the board.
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

Geometry intake v1: `geometry.stl_path` feeds openEMS as a PEC polyhedron — export the doc body with `export_part` first. The mesh gets lines on both sides of every
face that lies along an axis; sloped and curved faces are stair-stepped, and the reply says so.
The adapter does not directly accept document solids or material assignments.

## How far to trust it

[SOLVER_VERIFICATION.md](../simulation/SOLVER_VERIFICATION.md#electromagnetics) states what each
electromagnetic solver assumes, what it was compared with, the largest error found and how to run the
comparison again.

**openEMS as Chudware sets it up**, against exact theory and separate methods
(`benchmarks/electromagnetics/openems_checks.py`):

| Case | Reference | Difference |
|---|---|---|
| Straight WR-90 guide, 100 mm, TE10 | Exact | Transmission within 0.05 dB, phase within 0.4° of 639°, reflection below −45 dB |
| The same filled with εr 2.2 | Exact | Phase within 0.4° of 636° |
| Metal iris in WR-90 | Mode matching | S11 and S21 within 0.012 at 20 cells per wavelength (two irises), 0.005 at 40 (one) |
| Half-wave dipole of finite thickness, 61 cells | Moment method | Resonant length 0.1 %, resistance 72.2 against 72.2 Ω, 2.21 dBi against 2.15 for a thin wire |
| Its power, radiated over accepted | 1, as nothing is lost | 0.998 to 1.001 |
| Three microstrip lines, εr 2.2 to 9.8 | Hammerstad and Jensen | Impedance within 1.2 %, effective permittivity 0.6 %, laminate loss 1.5 % |

**Antennas, against measurement.** Three rectangular patches fed by a pin (Chang, Long and Richards, and Biswas
and Sen, Progress In Electromagnetics Research B 79, 2017): simulated resonance +1.8, +0.7 and −0.8 % from measured,
where the design equations give +6.5, +7.2 and +2.0 %. The feed resistance of the third was 99 Ω against 73 measured,
unexplained. No monopole, inverted F, gain or efficiency has been compared with a measured board.

**The designs, simulated.** Best match against the target, on bare boards with a loss tangent of 0.02:

| Design | Cases | Best match | S11 at the target |
|---|---|---|---|
| Patch, laminate up to 0.02 wavelengths thick | 8 | −1.4 to +0.8 % | −9 to −32 dB |
| Patch, 0.025 to 0.045 wavelengths | 6 | +1.0 to +8.4 % | −14 to −2 dB; the tool warns |
| Monopole, ground a quarter to a third of a wavelength, not used to set the rule | 3 | −8.8 to +11.6 % | −12 to −17 dB |
| Monopole on εr 4.4, laminate up to 0.02 wavelengths, ground a fifth to a half | 7 | −4.8 to +9.6 % | −11 to −18 dB |
| Monopole on εr 2.2, laminate up to 0.02 wavelengths, ground a third | 5 | +15.2 to +16.8 % | −9 to −10 dB |
| Monopole, laminate 0.031 wavelengths | 4 | −24.6 to +22.0 % | −7 to −12 dB; the tool warns |
| Inverted F, 0 to 3 folds, laminate up to 0.02 wavelengths, ground a fifth to a half | 14 | −0.2 to +12.8 % | −9 to −24 dB |
| Inverted F, laminate 0.031 wavelengths | 2 | +5.8 and +30.0 % | −12 and −6 dB; the tool warns |

`tolerance_pct` in a result is the worst case of the matching rows, rounded up, and is empty for a thicker laminate than
these. Above εr 4.4 only one monopole (εr 10.2) and one patch were run, and no inverted F.

One inverted F was repeated on a 1.5 times finer mesh and moved 0.2 %; the others were run on one mesh. The
second solver, `antennas.py`, puts monopoles up to 19 % and inverted Fs up to 10 % lower; its monopole moves towards openEMS as its own
grid is refined.

Two patches half a wavelength apart, both driven, gave 8.64 dBi against 8.70 from one patch times the ideal array
factor, and each reflected −27.5 dB against −32.4 alone.

**Not checked:** larger, steered or monopole arrays, and any array against a measurement; bandwidth against measurement, the `retune` advice carried through
to a second design, sloped or curved metal in a guide, and the Windows build of openEMS.

## Install recipes

openEMS has no wheel, and its project publishes binaries for Windows only. Chudware's setup downloads
those on Windows. On Linux build the pinned source for your user, without administrator rights:

```bash
python tools/provision_em.py            # says which development packages are missing, then builds ~/opt/openEMS
```

`CHUDWARE_OPENEMS` names another installation (its folder or the program itself).
`CHUDWARE_OPENEMS_THREADS` limits the cores of a run.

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

Monopole and inverted-F lengths are fitted to wave simulations of boards whose ground is a fifth to a
half of a wavelength on a side. Join the antenna's ground to the board's, leave room for a matching
network, and trim: after a measurement, set `velocity_factor` to its old value times measured over
wanted frequency. For an inverted-F use the square root of that ratio, because it shifts about twice as
fast as its length changes.

`ecad_antenna_analyze`, or `verify=True` on the design, simulates that copper with openEMS: best match and
band, S11 and impedance at the target, directivity, gain, radiation efficiency and, when the match is off,
the argument that brings it back (`retune`). Give the board's own ground as `ground_w_mm` and `ground_l_mm`:
it decides where a monopole or an inverted F resonates. `note` says what the model was compared with. All feeds of an array are driven at their phases,
so its active S11 and beam include coupling. Repeat with `refine=1.5` and trust the figures that stay put.
A null `s11_min_db` means nothing was simulated.

The plotted array factor excludes individual radiation patterns, mutual coupling, feed
network losses and the rest of the board. Validate the assembled system separately.
