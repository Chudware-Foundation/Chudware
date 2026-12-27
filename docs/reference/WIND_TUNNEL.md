# Built-in wind tunnel: what it can be trusted for

`run_cfd_flow` (`sim_run_flow`, `core/sim/flow_run.cpp`) solves external flow around a part with a
lattice-Boltzmann method. This page says what it was checked against and where it stops.

**Use it for Reynolds numbers from 0.5 to 1000 on the part's width.** In air that is 0.3 m/s on
50 mm or 15 m/s on 1 mm; in water 15 times slower. Above that it refuses with
`outside_proven_range` and reports no force. Use OpenFOAM (`run_cfd_accurate`) there. Flow inside
pipes and ducts has its own solver, `run_pipe_flow`. In the app, a flow study that is too fast for
the Fast (LBM) engine offers **Run with OpenFOAM** instead of a number.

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
- The stream starts with a side gust of 2% around the body. A body that is the same on both sides
  would otherwise keep an even wake long after it should shed vortices.
- The run ends when every force has been steady for five widths of travel. Otherwise the average
  starts once neither the mean forces nor their swing change any more, or after 200 widths, and the
  run ends when the 95% uncertainty of the mean forces is below 2.5% of the drag. Above 8% after 300
  widths of averaging it reports "did not converge" and no force.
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

## Drag against published values

`core/build-occt-linux/bin/tunnel_study` prints this table (CPU or GPU).

| Shape | Re | Drag error (cells over the width) |
| --- | --- | --- |
| sphere | 1 | +0.8% (10) / +1.2% (15) / +1.9% (20) |
| sphere | 5 | +2.2% (10) / +2.6% (15) / +3.1% (20) |
| cube | 5 | +1.2% (10) / +2.9% (15) / +1.7% (20) |
| sphere | 20 | +7.2% (10) / +5.2% (15) / +5.1% (20) |
| cube | 20 | +2.8% (10) / +3.3% (15) / +0.7% (20) |
| sphere | 50 | +8.1% (10) / +4.4% (15) / +4.0% (20) |
| cube | 50 | +3.2% (10) / +3.9% (15) / +0.4% (20) |
| sphere | 100 | +9.0% (10) / +2.7% (15) / +1.8% (20) |
| cube | 100 | +3.8% (10) / +5.1% (15) / +0.7% (20) |
| sphere | 200 | +1.0% (15) / -1.8% (22) / -2.8% (29) |
| cube | 200 | +9.4% (15) / +3.0% (22) / +1.6% (29) |
| sphere | 300 | +3.4% (18) / +0.6% (26) / -0.2% (35) |
| sphere | 500 | +1.5% (23) / -0.3% (34) / -0.3% (45) |
| sphere | 1000 | -3.9% (32) / -2.6% (48) / -2.8% (64) |
| round cylinder, 2-D | 100 | +2.6% (16) / +1.3% (24) |

In this table the cells of a sphere are counted over its diameter. The tool counts them over the width
defined above, 0.785 diameters, and picks the number itself. `tunnel_study tool` runs the slowest cases
that way, on the 10 cells the tool then uses; every one is inside the 15% it states.

| Shape | Re on the diameter or side | Re on the width | Cd | Reference | Error |
|---|---|---|---|---|---|
| sphere | 0.64 | 0.50 | 42.75 | 41.64 | +2.7% |
| sphere | 0.7 | 0.55 | 39.25 | 38.31 | +2.4% |
| sphere | 5 | 3.9 | 7.150 | 6.975 | +2.5% |
| cube | 5 | 5 | 8.185 | 8.091 | +1.2% |
| sphere | 20 | 16 | 2.756 | 2.610 | +5.6% |
| cube | 20 | 20 | 3.299 | 3.208 | +2.8% |
| sphere | 50 | 39 | 1.619 | 1.538 | +5.2% |
| cube | 50 | 50 | 1.979 | 1.917 | +3.2% |

