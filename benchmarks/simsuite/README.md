# simsuite — unified simulation benchmark harness

Every solver family contributes one bench module: `benchmarks/simsuite/<domain>_bench.py`.

## Contract

Each bench module exposes:

```python
def run(quick: bool = False) -> list[dict]
```

returning one dict per benchmark case:

```python
{
  "domain": "fea_static",        # solver family key
  "case": "cantilever_tet10",    # unique case id within the domain
  "setup_s": 0.12,               # geometry/doc build time
  "mesh_s": 1.40,                # meshing time (0.0 if N/A)
  "solve_s": 3.90,               # solver time
  "total_s": 5.42,               # wall clock for the whole case
  "metric": 1.02e-3,             # the measured quantity (deflection, freq, Sxx, ...)
  "ref": 1.00e-3,                # analytic / reference value (None if regression-only)
  "abs_err": 2.00e-5,            # abs(metric-ref), in the measured units
  "rel_err": 0.02,               # abs_err/abs(ref) (None at zero or without a comparison)
  "status": "ok",                # ok | fail | skip
  "detail": "",                  # free text (skip reason, failure message, units)
}
```

Rules:
- The runner derives both errors from the measurement and reference and checks
  any supplied error against them. A successful comparison needs a finite
  measurement. A zero reference uses absolute error in the original units.
- Use one row per unique (domain, case). Include units, the acceptance rule
  and any limitations in `detail`. Explain every skip and failure.
- `quick=True` must finish the whole module in under ~60 s (coarse meshes) —
  used for smoke runs. Full mode is the timing baseline.
- **Resource guard**: `run_all.py` installs `resguard` (this dir) before any
  module loads — it caps solver thread pools to a fraction of the machine's
  cores, watchdogs the RSS of the whole process tree (ccx/foam children
  included), tells the engine to plan its solves for 70 % of the budget, and
  aborts the run before the OS starts swapping. Budgets scale
  with the host (defaults: 50% of RAM, 75% of cores, 6 GB OS headroom) and are
  tunable via `SIMSUITE_MEM_FRAC` / `SIMSUITE_MEM_CAP_GB` / `SIMSUITE_HEADROOM_GB`
  / `SIMSUITE_CPU_FRAC` / `SIMSUITE_RLIMIT` — so the same suite runs on a 16 GB
  laptop, this 32 GB desktop, or a CI box unchanged (Linux/Windows/macOS).
- A case whose peak memory could exceed a few GB must gate itself:
  `import resguard; resguard.install()` then `if not resguard.fits(est_peak_gb):`
  emit that case with `status="skip", detail="resguard: needs ~N GB"`.
  Between heavy cases, call `resguard.check()`.
- Run the engine **in-process** (`CHUDWARE_ENGINE_DAEMON=0`, services/dist lib via
  `services.mcp.core_bridge`) — never against a live daemon/GUI.
- No load-bearing constants from memory: analytic references carry a comment
  citing the formula (Euler-Bernoulli, Kirsch, Lamé, ...).
- Timing collected while other processes hammer the box is smoke-only; the
  authoritative baseline is a serial `run_all.py` pass.

## Running

```bash
.venv-mcp/bin/python benchmarks/simsuite/run_all.py            # full baseline
.venv-mcp/bin/python benchmarks/simsuite/run_all.py --quick    # smoke
.venv-mcp/bin/python benchmarks/simsuite/run_all.py --only fea_static,em_wave --require-all --out /tmp/verification
```

Results land in `benchmarks/simsuite/results/<UTC-timestamp>/results.json` plus
`REPORT.md` unless `--out` redirects them. The report includes timing,
reference comparisons, case details and module errors. Unknown module names,
empty modules, malformed results, failures and runs with no executed cases
return nonzero. Optional skips are allowed by default when other cases run.
Use `--require-all` to treat every reported skip as a failure.

An `ok` row only meets that case's own criteria. Some rows measure performance,
compare trends or use the same solver on a finer mesh. Read the case definition
before treating a reference as independent. A successful run grants no
[credibility tier](../../docs/simulation/ACCREDITATION_PROGRAM.md).

Provenance identifies the checkout commit and tracked changes, Python version,
platform and SHA-256 of the library opened through the in-process core bridge.
Unavailable fields are null. A checkout can use a separately built engine.
Record external solver binaries, model revisions and run configuration
separately for review. Reports can contain local host names and paths.

## Bar under a change of scale

`--only fea_scale --require-all` checks a clamped, homogeneous 4:2:1 bar at
10, 100 and 1,000 mm length. Quick mode uses the two endpoints. The same
dimensionless tetrahedral mesh at each length separates unit errors from
changes in geometry approximation. These tests bypass CAD import and remeshing.

* With zero Poisson ratio, inward end pressure gives the exact affine solution
  `u_x = -p x / E` and `stress_xx = -p`. The benchmark compares every node and
  the signed force and moment at both the load and support.
* Fixed end temperatures of 20 and 120 °C give a linear field and Fourier flux
  magnitude `100 k / L` with L in metres. Both static and thermal patch tests
  require maximum normalized error below 1e-8. The denominators are tip travel,
  pressure, resultant magnitude, resultant times length, 100 K and exact flux.
* The longitudinal mode has shape `sin(pi x / 2L)` and frequency
  `sqrt(E / density) / (4L)` in SI. Match by shape with a nodal modal assurance
  criterion of at least 0.90 and require frequency error below 1%. All eight
  sorted frequencies times length must agree within 1e-6 relative error on
  corresponding grids. The full run also checks that axial frequency error
  decreases through 8, 12 and 16 cells along the 100 mm bar.

These are numerical regression thresholds for this idealized problem. A
real component needs its own materials, constraints, convergence study and
test correlation.
