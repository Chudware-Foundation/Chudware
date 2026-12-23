# Checks for PR 834 (bolts and welds in the Contact study)

Scripts and saved figures only; the code is on `feat/contact-study-real-parts`.

The shell scripts expect these files in `~/.cache/contact-real-parts` and a checkout of the feature branch
in `~/Repositories/worktrees/contact-real-parts` with its Python environment in `.venv-mcp`.

| File | Use |
|---|---|
| `build.sh` | Builds the engine, its tests and the app |
| `round5.sh` | Fetches the newest pushed commit, builds it, runs the engine, live and assistant tests and the click test in dark and light |
| `round6.sh` | Same build, then the click test and the seven saved joints compared with `ref_51822d0eb.json` |
| `ref.sh <tag> run <out.json> [part of a case name]` | Solves the saved joints of `joint_ref.py`. Give a full path for the output |
| `python joint_ref.py diff <a.json> <b.json>` | Lists every figure that differs by more than 0.1 % |
| `loose.sh <tag> 3 2 1.5 1.2 1.0 0.85 0.7` | The loose steel pin at each contact mesh size. `PUSH` sets the force, `CUT` the tool height |
| `lt.sh <tag>` | Runs the live loose-pin test and prints its values |

The figures are what our solver gave at that commit, not reference values:

- `pin with 0.2 mm clearance` is wrong in both files. By hand the pin's top moves 0.333 mm plus bending.
- `ref_51822d0eb.json` holds the corrected dowel case. The dowel may be affected by the same fault.
- `ref_b85de2e51.json` has no dowel case, because its model was built wrong.