Vortex shedding on 16 and 24 cells: Strouhal number
0.164 and 0.165 against 0.166 for the round cylinder, 0.143 and 0.144 against 0.146 for the square one.

References: sphere up to Re 200, Schiller and Naumann, Cd = 24/Re (1 + 0.15 Re^0.687); sphere above
that, the standard curve of Clift, Grace and Weber, log Cd = 1.6435 - 1.1242 w + 0.1558 w^2 with
w = log Re, as quoted in arXiv:2008.03074; cube, Saha, Phys. Fluids 16 (2004) 1630, Cd = 24/Re (1 + 0.232 Re^0.628) on the sphere of
equal volume, as quoted in arXiv:2308.05272; round cylinder, Cd 1.339 and Strouhal number 0.166;
square cylinder, Strouhal number 0.146 (Sohankar and others, 1998).

`drag_error_pct` is 15%, or the grid change or sampling uncertainty when those are larger. Nothing
in the solver was fitted to these cases, but the number of cells it insists on was chosen from them.

`lift_error_n` and `side_error_n` are the run's own error only: the sampling error of the average, plus
the difference from the run on 1.5 times larger cells. A steady run counts as sampled to 0.2% of the
drag, because it ends once every force has stood still to that over five widths of flow. Two grids do
not show how fast the difference shrinks, so it is not a bound on what a finer grid would change. The
app shows lift as value ± this error and says so when it cannot be told from 0. What the comparisons
below showed for lift, up to 15% on two spheroids and a round-ended rod, is stated beside it and is not
part of it.

## Shapes it was not set up with

The grid rule, the limits and an error label of 10% were frozen first. `tunnel_study holdout` then ran shapes that
had no part in choosing them, through the same code as the tool and on the coarsest grid it accepts.
References: Sanjeevi, Kuipers and Padding, Int. J. Multiphase Flow 106 (2018) 325, equations 24 to 26
and tables 2 and 4, themselves fits to lattice-Boltzmann simulations (mean deviation 1.5 to 2.2% in
drag, 3.5 to 3.7% in lift). Reynolds number and coefficients are on the sphere of equal volume. That
is another program but the same family of method, so a weakness common to lattice-Boltzmann solvers
would not show here. The prolate spheroid is therefore also compared, up to Re 300, with the
correlation of Zastawny and others (2012) as printed in arXiv:2408.13884, tables 4 and 6. The authors
of that paper solve the same spheroid with a finite-volume method on body-fitted meshes and report
that their results match it "very well", without a percentage. Its drag formula is not used as a
check below Re 100: at Re 0.1 it gives a drag 12 to 18% under the exact creeping-flow answer, and
Sanjeevi and others report the same weakness. For the other two shapes, lift has
only been compared with the other lattice-Boltzmann code.

| Shape | Re | Drag error at 0 / 30 / 45 / 60 / 90 degrees | Lift error at 30 / 45 / 60 degrees |
|---|---|---|---|
| prolate spheroid 5:2 | 10 | +3.5% / +2.9% / +2.6% / +2.8% / +2.9% | +1.1% / +1.2% / +1.8% |
| prolate spheroid 5:2 | 100 | +1.2% / +0.5% / +0.5% / +1.1% / +0.4% | -5.7% / +1.6% / +6.6% |
| prolate spheroid 5:2 | 300 | +0.5% / +0.1% / +2.2% / +2.8% / +0.6% | -1.4% / +6.4% / +8.2% |
| prolate spheroid 5:2 | 1000 | -2.2% / -4.5% / -1.1% / -0.3% / +1.3% | -2.0% / -3.2% / -9.0% |
| oblate spheroid 5:2 | 10 | +2.1% / +1.4% / +1.3% / +1.7% / +0.6% | -3.2% / -3.6% / -1.9% |
| oblate spheroid 5:2 | 100 | +1.5% / +3.0% / +5.8% / +8.1% / +6.9% | +9.9% / +10.4% / +12.2% |
| oblate spheroid 5:2 | 300 | +0.6% / -0.4% / +5.1% / +4.9% / +2.7% | +0.4% / -1.6% / -8.9% |
| oblate spheroid 5:2 | 1000 | refused / -4.8% / -5.1% / -5.8% / refused | -12.8% / -14.3% / -8.9% |
| round-ended rod 4:1 | 10 | +4.1% / +1.9% / +1.6% / +1.5% / +1.5% | -1.2% / -2.4% / -2.5% |
| round-ended rod 4:1 | 100 | +1.3% / +3.8% / +3.9% / +3.1% / +0.9% | -3.3% / +1.9% / +4.1% |
| round-ended rod 4:1 | 300 | +0.5% / +7.9% / +11.8% / +9.8% / +3.9% | +1.3% / +11.1% / +12.7% |
| round-ended rod 4:1 | 1000 | -1.8% / refused / refused / refused / refused | - / - / - |

