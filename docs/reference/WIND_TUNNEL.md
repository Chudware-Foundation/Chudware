# Built-in wind tunnel: what it can be trusted for

`run_cfd_flow` (`sim_run_flow`, `core/sim/flow_run.cpp`) solves external flow around a part with a
lattice-Boltzmann method. This page says what it was checked against and where it stops.

**Use it for Reynolds numbers from 0.5 to 1000 on the part's width.** In air that is 0.3 m/s on
50 mm or 15 m/s on 1 mm; in water 15 times slower. Above that it refuses with
`outside_proven_range` and reports no force. Use OpenFOAM (`run_cfd_accurate`) there. Flow inside
pipes and ducts has its own solver, `run_pipe_flow`.

The width is the smaller of the root of the frontal area and the frontal area divided by the
longest span across the stream: the diameter of a cylinder across the wind, the thickness of a
wing.

## How it solves

- D3Q27 cumulant collision, second order in space, no subgrid model in the reported range.
- Grids nested by factors of two around the body and its near wake. Tunnel walls are 7 widths away
  at the sides and upstream, 13 downstream, and slip.
- The wall is where the triangles are, to a fraction of a cell (interpolated bounce-back). The
  frontal area is the exact outline of the triangles.
- At least 10 cells over the width and at least one per root of the Reynolds number, which is five
  through the laminar boundary layer. `cells` can only raise this.
- The run ends when the drag has been steady for five widths of travel, or when the 95% uncertainty
  of the mean forces is below 2.5% of the drag. Above 8% after 300 widths it reports "did not
  converge" and no force.
- A second run on cells 1.5 times larger gives `grid_change_pct`.
- CPU and CUDA share one kernel and agree to rounding.

## Exact answers

These run in `core/tests/test_wind_tunnel.cpp`.

| Check | Result |
|---|---|
| Shear wave carried by a stream | viscosity within 0.4% at 32 cells per wave, at rest and moving |
| Taylor-Green vortices, 16 / 32 / 64 cells | error 2.5 / 0.63 / 0.16% (second order), same with a refined patch |
| Flow between walls placed between cells | decay rate within 0.6% at 12 cells, 2.1% at 6 |
| Force on a body against the momentum lost by the fluid | within 0.1% |

## Drag and lift against published values

`core/build-occt-linux/bin/tunnel_study` prints the comparison with published drag of spheres, cubes
and cylinders; `tunnel_study holdout` does the same for shapes that were not used to set the solver
up. The tables are added when the runs on the final grid are complete.

## Fast flow, which it refuses

`tunnel_study fast` runs the same solver at Re 100 000 with a Smagorinsky constant of 0.1 (without
it long runs blow up). Percentages are against White, *Fluid Mechanics*, table 7.3, as listed at
<https://volupe.com/support/c_d-and-c_l-calculation/>.

| Shape | Reference Cd | 12 cells | 16 | 24 | 32 | 48 |
|---|---|---|---|---|---|---|
| sphere | 0.47 | +17.0% | +0.8% | -10.0% | -17.6% | -18.1% |
| cube | 1.07 | +2.2% | +4.6% | +12.0% | +11.2% | +7.1% |
| cube, edge first | 0.81 | +0.3% | +2.9% | +7.1% | +9.6% | +6.7% |
| disk | 1.17 | +3.4% | +9.9% | -5.6% | -2.9% | +3.0% |
| cylinder L/D 0.5 | 1.15 | -30.9% | -21.7% | -3.5% | +1.0% | +2.2% |
| cylinder L/D 1 | 0.90 | -14.5% | -1.1% | +21.4% | +26.1% | +21.8% |
| cylinder L/D 2 | 0.85 | -23.7% | -17.5% | -6.2% | -14.0% | -4.0% |
| cone 60 deg | 0.80 | -1.9% | -8.2% | -12.3% | -15.7% | -21.0% |
| cone 30 deg | 0.55 | +4.5% | -7.5% | -14.5% | -16.9% | -23.5% |

The error neither settles nor shrinks steadily as the cells get smaller, so no correction and no
affordable grid makes it dependable. Two other attempts also failed:

- A wall function gave cubes of 1.32 to 1.37, a sphere of 0.05 and lift on wings at zero angle.
- Without it, a NACA 0012 wing of aspect ratio 3 at 5 degrees gave lift coefficients of 0.07, 0.31
  and 0.16 at 48, 64 and 96 cells per chord, against 0.29 from Helmbold's formula, and several times
  too much drag.

## Not checked

- Lift, side force and moments: signs, axes and symmetry only, no measured values.
- Cones, wings, long or thin parts and assemblies inside the accepted range.
- Surface roughness, ground, rotation, heat and compressibility are not modelled.