*Refused* means the grid it needs is too large for the computer it ran on (12 GB graphics card), or the
Reynolds number on the part's width is over 1000 in that position. The tool then gives no force.

Against Zastawny and others the prolate spheroid's drag is much further off, always too high:

| Re | Drag difference at 0 / 30 / 45 / 60 / 90 degrees | Lift difference at 30 / 45 / 60 degrees |
|---|---|---|
| 10 | +26.4% / +23.0% / +20.6% / +19.2% / +17.8% | +1.0% / +0.7% / +2.8% |
| 100 | +20.6% / +14.5% / +11.3% / +9.7% / +7.3% | -7.6% / -2.5% / +3.2% |
| 300 | +17.6% / +8.7% / +6.4% / +4.4% / +0.3% | -6.5% / -5.2% / -4.7% |

The two published formulas disagree with each other by up to about 20% in drag, most of all end on. That
position was therefore solved a third way: OpenFOAM `simpleFoam`, laminar, second order, on a body-fitted
axisymmetric mesh of 120 by 160 cells reaching 40 diameters out.

| Prolate spheroid end on | OpenFOAM | This tunnel | Sanjeevi | Zastawny |
|---|---|---|---|---|
| Re 10 | 3.846 | 3.883 (+0.9%) | 3.751 | 3.07 |
| Re 100 | 0.807 | 0.823 (+2.0%) | 0.813 | 0.68 |
| Re 300 | 0.423 | 0.434 (+2.6%) | 0.432 | 0.37 |

A coarser mesh at Re 100 and a finer one at Re 300 changed the OpenFOAM values by less than 0.1%, and the
same setup gives a sphere at Re 100 a drag of 1.088 against 1.092. So Zastawny's drag formula is the one
that is off end on. Tilted positions were not solved this way. The lift of the two formulas agrees.

Sharp-edged discs facing the stream were solved the same way, on their diameter as the width:

| Disc | Re | OpenFOAM | This tunnel, 10 cells |
|---|---|---|---|
| 0.10 diameters thick | 10 | 3.959 | 3.795 (-4.2%) |
| 0.10 diameters thick | 40 | 1.857 | 1.895 (+2.0%) |
| 0.10 diameters thick | 100 | 1.265 | 1.329 (+5.0%) |
| 0.05 diameters thick | 100 | 1.269 | 1.374 (+8.2%) |

`python -m benchmarks.openfoam.axisymmetric` repeats all of these OpenFOAM values.

Against Sanjeevi's formula the worst drag error is 11.8%, on the round-ended rod at Re 300, so the label
was raised from 10% to 15%. The rod therefore set the present label and is no test of it. These drag
errors do not grow with the Reynolds number up to 1000, but the rod is the most slender part tried
apart from the 2-D cylinders. The worst lift error is 14.3%, on the flat spheroid at Re 1000. Lift
carries no label of its own.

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

- Lift on anything but the three shapes above. Side force and moments: signs, axes and symmetry only.
- Cones, wings, parts more slender than 4:1, tilted discs, plates thinner than 0.05 of their width and
  assemblies inside the accepted range.
- Surface roughness, ground, rotation, heat and compressibility are not modelled.
