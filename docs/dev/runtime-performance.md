# Modeling performance and memory

## Handoff for the next performance pass

As of 15 December 2026, the changes are in the shared working tree. Keep
the screenshot, agent tool, packaging and other concurrent work separate
when reviewing the diff. The timing tables below compare specific builds
on one development laptop. No single multiplier describes the whole app.

* Start with `tools/profile_resources.py` and `tools/perf_regression.py`.
  Use a fresh release build and keep benchmark output outside the checkout.
  The previous native runs passed 62 selected tests on Windows and 60 on
  Linux under WSL before the last boundary selection changes. A broader
  repeat passed 29 and 25 tests respectively before it was stopped to
  hand off. The final selection source and tests were compiled separately
  with MSVC and GCC. Each passed all 23 cases and 2,545 assertions.
  The final Linux selection comparison also matched all 753 baseline
  results with AddressSanitizer, leak detection and UBSan enabled.
  Rebuild the regular targets before the next integration run. Prioritize
  the `mesh_fea`, `sim` and `topopt` suites. Native GUI checks used CEF off.
* See [Point-force lists](#point-force-lists) for the shared exterior-node
  search and checks of nodal forces, resultants, moments and peak memory.
* For cold jobs, repeat `heavy_mix` on an idle host. The caller's CPU
  timer excludes the isolated fillet worker. A Windows job accounting
  check showed one geometry worker and its console host per fillet, with
  only the engine left after the call. Include child CPU when evaluating
  changes to that path and keep the worker's crash and deadline handling.
* Check temporary disk use as well as private commit for large undo
  histories. See [Undo and electronics edits](#undo-and-electronics-edits).
  Repeat on a memory-limited Linux host and on Windows with the intended
  renderer and install layout before setting release thresholds.

## Reproduce the measurements

Use release builds, the same display quality, OCCT version, thread settings and
hardware. Run each build in a fresh process. The profiler records the library path
and digest. Keep its JSON outside the checkout. The examples use three solver
threads and leave the machine-wide settings unchanged.

```powershell
$env:CHUDWARE_LIBCHUDWARE = (Resolve-Path build/windows-occt/bin/libchudware.dll).Path
$env:CHUDWARE_SIM_THREADS = $env:OMP_NUM_THREADS = '3'
$env:OPENBLAS_NUM_THREADS = '1'
& .venv-mcp/Scripts/python.exe tools/profile_resources.py --cycles 6 --reads 8 > "$env:TEMP/chudware-resources.json"
```

```sh
export CHUDWARE_LIBCHUDWARE="$PWD/core/build-occt-linux/bin/libchudware.so"
export CHUDWARE_SIM_THREADS=3 OMP_NUM_THREADS=3 OPENBLAS_NUM_THREADS=1
.venv-mcp/bin/python tools/profile_resources.py --cycles 6 --reads 8 > /tmp/chudware-resources.json
```

The script runs a private in-process engine. It builds and saves a filleted
bolt-circle plate with a datum, verifies zero feature executions on each warm
reopen, activates it, checks mass and bounds, alternates face selections, varies
the draft direction, edits the datum and closes the document. For a wall study,
run again with `--cycles 1 --reads 3 --thickness-mm 0` for automatic spacing
or use `--thickness-mm 6.25` for a requested spacing. Two different wall
thresholds must use the same sample set. Use `--fresh-wall-mm 0` separately
to measure both plates immediately after modeling, before any draft study.
For each plate, the output includes the first and repeat times, sample count,
memory use and report and overlay hashes.

Use `--pipe-flow` to profile a 10 mm diameter, 60 mm long cylinder of water
on the Z axis. The first case runs 41 steps at 28 cells across for a larger
memory sample. The next two run to convergence at 12 cells across, at
Reynolds numbers 30 and 50,000. The script checks the step limit or convergence,
pressure drop and pressure profile. Compare `report_sha256` within each platform.
The hash excludes the engine build ID and worker count, which are recorded
separately. `CHUDWARE_LBM_THREADS` can lower the study thread limit.

For the separate history test, use `--checkpoint-bodies 1000` in a fresh
process. The fixture has 1,000 disjoint 10 × 9 × 2 mm boxes, spaced 12 mm
apart. The test saves twice without editing, closes the file, reopens it and
changes the height of the last box and then the middle box to 6 mm. It checks the volumes, a
complete checkpoint restore, no features executed on open and one per edit.
The file stays under the same profile so the engine can verify its provenance.
Opening a copy from an unrelated profile can require a fresh solve.

Use `--live-copies 10` to open ten copies of the detailed plate and keep
four revisions of each. The first pass changes a datum. The second changes
body colors. The profiler reads every publication again before closing the
documents and checks that its bytes still match. Compare distinct mesh
bytes, shared mappings and fallback files separately from process memory.

Use `--assembly-copies 8` to insert eight independent instances of one
plate. The profiler checks the complete mesh after three activations,
three mate solves, three rebuilds and five moves of the middle instance.
It then explodes the assembly, collapses it, saves and reopens. It saves
a recovery copy before the next solve, moves the part again and checks
that the recovery copy still shows the earlier position. Compare
the SHA-256 of each corresponding display between builds. Compare the
two close snapshots against `initial_closed` for lingering publications.

Use `--kicad-catalog` with the same installed KiCad symbol and footprint
tables on both builds. Start a fresh process for each run. The first
search builds the in-process index. The operating system may have already
cached the files. Compare the per-phase SHA-256 values before comparing
times. These cover complete replies, including the order of returned
records and resolved definitions. Changing library versions can change
those results. The profiler checks repeated replies within each run and
prints counts and hashes without including library contents.

* Compare first reads with first reads and repeated reads with repeated reads.
  A warm reopen includes file and cache validation. Use
  [perf_regression.py](../../tools/perf_regression.py) for cold modeling operations.
* Report medians and p95. Process CPU time includes all worker threads. It can
  exceed elapsed time. On Windows the process timer can read zero for very
  short calls. Use the elapsed times for those. Neither measure includes a
  separate GUI or daemon process.
* Compare memory **after close** across cycles. A high-water mark covers the
  whole process lifetime, including fixture creation. CPU allocators, thread
  pools and OCCT may keep reusable pages after a document closes.
* On Windows, compare private commit, working set and handles. On Linux, compare
  anonymous and total resident memory, threads, file descriptors and named
  shared-memory objects. Both platforms also report desktop fallback files.
  When Linux private file transport is selected with `CHUDWARE_CELL_STATE`, the
  profiler uses a temporary state directory and counts those files too.
  GPU memory and external processes need separate measurements.
* For each wall threshold, compare `mesh_sha256` and `report_sha256` between
  builds. The report hash excludes the process-specific file or mapping name.
  `memory.max_increase` shows the largest increase in bytes sampled during the
  call at roughly 30 ms intervals, plus a final sample. A short spike can fall
  between samples. Reading and hashing the overlay happens after measurement.
  For each history phase, add `memory.initial` to `memory.max_increase`
  for the same counter to get the sampled process peak.

## Measured example

This comparison used two local MSVC release builds on the same Windows 11
laptop (Core i7-9750H, 32 GiB, OCCT 7.9.3, CPython 3.13.15), with the thread
settings above. The library SHA-256 prefixes were `d89b21c517f4` and
`670136823d2d`. Both were working builds. Other changes and concurrent work
on the machine can affect times. Compare initial and repeated work separately
and establish thresholds on the target system.

Six open/edit/close cycles with eight reads each gave six first reads and
42 repeat reads. Times are elapsed milliseconds, including response decoding.

| Operation | Before median | After median | Before p95 | After p95 |
|---|---:|---:|---:|---:|
| Warm open | 187.58 | 141.29 | 208.66 | 172.69 |
| First face query | 40.31 | 37.47 | 55.68 | 41.72 |
| Repeated face query, alternating sides | 40.63 | 0.29 | 49.22 | 0.45 |
| First mass calculation | 27.51 | 27.66 | 44.43 | 50.45 |
| Repeated mass calculation | 28.20 | 0.44 | 30.70 | 0.63 |
| Repeated document activation | 20.85 | 1.43 | 24.05 | 2.37 |
| Repeated bounding box | 1.27 | 0.23 | 1.93 | 0.28 |
| Draft with a new pull direction | 66.79 | 17.01 | 77.77 | 23.15 |
| Datum edit | 37.47 | 25.94 | 40.56 | 27.95 |

Process handles after close rose from 480 to 520 over the original run.
The revised build ended every cycle at 472. Peak process commit was
357 MiB before and 314 MiB after.

For cold workloads, alternating between two private engines reduced the effect
of build order. Twelve batches ran two samples per operation in each build
and one warm open per build. Each batch swapped which engine ran first for
each operation. Boolean cut medians were 198 and 197 ms. The mixed modeling
workload went from 529 to 500 ms, with process CPU time increasing from 711 to
766 ms. The individual fillet went from 306 to 290 ms. Small differences
changed sign across individual runs. Recheck on an idle machine before using
these numbers as a release threshold.

### Meshing spline surfaces

The display mesher scales the two directions of a spline or extruded surface by how far
each one can go before the surface bends too much. Before, both used the same scale, so a
wing skin was cut as finely along its span as around its nose. The scale is the one that
needs the fewest triangles over the whole face, and a face that gains little keeps the old
one. Never take it from the tightest bend alone: one kink in a thin tube then cuts the way
around the tube ever finer, and the mesher does not finish. Rescaled faces also use a
smaller angle inside the face, because the reported volume is measured on this mesh. It
shrinks with the square root of the rescaling, down to the edge angle, so it never costs
more triangles than the rescaling saves.

1,262 bodies from real documents were meshed with both versions, one body per process with
five in parallel. 124 of them changed, and the figures below cover those:

| | Before | After |
|---|---|---|
| Meshing time | 56.0 s | 26.8 s |
| Triangles | 2.39 M | 1.97 M |
| Faces without any triangle | 1,773 | 0 |
| Bodies whose volume is off by more than 0.1% | 30 | 25 |

An aileron that opened in 9.5 s now takes 0.45 s. Another 279 random kinked tubes, lofts and
wavy sheets took 884 s before and 713 s after, and none stopped finishing. `test_geom_aicm`
holds a lofted wing, a swept tube, a coil spring and a kinked tube to a triangle budget, and
the wing and tube to the display tolerance and the volume.

### Corners beside holes that touch a side

Linux meshes the faces of the display with Delabella, which reads the triangles from a convex
hull. Where all points of a face are on one circle, as on the corner a hole leaves when it
touches two sides of a block, rounding can break that hull. OCCT's copy does not notice. It
takes the start of the next step from memory that was never set: most often it crashed, which
the engine survived but the face had no triangles, and sometimes it ran in a circle without
end, so the edit took until the 20 minute limit for one step. An 8 mm block with an 8 mm hole,
placed 0.1 mm from the origin, lost its top and bottom that way.

`core/geom/delabella.cpp` is the same algorithm with a check after every point. In a closed hull
the faces a point sees have an outline of two edges more than there are faces, and it passes
each corner once. When that fails, Watson meshes the face. The check is exact and costs nothing
that can be measured; never replace it with a time limit, or the mesh depends on how busy the
computer is. Keep the arithmetic and the order of the steps, because the triangles follow from them.

### Wall thickness and printability

A check of a part with several bodies measures every body, and more than once: `dfm_check`
three times, and again for each trial fix. The engine kept only six studies, so with seven
bodies or more it measured all of them each time. It now keeps as many as its limit allows and
shares them with the copies in which fixes are tried. It also keeps just the last four published
fields, and a Python check that finds an earlier one gone asks for it again. Before, the wall
checks of a part with more than four bodies failed on the missing file.

| Imported STEP file, seconds on Linux | 12 bodies, 242 faces | 16 bodies |
|---|---:|---:|
| `dfm_check` | 12.3 → 5.6 | 13.7 → 10.0 |
| `design_review` | 11.5 → 5.3 | 13.0 → 9.7 |
| `find_stress_risers` after a wall study | 5.7 → 0.4 | 4.3 → 0.5 |

The new times include the trial fixes, which did not run before because their fields were gone.
The fields are the same to the last bit.

A separate `--cycles 1 --reads 3 --thickness-mm 0` run measured automatic wall
sampling on 242,818 vertices. The first study took 50.24 s before and 5.97 s
after. Process CPU time fell from 106.42 s to 18.25 s. Peak sampled private
commit **above the start of that call** fell from 632 to 47 MiB. Changing the
threshold took 134 ms before and 45 ms after. Both report hashes and both
overlay hashes matched between builds.

The input mesh can depend on the preceding operations. The following single
runs used `--fresh-wall-mm 0` immediately after modeling. The first plate
is 160 × 160 × 12 mm with 24 holes of diameter 6 mm on a 140 mm pitch circle.
The second uses the filleted plate from the open/edit workload. Both report
and overlay hashes matched for both plates and both wall thresholds.

| Plate | Samples | Elapsed s before → after | Process CPU s before → after | Extra private MiB before → after |
|---|---:|---:|---:|---:|
| Perforated | 123,598 | 18.53 → 1.29 | 19.81 → 1.69 | 530 → 21 |
| Filleted | 242,818 | 51.67 → 4.75 | 102.42 → 10.72 | 593 → 50 |

The printability test used three radius-10 icospheres with five subdivisions,
centered at x = −25, 0 and 25 mm, with 61,440 triangles in total. Running
`analyze_printability` with default settings took 8.02 and 7.93 s in the
original process and 4.84, 3.42 and 3.39 s in the revised process. Peak
private commit stayed near 200 MiB in both runs. The full 6,160-byte JSON
results matched. Test the per-face grouping separately on triangle soups
with many distinct face IDs.

For an assembly nearly all of `mesh_wall_thickness` is the search index over the surface. It has a tree for each
direction that the faces point in, and only trees of 262,144 points or more were built on several threads. An assembly
of plates and holes has many trees just below that. Small trees are now built side by side. A vertex shared by flat
triangles went into the index once for each of them, half of all entries; it now goes in once per normal. With 1,000
components, 3.1 million triangles and 20,000 points to measure, the call takes 1.6 s instead of 2.6 s on a shared
laptop. The replies for that assembly and for 150 random meshes are identical.

Three quarters of a wall study went into the ball that shrinks until it fits between a sample and the wall across from
it. That took about five searches over the whole surface for each sample. Every sample across has exactly one ball that
touches both points, so one search for the smallest of these balls finds where the shrinking ball must end. Where several
samples are about equally near, as in bores and balls, the order of the steps decides, and the shrinking ball still runs.
The samples are also measured along a space-filling curve, so each search starts from the wall that the previous one
found. About 700 tool calls that measured for 0.3 s or more on real and generated parts spent 1,617 s of processor time there
instead of 2,681 s. Rings gain the least: the worst one takes 9% longer.

| Imported STEP file, processor seconds on Linux | Before | After |
|---|---:|---:|
| `wall_thickness`, 20 bodies | 41.6 | 23.2 |
| `wall_thickness`, large part | 25.6 | 16.3 |
| `dfm_check` for milling, 20 bodies | 42.1 | 23.4 |
| `dfm_check` for FDM, many trial fixes | 25.2 | 17.0 |

The thicknesses, the points across and the order of the samples are the same to the last bit. A change to this search has
to keep that: `test_wall_thickness` compares it with a ball that looks at every sample in each step.

The mesh is refined until its samples are close enough together. The refined mesh was a second copy beside the first, in
buffers that had grown to twice their size. The number of samples is known by then, so the mesh is now refined in
place, in buffers of the right size. A study is found again by the hash of the display body instead of by a second
packet of it (34 MB for a plate with 1,600 holes), and Python reads the field from the packet without copying it. On that plate
`wall_thickness` peaks 225 MB above its start instead of 250 MB, and 30 MB less stay afterwards. Most of the peak is the
mesh of the samples and the search index.

Later the field was written from the arrays of the mesh, without a packet beside them. Refinement now lists only the
triangles that it splits, 13,000 of 813,000 on this plate, and the set of counted edges holds 4 bytes for an entry instead of
8, in a table that fits. The search trees are made of the samples themselves, so no second copy of those is needed. In
the daemon this plate now peaks 153 to 161 MB above its start instead of 180 to 214.

### Long feature history

On the same machine, a single 1,000-body run compared the original build
with `48cfeede1304`, which also includes the revised checkpoint reader.
The memory columns are the sampled **total process private commit** during
each operation, in MiB. The time columns are elapsed seconds.

| Operation | Before MiB | After MiB | Before s | After s |
|---|---:|---:|---:|---:|
| Build | 1,369 | 255 | 8.67 | 4.64 |
| Save | 1,763 | 410 | 18.28 | 11.93 |
| Repeat save | 1,620 | 378 | 8.58 | 2.39 |
| Warm reopen | 1,617 | 235 | 12.57 | 2.36 |
| Edit last box | 1,409 | 252 | 0.81 | 0.70 |
| Edit middle box | 2,259 | 290 | 4.92 | 1.02 |

Editing the last box had similar latency in the two runs. The middle edit rebuilds
more of the checkpoint tables even though it executes only one feature.
The file size was 26.5 MiB in both runs. Each retained all 1,000 checkpoints.

### Long chains of cuts and bosses

Every box or cylinder feature used to re-check, re-merge and re-measure the whole body, so a
part made of a few hundred of them cost the square of its length. A feature now checks only
the faces it made, skips the face merge when no two neighbouring faces could join, and looks
for contact only near the tool. A forearm frame with 220 primitives rebuilds in 8.5 s instead
of 21.5 s, with the same volume to the last bit. Over 300 real parts rebuilt from their
features, the total went from 448 s to 408 s with identical volumes and feature statuses.

Skipping the merge also skips the copy it made. The copy stored flat-face boundary curves that
the original leaves to be computed, so on a few parts the mesher picks other diagonals on flat
faces; vertex and triangle counts do not change.

When faces do have to be merged, the merge copies the body, so the next feature shares no face
with it. The rebuild therefore remembers which bodies it has already found valid, and before and
after a merge checks only the faces the step made or may have edited. Closed cavities that no
step touched are not placed again: checking 17 of them against each other took about a third of
the rebuild of one tube frame. Extrudes also skip the inside-out test for solids of known
positive volume, as boxes and cylinders already did. Over 61 parts with many booleans, opening
with a full rebuild went from 297 s to 262 s, and the tube frame from 36 s to 25 s, with
identical meshes, volumes and feature statuses.

The reply to an edit then used to check every changed body whole again. It now takes the
verdict from the feature that made the body, or checks only the faces the body does not share
with one an earlier reply found valid (`CompileResult::valid_given`, `exact_geometry_stats`). A
body with a closed cavity is still checked whole unless its feature already did. `eval_check`
takes the reply's verdict too, and flat faces with more than 16 simple holes are checked in
parts. Milliseconds on a plate with 110 to 120 features, medians of three alternating runs:

| Operation | Before | After |
|---|---:|---:|
| Add a boss | 211 | 148 |
| Add a hole | 204 | 129 |
| Change the last hole | 306 | 197 |
| `eval_check` | 202 | 21 |

A flat face that gains a hole used to be checked with all its older holes. Holes that the valid
body before had, edge for edge and in the same outline, are now left out unless a new one
reaches them. On the same plate this took adding a boss from 121 to 106 ms and a hole from 134
to 107 ms, and changing the last boss from 176 to 109 ms and the last hole from 240 to 106 ms.

### Sketches with many holes

An extrude or sweep of several sketch regions used to fuse their solids one by one, so each
of a plate's holes was intersected with all the earlier ones. A solid whose enclosing box misses
the others now joins them without a boolean, in the place the boolean would have given it
(`geom::fuse_all`). Solids that may meet are still fused.

One plate with a through cut of n circles, seconds, on a 22-thread Windows laptop. The 100-hole
times are medians of three alternating runs, the 400-hole times are single runs.

| Operation | Before | After |
|---|---:|---:|
| Build, 100 holes | 3.82 | 1.07 |
| Change the thickness, 100 holes | 3.94 | 0.82 |
| Build, 400 holes | 39.28 | 5.42 |
| Change the thickness, 400 holes | 40.42 | 4.78 |

Eight models with through, blind, tapered, two-direction, overlapping and separate-body extrudes
gave the same masses, faces, edges, owners and STEP files.

### Editing plates with hundreds of holes

Any edit of such a plate cuts all holes again. Three steps took most of that time:

* **Finding the picked regions.** Every picked point was tested against every region of the sketch,
  so the time grew with the square of the number of holes. The nearest region is now tested first,
  and the others only when the point is not in it (`resolve_profile_faces`).
* **The cut.** The kernel splits the faces where the solids meet, then rebuilds every solid from
  them, also the plugs that fall out of the holes and the tools. `geom::CutOperation` puts the
  target together straight from the faces that stay. It leaves the cut to the kernel when tools
  overlap, when a face belongs to two tools, or when the faces that stay do not close up.
* **The validity check.** The faces are checked in groups side by side, each group by a
  `BRepCheck_Analyzer` of its own (`geom::faces_valid`). Do not use the analyzer's own parallel mode
  for faces that share a wire: in four runs of up to 100 edits under load it called valid faces
  invalid 3 to 13 times each, and two of the runs ended in a crash.

Changing the thickness of a plate with n through holes from one sketch, or with n rectangular
pockets, milliseconds until the reply, medians of five alternating runs on a 22-thread Windows
laptop that was also running other work:

| Plate | Before | After |
|---|---:|---:|
| 100 holes | 359 | 284 |
| 400 holes | 2059 | 1009 |
| 900 holes | 8718 | 2262 |
| 100 pockets | 1190 | 808 |
| 225 pockets | 3692 | 1834 |

Hole features and patterns pick no regions and gain little: 0 to 20 % with 100 and 400 holes. Holes that
are features of their own are under [Plates with hundreds of hole features](#plates-with-hundreds-of-hole-features).

11,000 random cuts gave the same result as `BRepAlgoAPI_Cut` to the byte, with the same history.
600 random plates with holes, rings, pockets, bosses and stray picks, each built and then edited,
gave the same replies and display meshes as before.

### Plates with hundreds of hole features

Every hole feature is a cut of its own, so an edit of the first feature makes n cuts in a plate with up to
n holes. In each of them the kernel looked at every earlier hole again. These steps are now left out or
done once:

* **Which wires are holes.** A face is split by classifying each of its wires. `geom::CutMemory`
  remembers the answers for the length of a compile, and `geom::CutOperation` splits faces with eight
  wires or more itself, in the kernel's order. It leaves a face to the kernel when a wire lies inside
  the face without bounding it, or when no face surrounds a hole.
* **Tolerances.** The kernel's last step checks the curves of the whole result and then changes only new
  edges and vertices. It now gets only the faces and wires that have some.
* **Inside out or not.** The cut of a hole feature now takes the answer from `outward_solids`, as the cuts
  of other features did.
* **Measuring for a pick.** A hole on "the top face" measures every face. `MeasureOnce` keeps the
  size and centroid of each face and edge for the length of a compile.

Seconds and, in brackets, CPU seconds of one Linux daemon on a 12-thread machine that was also running
other work. The runs took turns: medians of three for 300 holes, means of two for 600.

| Step | 300 holes, before | After | 600 holes, before | After |
|---|---:|---:|---:|---:|
| Add the holes in one batch | 8.6 (28) | 5.3 (17) | 35.3 (95) | 20.7 (54) |
| Change the thickness, the first feature | 8.2 (28) | 4.7 (18) | 35.5 (92) | 20.3 (50) |
| Switch to a configuration of another thickness | 8.7 (28) | 5.1 (18) | 34.0 (95) | 23.0 (55) |

Memory stays the same: with 600 holes the process peaks at 173-181 MB, 283-289 MB and 381-392 MB in these steps.
With 1,000 holes the steps took 76, 98 and 77 s and peaked at 331, 575 and 803 MB.

The time still grows with the square of the number of holes: what is left is mostly the kernel's
intersection of the tool with the plate. The same holes as a pattern are one cut, and much faster.
Merging separate holes into one cut was not done: the order of wires and faces in the result could change.

24,376 random cuts in 912 chains gave the same result as `BRepAlgoAPI_Cut` to the byte, with the same
tolerances and history. 320 random parts with failing and suppressed features, edits, undo and configurations, and
random cuts in 16 models, gave the same statuses, warnings, face ids, owners, areas and saved files as before.

### Editing plates with hundreds of pockets

A plate with n pockets has about four times as many faces and sketch lines as one with n holes.
These steps took the most time when it was edited:

* **The cut that removes nothing.** A blind cut without a direction starts on its face and first goes
  away from the body, then turns round when nothing was removed. The first cut is now skipped when
  boxes and one point show that the tool is outside the body (`geom::surely_apart`). Anything less
  clear is still cut to find out.
* **Building the solid.** The kernel looks through all edges of a face for each of them, and
  classifies the finished solid once more. When the remaining faces form one shell that uses every
  edge once in each direction, `geom::CutOperation` puts them together itself, in the kernel's order.
  When they do not close up at all, the whole cut is left to the kernel.
* **The shell check.** `surely_closed` looks at each edge once. `BRepCheck_Shell` only decides
  about the shells that fail it.
* **Which lines are fully defined.** The Jacobian of a large sketch is built sparse and factored once
  for the degrees of freedom and the line colors. Four random probes find the variables that cannot
  move, and the others take one solve along the elimination tree each (`RowSpace::freedom`).
* **Names in a sketch.** The ids of lines, points and constraints are checked without
  regular expressions.

Changing the thickness of a plate with n rectangular blind pockets from one sketch, milliseconds until
the reply, medians of five alternating runs on an otherwise idle 22-thread Windows laptop:

| Plate | Before | After |
|---|---:|---:|
| 100 pockets | 353 | 207 |
| 225 pockets | 938 | 473 |
| 400 pockets | 1844 | 876 |
| 900 pockets | 6098 | 2215 |
| 100 pockets, fully dimensioned | 360 | 217 |
| 400 pockets, fully dimensioned | 1767 | 927 |

27,200 random cuts gave the same result as `BRepAlgoAPI_Cut` to the byte, with the same history,
except one where the kernel gives either of two results from one run to the next. 540 random parts
gave the same replies and display meshes as before, but for the last digit of one bounding box. 1,500
random sketches gave the same degrees of freedom, statuses and redundant constraints, except one that
gets one joined corner more in some runs of either engine: its trial solves have a time limit.

### Memory per edit of a plate with many holes

Each edit of a plate with 900 holes kept 18 MB more, for undo and for edits further back. 85% of that was
the display mesh of the old top and bottom. Their mesh follows exactly from the nodes along the edges, and
those stay on the walls of the holes. So `PastMeshes` takes the mesh off flat faces that are no longer
shown, within the limits under [What the caches retain](#what-the-caches-retain), and a compile that returns to such
a body makes it again (`geom::FlatMesh`). A mesh that could not be made again bit for bit stays.

Memory in use, and anonymous and shared memory after `malloc_trim`, of one engine process in MB:

| Step | In use, before | In use, after | Process, before | Process, after |
|---|---:|---:|---:|---:|
| 900 holes in one batch | 399 | 264 | 432 | 300 |
| 20 further holes, one by one | 757 | 330 | 875 | 540 |
| Save | 757 | 331 | 876 | 540 |
| 20 undos | 762 | 336 | 915 | 618 |

The released Linux daemon uses tcmalloc. Anonymous and shared memory of such a daemon in MB, 24 at the start, with no
trimming by hand:

| Step | 324 holes, before | After | 900 holes, before | After |
|---|---:|---:|---:|---:|
| All holes in one batch | 114 | 96 | 425-428 | 285-287 |
| Further holes, one by one (25 and 20) | 300 | 192 | 809-820 | 430-448 |
| Save | 328 | 202-208 | 1,130 | 629 |
| Back to the first state and forward again | 327 | 209-215 | 1,133 | 632-638 |

The batch gained from the owner tables: each of the 900 states has one with a row for every face and edge.
Most of what it still keeps is the topology of those states, which an edit in the middle starts from.

An edit takes as long as before, 440 ms of CPU time. An undo or redo took 190 ms and now takes about 130 ms, though
it may have to make a mesh again: it no longer integrates the volume of a body that an earlier build measured.

Meshes are only taken off while nobody can read shapes without the document's lock (`UnlockedShapeUse`): a recovery
save, a dry run, a drawing, or a build that was given up. 580 random histories of up to 40 steps (108 of them cut short
by the test script) gave the same replies, display meshes and saved files as before, 420 of them with a budget of zero.

Only flat faces with many edge nodes gain. Curved faces keep their meshes, which take the full meshing time to make
again: an imported part with many rounded faces keeps 7 MB for each hole drilled through it, as before.

### Countersunk, counterbored and pointed holes

A hole feature needs one cutting tool per hole, and all but plain flat ones are fused from two or
three pieces. That fuse took two thirds of the time for a plate with 100 countersunk holes.

* **One tool.** `geom::make_hole_tools` fuses the tool once, at the origin, and copies it to each hole.
* **No fuse for tools that lie apart.** `geom::combine_tools` collects them in a compound when their
  boxes miss each other. The kernel's fuse gives the same solids in the same order; 800 random plates
  cut with either came out the same to the byte. Tools that may touch are still fused. Patterns of
  cuts use it for the tools they keep for later features.

Changing the thickness of a plate, milliseconds until the reply, medians of five alternating
runs on an otherwise idle 22-thread Windows laptop:

| Plate | Before | After |
|---|---:|---:|
| 25 countersunk holes | 141 | 77 |
| 100 countersunk holes | 505 | 219 |
| 400 countersunk holes | 2075 | 799 |
| 100 counterbored holes | 390 | 211 |
| 100 blind, pointed, counterbored holes | 1151 | 392 |
| 400 plain holes from a pattern | 498 | 393 |

A copied tool can differ from one built in place in the last digit of its position. 500 random parts
with hole features kept their volumes, faces and messages; only rounding differed.

### Shelling parts with small chamfers

Shelling a part with small chamfers on two or more round holes or bosses took minutes. A chamfer
much narrower than the wall leaves no trace on the inside, and OCCT's quick offset fails on it.
The next strategy intersects every pair of offset faces, which takes 20 to 40 s per pair of
chamfers. Such a part is now shelled without the chamfers, and they are cut out of the finished
wall (`shell_without_small_chamfers`). The result is used only when every chamfer keeps the full
wall thickness from the inner faces; otherwise the old strategies run as before.

Flat chamfers are left out in the same way. Chamfers in inside corners, such as the foot of a
boss, and those next to the opened face show on the inside and stay in (`narrow_chamfers`).

An 80 x 60 x 20 mm block with 0.5 mm chamfers, shelled to 1.5 mm, seconds, single runs on a
22-thread Windows laptop. Volumes, face counts and, for two holes, face owners are the same.

| Part | Before | After |
|---|---:|---:|
| 2 holes | 26 | 0.3 |
| 4 holes | 167 | 0.6 |
| 4 bosses | 228 | 0.6 |

A 100 x 70 x 30 mm block, 0.5 mm chamfers, 1.5 mm wall, on the same laptop: with two bosses
chamfered at top and foot the shell took 41 s and now takes 0.35 s (one run each), and a plain
block with every edge chamfered went from 1.27 to 0.24 s (medians of three).

### Shelling parts with counterbored holes

When the seat of a counterbore is narrower than the wall, its inside vanishes behind that of the
bore, and the kernel's quick shell fails. Its slower strategies intersect the enlarged drill points
of all holes with each other, which takes minutes and may still fail. Such a part is now shelled
with the seats filled, and the wall around each counterbore is kept out of the cavity
(`shell_past_shallow_recesses` with `seats`). With two or more conical faces this comes right after
the quick strategy; otherwise it comes last.

A 101.7 x 60 x 12 mm plate, shelled to 1.2 mm with the bottom open. The holes are 3 mm wide and 5 mm
deep with a drill point, with counterbores 5 mm wide and 1 mm deep. Milliseconds on a Windows
laptop; medians of five runs after, and single runs before except for one hole (median of three):

| Holes | Before | After |
| ---: | ---: | ---: |
| 1 | 117 | 98 |
| 2 | 41,592 | 80 |
| 3 | 108,111 | 97 |
| 18 | stopped after 25,000 | 394 |

The volumes before and after are the same. On a 6 mm plate two such holes took 73 s and were then
refused.

### Drawings of parts with many holes

Every command on a drawing answers with the whole sheet, and `drawing_make` runs several commands.
It now asks for the sheet only where it reads it, not after setting the paper, the layout and the
title block. Building the sheet copied the lines of each view about six times. They are now copied
once, from the shared projection cache, and moved from there on. Use `items(object, key)` to loop
over views, arcs or lines: `json::value()` returns a copy of all of them.

A plate with a square grid of plain holes, milliseconds on a Windows laptop, medians of three
alternating runs (each the median of five to seven calls, except for the first drawing):

| | 100 holes before | after | 400 holes before | after |
| --- | ---: | ---: | ---: | ---: |
| First drawing of the part | 563 | 265 | 2,152 | 1,290 |
| Another drawing of it | 390 | 119 | 1,257 | 379 |
| Edit the title block | 102 | 67 | 303 | 183 |
| Add a dimension | 108 | 71 | 321 | 195 |
| Render to PNG | 207 | 158 | 392 | 241 |

Automatic balloons need one visible copy of each part, so `drawing_auto_balloon` stops projecting the
copies of a part once one shows a line. On an assembly of 240 components with 24 distinct parts and four
views, the engine's time went from 2,838-3,119 ms to 1,836-1,953 ms, with the same drawing.

### Adding a view to a drawing of a large assembly

The kernel's `HLRBRep_InternalAlgo::Hide()` takes the bodies in pairs, and for each pair whose bounds
meet it sorted every face of the view again and marked every edge and face. `hide` in
`core/doc/drawing.cpp` runs the kernel's own hider over the same faces in the same order, and sorts
them once. Curved lines are turned into points on the thread pool.

An assembly of 240 components with 24 distinct parts, milliseconds for `drawing_add_view` on a Windows
laptop with the reply decoded in Python, best of 12 calls in three alternating runs:

| | Spread out before | after | Stacked before | after |
| --- | ---: | ---: | ---: | ---: |
| Front | 2,562 | 2,185 | 2,408 | 2,114 |
| Top | 1,264 | 1,175 | 1,764 | 1,387 |
| Isometric | 2,744 | 2,245 | 3,491 | 2,585 |
| Right | 3,664 | 3,111 | 3,741 | 3,184 |

Views and sections of 90 random parts and 20 random assemblies come out the same to the last bit.

Hiding the bodies in groups side by side was tried and left out. Each thread needs its own copy of the
kernel's data (it keeps a bit for every pair of edges, about 200 MB for 26,000 edges), and curves and
crossings remember earlier questions, so line ends then depend on the grouping. It gained little more.

### Making a drawing of a large assembly

`drawing_make` works out its views together. The outline search of a face that is not a plane, cylinder,
cone or sphere must stay on one thread, but the rest of a view need not wait for the search in the
others: `hide_lines` hands each view to a worker as soon as its outlines are known, and starts with the
isometric one, which takes longest. Two things ran more often
than needed. Each of about 14 steps looked at all part files on disk; `AssemblyCheckedOnce` makes one
look do for a call. And balloons projected the parts in every view, although the first view that shows
all items gets them all.

Seconds for `make_drawing` with four views on a Windows laptop, best of five alternating runs:

| | First drawing before | after | Another before | after |
| --- | ---: | ---: | ---: | ---: |
| 240 components, 12 distinct parts | 6.4 | 4.4 | 0.82 | 0.35 |
| 74 components, a bolted stack | 1.9 | 1.9 | 0.19 | 0.09 |
| Plate with 196 holes | 0.67 | 0.57 | 0.24 | 0.24 |

Later, parts with only planes, cylinders, cones and spheres got their outlines on several threads, and
`hide` stopped looking each part up in the kernel's linked list for every pair of parts. The first
drawing of 1,000 components went from 28.2 to 18.3 seconds, best of two alternating runs beside other
work, with the same lines.

Equal parts in line with the view were far slower than anything else. All their edges coincide, and the
kernel refines every coinciding pair up to ten times, for each pair of parts in the row. A part exactly
behind an equal one shows no line that the other does not, and hides nothing that the other leaves in
sight, so `find_fronts` leaves it out of the search and `add_lines_behind` gives it the other's lines as
its own edges. A drawing of 100 brackets in ten rows took more than 250 seconds and now takes 18. In 14
models with such rows, seen from seven sides, both versions cover the same places with visible and
hidden lines, and every edge that could be dimensioned still can. The part behind now lists all lines
of the one in front as visible, on top of them.

The drawings are the same to the last bit, also for 248 random parts and assemblies with balloons,
sections and part files that change between two drawings. Hiding the lines of the isometric view is most
of what is left. It cannot be split over threads: see the section above.

The kernel prepares every face of a part in front before it looks which edges of the part behind the face
can hide. In a crowded view that is mostly for nothing: the edges are elsewhere, or hidden already. `hide`
now looks at the edges first and leaves such faces out, 33,000 of 44,000 in the isometric view of 1,000
components. Hiding the lines of that view takes 6.3 seconds instead of 22.9 on one thread. The first
drawing, on a Windows laptop busy with other work, best of two alternating runs:

| | Before | After |
| --- | ---: | ---: |
| 6 components | 0.62 s | 0.27 s |
| 60 components | 3.4 s | 1.8 s |
| 240 components | 13.0 s | 4.6 s |
| 1,000 components | 33.0 s | 15.4 s |

The 330 views and sections of 30 random assemblies with tilted parts are the same to the last byte, and so
are those of 90 random parts.

#### Memory

Every view that was projected is kept for the next time its sheet is read. It was kept as the JSON of the
reply, where a point takes a hundred bytes and the source of a line six hundred. `PackedView` keeps the
points as plain numbers and the rest as CBOR. On the way to the reply a view is now moved, not copied
four times. Four views, MB above the start, with tcmalloc as in the releases:

| | 300 components before | after | 600 components before | after |
| --- | ---: | ---: | ---: | ---: |
| Peak in the engine service | 484 | 319 | 1,046 | 1,046 |
| Kept by the open drawing, free memory released | 331 | 194 | 609 | 351 |

The peak at 600 components was set while the kernel projected the last view. The next section removes that.

The time is the same within 4% for reading a sheet and 5% shorter for adding the views. 140 random parts and assemblies, real parts and plates with many holes,
in 1 to 4 views with sections, details, other scales and positions, gave the same replies and the same
SVG, DXF and PDF files.

#### The kernel's table of edge pairs

While the kernel hides lines it keeps two bits for every pair of edges of a view: 400 MB for the 40,000 edges of 600
small parts, four times that for twice the parts, and `drawing_make` works out its views side by side. But `hide` only
compares two bodies at a time, and the kernel then reads and writes nothing but their pairs and those within the body
in front. `EdgePairs` (`core/doc/hlr_pairs.h`) gives the kernel a table with just those rows, and keeps the bits of two
bodies that come back the other way round. The table is a private part of the kernel, so this holds for the version
that is pinned. With any other one, or a debug build of it on Windows, the kernel keeps its own.

An open drawing also kept every line of its views as an edge of the kernel, about a kilobyte each, and the source of
every line as JSON, 600 bytes. A straight line is now its two ends, and a source three numbers. An export frees the
JSON of the sheet before it writes the file.

Anonymous and shared memory of a daemon with tcmalloc in MB, 24 at the start, for `drawing_make` with four views:

| | 300 components before | after | 600 before | after | 1,000 before | after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Peak | 581-599 | 232-239 | 1,720-1,758 | 425-429 | 4,443 | 673 |
| Open and idle | 202-207 | 143-145 | 332-334 | 207-223 | 502 | 302 |
| Drawing and assembly closed | 87-89 | 93-94 | 97-100 | 99-100 | 103 | 108 |

The assembly alone takes about 55. Four views of 600 components with hidden lines, added one at a time, reached 955
and now 384. Reading that sheet went from 1,053-1,112 to 745-748, a DXF of it from 1,002-1,014 to 670. What is left of
the peak is the kernel's own data for the four views. The time is the same within the noise, and shorter with 1,000
components (19.7 s of CPU time instead of 22.9).

The sheets and their SVG, DXF and PDF files are the same to the last byte for 156 random assemblies with 1 to 24
tilted, touching and overlapping parts (1,716 views, sections and details, 254,000 lines), for 16 real parts, and for
plates with up to 200 holes and pins in them.

### Exporting a drawing of a large assembly

Before it wrote anything, an export looked for stale annotations through `json::value()`, which copied
the lines of every view. It now reads them in place. The PDF, SVG and DXF writers put each number
straight into the file text with `ink_number` in `core/doc/sheet_ink.h`, which gives the same digits as
`printf`.

Four views of an assembly of 240 components, milliseconds on a Windows laptop, best of 12 calls in two
alternating runs:

| | Before | After | File |
| --- | ---: | ---: | ---: |
| PDF | 499 | 233 | 4.5 MB |
| DXF | 634 | 313 | 22.7 MB |
| SVG | 507 | 218 | 5.7 MB |

The files are the same to the last byte, also for 45 random parts with dimensions, sections, details,
tables and second sheets. Most of what is left is building the sheet and freeing it again.

### Section views of a large assembly

A plane that passes between the parts, as the middle of a symmetric assembly often does, gives a section
that has its lines but reports that it cuts nothing. A projection with a message was never kept, so every
read of the sheet cut all parts and hid all lines again, for each such section. It is kept now.

`project_section` also hands back the cut bodies and their lines (`SectionCut`), and the session keeps them
for each plane. Moving or rescaling a section, or another hatch, only draws them again. A part clear of the
plane needs no cut, and the others are cut on several threads. The cut no longer edits the document's own
bodies.

The steps on a drawing of 1,000 components with two sections, on a Windows laptop busy with other work:

| | Before | After |
| --- | ---: | ---: |
| Add the second section | 18.8 s | 2.1 s |
| Move a view | 24.1 s | 0.8 s |
| Rescale a view | 23.7 s | 3.1 s |
| Arrange the sheet | 27.9 s | 3.5 s |
| Review the drawing | 23.4 s | 1.0 s |
| Export a PDF | 5.2 s | 0.4 s |

The sections of 90 random parts and 20 random assemblies are the same to the last bit, and so are 72 cuts
at any angle, half sections and cuts of limited depth among them, when moved and rescaled. Only equal parts
in line with the view differ: the one behind now lists the lines of the one in front, as in other views.

A section placed by a cut line has its plane worked out from the line on the sheet. Moving or rescaling the
view it was cut from moves the line along, and the plane came back with another rounding error, so all parts
were cut and hidden again. The kept cut now goes to the new plane, and the section is drawn at the plane of
the cut. On a drawing of 1,000 components with two such sections, reading the sheet after rescaling the front
view takes 0.11 s instead of 1.5 s on a Linux desktop. Sections given by a plane in the model never had this.

It also stops a section from changing when only its parent is rescaled. In 1,152 readings of random sections
after a rescale, 808 had changed before, most in the last digits, but some lines on tilted parts were cut up
differently. Now all stay the same to the last bit.

### Copilot tools on a drawing of a large assembly

Each drawing tool reads the sheet back one to three times to report where a view landed, and nearly all
of a reply is the lines of the views: 5 MB for four views of 240 components on one sheet, 20 MB with
hidden lines. Writing that as text and reading it in Python took two thirds of the time. With
`lines: false` a view carries the number of its lines instead. `_drawing_call` in
`services/mcp/cad_drawing_tools.py` asks for that. Only the tools that look up the drawn line of a model
edge still read them all.

A drawing of 240 components with one view that shows hidden lines, milliseconds on a Windows laptop,
best of two alternating runs:

| | Before | After |
| --- | ---: | ---: |
| `add_drawing_view` | 1,096 | 430 |
| `set_view` | 654 | 273 |
| `add_dimension` | 532 | 206 |
| `add_hole_callout` | 960 | 481 |
| `add_gdt` | 565 | 263 |
| `set_titleblock` | 285 | 109 |
| `review_drawing` | 757 | 572 |

`make_drawing` takes as long as before: it works out the lines. The answers of the tools are the same
word for word, there and on drawings of random parts.

### Auditing the drawing of a large assembly

`audit_drawing` checks that every bore has a callout. For each bore it went through every circle of every
view, twice, compared each circle with all those already found, and compared the bore with every other
bore. It now indexes the circles of a view by face and by position, and works out the bores that share a
callout once per feature.

| Components | Circles | Before | After |
| ---: | ---: | ---: | ---: |
| 48 | 480 | 3.9 s | 0.3 s |
| 72 | 720 | 10.5 s | 0.4 s |
| 240 | 2,400 | 352 s | 0.6 s |

The reports are the same, and so are those of 6,000 random drawings.

### Printability checks on a large assembly

The 3D printing checks behind `dfm_check` and `design_review` report per face. For each face they searched
all samples again, worked out the angle of every triangle again and compared the face with every hole.
The samples are now sorted by face once, and the angles and hole faces are kept.

| `design_review` | Before | After |
| ---: | ---: | ---: |
| 60 components | 23 s | 13 s |

The support and cavity checks lay a grid over the part and find which triangle covers which grid
point. They tested every point in each triangle's bounding box, which for the long thin triangles of a
plate with holes is mostly empty. Each grid column now contributes only the span the triangle has
there. The results are identical.

| `dfm_check` on a plate with 77 faces | Before | After |
| ---: | ---: | ---: |
| FDM | 10.8 s | 2.2 s |
| DMLS | 11.0 s | 2.4 s |
| 240 components | 135 s | 20 s |

The rows are the same, also on random parts with walls, bridges and gaps that fail. What is left is mostly
the wall measurement in the engine.

Every DFM check groups the round faces of one hole by comparing them with the holes found so far. Most of
those now drop out on plain numbers, before any array arithmetic. On a plate with 196 equal holes `dfm_check`
for FDM takes 0.96 s instead of 1.64 s (best of three alternating runs), with the same groups on 300 random parts.

A check tries each proposed fix on a copy of the part. It saved the unchanged part again for every trial, up to
five times. All trials now open the same saved copy until the part changes. On a plate with 196 holes, four
bosses and rounded edges that takes about 1.2 s off a `dfm_check` of 7 to 11 s, with the same answers.

A trial fillet only has to show whether it builds. It now uses the engine's dry run (`doc_dry_run_ops`) in place
of opening a copy, and a dry run no longer meshes its bodies, because its reply is only the build report. On an
imported part with 663 faces a trial fillet takes 0.4 s instead of 1.3 s. A refused one now names its reason. A rib
that can grow in two directions is refused at the second web found; it used to fuse every further one into the
whole body first. The two rib trials of that part take 5.4 s instead of 13.6 s, and the whole `dfm_check`
13-14 s instead of 20-22 s. The reports of 32 trial edits and 59 random edits on imported parts are the same.

The milling and turning checks ask for the wires of each face by its id, and every such call measured all faces of
the part again. They now use the measurements that the document keeps for `doc_query`. A moulding or casting trial
that leaves a sharp corner is refused before the wall of the copy is measured, because no wall thickness makes a sharp
corner pass. CPU time of one `dfm_check`, the best of three alternating runs on a busy computer:

| Part | Process | Before | Now |
| --- | --- | ---: | ---: |
| imported, 663 faces | milling | 20.8 s | 6.1 s |
| imported, 663 faces | turning | 21.0 s | 5.9 s |
| imported, 663 faces | moulding | 14.9 s | 15.2 s |
| imported, 663 faces | FDM | 37.7 s | 37.8 s |
| bored disc with a hub | moulding | 18.7 s | 3.8 s |
| milled block | moulding | 5.4 s | 1.3 s |

Moulding does not gain on the large part, because its five trial fillets do not build and so were never measured. For
FDM the trial fillets of one check now run at the same time (`doc_dry_run_ops` with `batches`): five take 1.5-2.3 s
instead of 4.0-8.2 s, which is waiting time and not CPU time. They also share the time limit of a check, so one fillet
that never finishes no longer keeps the others from being tried. Only the forks take turns: two at once hang in a process
that has loaded OpenBLAS. What is left for FDM is mostly the two rib trials and the wall measurement of each copy.

The milling check measured the gap between every two walls that face each other across a floor, and kept only the
narrowest pair of each floor. A floor full of ribs and pads has hundreds of such pairs. The extents of the walls in
the mesh now give a distance that no pair can undercut, so the pairs are measured nearest first until the rest are
farther apart. Each wall is also looked up in its own body instead of in all of them. CPU time of a milling check,
medians of three alternating runs on a busy computer:

| Imported part | Pairs measured before | Now | Time before | Now |
| --- | ---: | ---: | ---: | ---: |
| 276 faces, two floors | 1,223 | 59 | 47.1 s | 3.6 s |
| one floor | 132 | 2 | 13.1 s | 1.3 s |

Most of the other 14 imported parts have up to seven pairs and gain little. What is left there is the wall measurement and
the rebuilds of the trial fixes. All 1,064 replies for 300 generated parts with pockets, islands and slots and the 16
imported ones are the same, for milling with several cutters and directions and for turning. Before, equally narrow pairs
were named in an order that changed from run to run; now it is the order of the edges.

The replies for 219 generated parts and 16 imported ones, 11 processes each, are the same except where a check ran
out of its 60 s for trials, and for one part with several equally narrow pockets: which of them the milling check
names changed from run to run at that time.

The search for support that no tool can reach compared two full distance maps with a small radius. It now
grows the occupied cells by that radius, on packed bits, which gives the same cells in a tenth of the time.
Each reported cluster also worked out the bounds of every triangle again; they are now kept. For 240 components
the printability checks take 2.7 s instead of 3.3 s, and a detailed check of a tilted build, which reports up to
100 clusters, 3.8 s instead of 13.7 s (best of alternating runs, the second on a busy computer).

The bridge check looked at the whole grid of rays once for every layer that holds a ceiling. A flat underside in a
slightly tilted build direction crosses hundreds of layers, so an ordinary plate could take minutes. The spans and the
nearest anchors now come from the ceiling cells themselves, for all layers at once. Cylinder fits take the faces with
equally many triangles together, and the rays skip triangles between cell centres.
Complete `analyze_printability` answers on a busy computer:

| Part, FDM | Direction | Before | After |
|---|---|---:|---:|
| 240 components | upright | 12.5 s | 11.4 s |
| 240 components | on its side | 32.0 s | 11.2 s |
| 240 components | tilted by 1.3 degrees | 43.3 s | 9.3 s |

The bridge check alone, over 13 directions of a part with rounded edges, takes 6.5 s instead of 71 s. All 46 answers
that were compared are the same.

The rays look for the grid cells below each triangle. In every column of the grid the span of a triangle now follows
from the straight lines through its edges, instead of clipping each edge to the column, which took five times as many
array operations. Threads gained only a tenth on top of that and lost time on a busy computer, so the rays use one. The
bounds of all triangles are worked out once per build direction, and corner by corner: NumPy reduces a short axis of
three about fifteen times slower. For 1,000 components with 3.1 million triangles `analyze_printability` takes 8.4 s
instead of 11.5 s on an idle laptop. Forty-four answers in five directions, for plastic and metal, are the same, and so
are the rays through 1,800 random meshes with slivers and nearly vertical edges.

The checks made temporary arrays for all triangles at once: edge vectors, corner bounds, and the slopes of every edge for
the rays. They now go through the triangles in blocks of 16,384. The crossings of all blocks are sorted together as before,
so the answers are the same to the last bit. Centres and bounds of triangles are made only for the checks that read them.

| `dfm_check`, peak above its start | Before | After |
|---|---:|---:|
| 600 components, 1.8 million triangles, FDM | 1,057 MB | 809 MB |
| plate with 1,600 holes, FDM or resin | 419 MB | 366 MB |
| plate with 1,600 holes, milling | 379 MB | 239 MB |

These are the engine and the checks together, in one process; in the app they are two. The time is the same. What was left
were the triangles themselves with their normals, in Python and again in the engine, and the index of the wall measurement.

Both sides now keep the vertices and the triangles' indices alone. Python works out the corners, the normals and the
centres of a triangle where a check reads them, in blocks, and keeps an area and the slope of every triangle. The engine
measures the raw mesh as if each triangle had three vertices of its own (`measure_mesh_thickness`). It reads those corners
from the mesh and stores only the points that refinement adds. Peaks above the start, in separate processes, with the
processor time of both; three runs each in turns:

| `dfm_check` | Engine before | now | Python before | now | CPU s before | now |
|---|---:|---:|---:|---:|---:|---:|
| 600 components, FDM | 290-293 MB | 138-141 MB | 584 MB | 342-345 MB | 8.3-10.7 | 6.7-8.2 |
| plate with 1,600 holes, FDM | 194-243 MB | 84-99 MB | 290-294 MB | 203-205 MB | 3.8-5.0 | 4.2-5.1 |
| plate with 1,600 holes, milling | 67-78 MB | 36-50 MB | 47-51 MB | 30-36 MB | 1.6-2.6 | 2.0-2.4 |

The replies are the same to the last bit for 211 generated parts and assemblies, 16 imported models and 150 raw meshes, among
them open, inverted and self-crossing ones. NumPy adds pairs of numbers, and differently for each length of an array, so a sum
over all triangles still has to go over one whole array.

### Print orientation of a large assembly

`optimize_print_orientation`, which `slice_part` also uses, tries up to about 40 build directions. For each one it
sorted all points of the mesh to find the outline of the footprint. Points clearly inside the polygon of the
farthest ones are now left out first (`_outline`), and up to four directions are measured at a time. For 200
components with 612,000 triangles the search takes 2.4 s instead of 15.7 s, for a plate with 192 holes 0.25 s instead
of 0.6 s. With four threads it needs about 0.5 GB more memory; meshes of more than a million triangles get fewer.
The rankings of 306 random meshes with different beds, goals and load directions have the same digits as before.

### Checking G-code

`verify_gcode`, which `slice_part` also runs, puts every layer on a grid of 0.2 mm cells to see what it rests on. For a
part as large as the bed that is a million cells, and each layer had a distance map over all of them and two or more
dilations. Lines are at most a few cells wide, so the grid is now shifted that many times and combined (`_grow`), and a
distance is only looked up for the samples that have nothing below them (`_beyond`). A move written the way slicers write
it is recognized by one pattern and skips the search for unsafe commands. CPU time for files from PrusaSlicer, medians
of three alternating runs on a busy computer:

| File | Lines | Layers | Before | Now |
| --- | ---: | ---: | ---: | ---: |
| tray, 200 x 180 mm, with supports | 725,000 | 320 | 26.0 s | 8.6 s |
| four copies of a part | 317,000 | 92 | 6.0 s | 2.0 s |
| detailed part with supports | 1,555,000 | 365 | 12.9 s | 7.3 s |
| tall part | 642,000 | 754 | 11.5 s | 5.8 s |

The time was and is linear in the length of the file. All replies for these files and 660 generated
programs are the same, and so is everything that is read from them. What is left is reading the lines, about 4 s for a
million, and sampling the lines of each layer.

### Clearing around many islands

Pocket and adaptive clearing check every 0.2 mm of each move between two rings that the cutter stays out of the
islands. Each point was tested against the outline of every island, 95% of the time of the operation. `RegionIndex`
keeps a box around each island, sorted by height, and only runs the same exact test for islands whose box holds the
point. Processor seconds for a plate with n holes and a 3 mm cutter, medians of three alternating runs (500: one run):

| | Before | Now |
| --- | ---: | ---: |
| `pocket2d`, 125 islands | 1.53 | 0.08 |
| `pocket2d`, 250 islands | 6.96 | 0.18 |
| `pocket2d`, 500 islands | 28.0 | 0.25 |
| `adaptive2d`, 125 islands | 1.67 | 0.08 |
| `adaptive2d`, 250 islands | 7.30 | 0.17 |

Every digit of the toolpaths (23 million moves) and of the G-code for four controllers is the same for 800 random
operations and for 172 on sections of 15 imported parts.

### Toolpaths of large plates

A CAM job with long toolpaths was copied at every step. Undo snapshots held the whole job as JSON, the meshes of 3D
operations included. Posting, the audit and the setup sheet copied all moves, the program text was held four times over
on its way out of the daemon, and the gouge check sent the part's mesh to the MCP server and back as JSON. Now:

- copies of a job, which is what an undo step is, share the geometry of their operations (`Shared`, `OpGeometry`);
- a post reads the moves where they are, and a move takes 96 bytes instead of 120;
- `cam_simulate` reads the part itself (`part_doc_id`);
- `describe_toolpaths` gets what it prints of the program (`include_gcode` false), not the program;
- the app gets the moves as flat lists (`pack_moves`).

Peak memory of the daemon and of the calling process above where the call began, in MB, and seconds, for plates with
1,600 holes, single runs on a busy computer. Each call began after the daemon had given back the free memory of the one
before, which otherwise hides part of the next peak. "Clearing" is pocket and adaptive clearing around the holes, 804,000
moves; "3D" is a raster and a roughing pass on the part's mesh, 522,000 moves:

| | Clearing, before | now | 3D, before | now |
| --- | ---: | ---: | ---: | ---: |
| `cam_simulate` | 151 + 87, 1.6 s | 70 + 0, 0.6 s | 196 + 103, 1.6 s | 68 + 0, 0.5 s |
| `cam_post` | 175 + 77, 0.9 s | 98 + 78, 0.6 s | 223 + 46, 0.5 s | 45 + 46, 0.3 s |
| `describe_toolpaths` | 330 + 119, 3.2 s | 38 + 0, 0.7 s | 285 + 22, 1.7 s | 37 + 0, 0.5 s |
| `cam_audit` | 293, 0.5 s | 29, 0.3 s | 329, 0.4 s | 13, 0.2 s |
| `cam_generate` for the app | 650 + 495, 4.5 s | 128 + 143, 2.2 s | | |
| `cam_save` | 5, 0.1 s | 3, 0.1 s | 141, 3.3 s | 66, 1.3 s |
| ten edits of the job | | | 486, 1.4 s | 0, 0.02 s |

Ten edits of the 3D job left the daemon at 662 MB and now leave it at 228. Every reply, program and simulation result
is the same, byte for byte, for 1,200 random jobs (mills, 4 and 5 axes, lathes and cutters; 54,000 programs in all 22
dialects), and so is the job inside every saved file. The file around it is compressed at the default level instead of
the highest, which took most of the 3.3 s: 220 files are 2% smaller together, and the worst one is 3% larger. What is
left is the moves themselves and, while they are generated, the growth of their list.

Each 3D operation stores its own mesh in the job, so the limits on opening a `.cam+` file have to fit that: two
operations on a plate with 1,600 holes are 2.8 million numbers and 27 MB of text. Before parsing, an open adds up what
the values will take and refuses more than 512 MB; a save makes the same check first. Counting values instead treats a
number (16 bytes) like an empty object (80). The engine alone, with 16 MB before the open:

| Job | Text | Open | Peak | After |
|---|---:|---:|---:|---:|
| 1,600 holes, 2 3D operations | 27 MB | 0.5 s | 150 MB | 74 MB |
| 1,600 holes, 6 3D operations | 80 MB | 1.4 s | 287 MB | 160 MB |
| 1,600 holes, 19 3D operations (the most that fits) | 253 MB | 5.4 s | 731 MB | 440 MB |
| 20 MB of `{},`, just below the limit | 20 MB | 0.6 s | 613 MB | 524 MB |
| 20 MB of `{},`, just above | 20 MB | 0.15 s | 118 MB | 16 MB |

The check adds about 0.2 s to the save of the first job (1.24 to 1.47 s).

### Stress risers around holes

`find_stress_risers` asks the engine for the distance from each hole to the nearest wall and to every other
hole of the part. The kernel's distance search takes about 14 ms per pair of faces, and it ran for every
pair and for every copy of a part. Parallel holes now use the distance of their axes, walls are measured
nearest first until the rest are farther, on all threads, and copies of a part reuse its result.

| Components | Holes | Before | After |
| ---: | ---: | ---: | ---: |
| 6 | 100 | 17.5 s | 0.2 s |
| 12 | 216 | 56 s | 0.5 s |
| 60 | 648 | not finished in 60 s | 0.6 s |

Times are for `eval_edge_analysis` with `include_ligaments`. The distances agree to 1e-13 mm on 69 random
drilled parts and turned copies. Where several points or walls are equally near, another one may be named.

The edges themselves were analyzed one body after another, and each page of a long list did that again for the whole
assembly and then named the faces of the bodies on it. Both now run on all threads. With 1,000 components on an idle
laptop a page takes 0.28 s instead of 1.0 s, and the first page with ligaments 0.6 s instead of 1.2 s. The 80 answers
compared, for four documents with different limits, pages, kinds and angles, are the same.

The fixes on a page are tried in one call now (`doc_dry_run_ops` with `batches`), side by side, instead of one after
another. This saves waiting time, not CPU time. Medians of three alternating runs on a busy computer, whole call:

| Imported part | Fixes tried | Before | Now |
| --- | ---: | ---: | ---: |
| long page of fillets | 8 | 11.9 s | 4.7 s |
| one fillet runs out of its 5 s | 5 | 15.7 s | 10.6 s |
| blocky part | 8 | 5.2 s | 1.8 s |
| small part | 8 | 1.5 s | 1.0 s |

Every fix still has about 5 s of a core: with more fixes than cores the shared limit is that much longer. The 765 replies
for 239 generated parts and 16 imported ones are the same, also where a fix ran out of time. One slow fix still
decides how long a page takes.

### Contact sheets of a large assembly

To pick its views, `contact_sheet` looks for axes of symmetry. Nearly all faces of an assembly share a few
axes, and each axis that failed was tried again for every face: 8 million steps in Python for 240
components. Each axis is now tried once, and the edges of a tile are traced in one pass instead of one by
one. The sheet of 240 components takes about 20 s instead of 26 s, and the image is the same byte for byte.
The rest is spread over measuring 166 candidate views, reading the mesh and drawing.

To draw edges, tags and highlights onto a tile, Python needs the depth and the face of every pixel. The engine
has both when it draws the tile and now hands them over (`view.pixels` of `doc_render_view`), so the mesh is no
longer rasterised a second time in Python. The visibility of every face and edge from every candidate view is
kept as packed arrays: as lists they were 1.7 million objects per sheet of 240 components, and a worker held
four such sets, 3 GB after four sheets. It now stays at 1.5 GB. Together `contact_sheet` and `render_views`
take a fifth to a third less time, again with the same images.

Those rows also no longer travel as JSON. A sheet of 240 components measures 166 views, 1.7 million rows, and
writing, passing and parsing them took longer than measuring them. `doc_view_metrics` now writes them as packed
numbers to the file named by `out_path`. That takes another quarter off `contact_sheet` and `render_views`, with the
same rows and the same images.

Every tile and every measurement also needs the mesh of each component at its place in the assembly, and used to
compute all of them again. The placed meshes of the assembly drawn last are now kept until another assembly is drawn,
the document is closed, or the assembly, its explode view or its display quality has changed at the next drawing. A
tile of 1,000 components takes 0.18 s instead of 0.24 s, with the same images and the same measurements.

For a single part, most of the time went into placing the face tags. Each tag looked for its spot by scanning
the whole tile row by row in Python. It now looks only at the area of its own face, and finds the nearest free
place in each direction without sorting them all: about 8 ms a tag instead of 18. On an idle computer
`render_views` of a small bracket takes 0.61 s instead of 0.72 s and `contact_sheet` 0.39 s instead of 0.50 s.
For 30 components the gain is within the noise. All 19 images compared are the same pixel for pixel.

A picture of one face is a close-up, and edges of other parts pass the camera there. On the screen such an edge is
millions of pixels long, and hidden lines were tested every two pixels along all of it: 98 million points, several
gigabytes, for the five lines of one tile. Only the steps inside the picture are made now, at the same places, so the
lines cannot differ: 38,300 lines from 8,400 random sets of edges are the same. In an assembly of 60 components, on a
busy laptop, `render_views` of the slowest of four faces takes 2-3 s instead of 25 s, and of the others a third to a
half of the time.

The planner also repeated work. Adding cut views converted the table of all faces and edges again, each round of the
choice compared the same pairs of views again, and every tile rebuilt the index of the faces. The 24 images and the
captions of 28 calls, on four documents, are the same with all of this.

A section picture also drew the removed half a second time in Python, to keep labels off its pale outline. The
finished picture already shows where that outline is, so labels are kept clear of it without the second drawing.
An assembly's section has no such outline, and its labels now use the free space there. On a plate with 196 holes
`render_views` takes 1.8 s instead of 2.45 s and `contact_sheet` 1.3 s instead of 1.8 s (best of three
alternating runs). Pictures of single parts are unchanged.

The black edge lines of 240 components have 376,000 points per tile, more than the tile has pixels. They are
now traced in batches that fit the processor's cache, and points that stay in one pixel are left out. That
halves the tracing, from about 0.17 s to 0.08 s per tile, and takes 0.1 to 0.3 s off a whole `render_views`. The
lines are the same pixel for pixel in 1,507 cases.

### Checking the part files of an assembly

Every engine call on an assembly first looks at each source file, so that a part changed on disk is noticed. It asked
the file system about one file at a time, up to ten questions each: where the file is, its size and date (twice or
more), its real path and that of its folder. All different files are now looked up together on several threads, with
each question asked once. Every file is still looked at on every call.

Collecting the placed bodies afterwards copied the list of components and compared every component with the status of
all the others. It now reads the list in place and looks the status up.

Milliseconds for a query of one body on an idle Windows laptop, medians of 20 to 25 calls, two alternating runs:

| | Before | After |
|---|---:|---:|
| 300 components from 300 files | 81-88 | 26-28 |
| 1,000 components from 12 files | 11-12 | 5 |

The answers are the same before and after a part or STEP file is replaced, touched, deleted and restored, with
nested assemblies, and after the project folder is moved.

### Fastener and BOM checks of an assembly

`fastener_check`, `tool_access_check` and `bom_consistency_check` read the round and flat faces of every
placed body and the metadata of every source file. They now ask for the faces of a body once instead of
twice, and read a file that many components share once. In the engine, `doc_query` with `fastener_geometry`
measures a body once per bore direction instead of once per bore end, and sets up its inside or outside test
once. A query for one body of an assembly no longer counts the faces of all the others. With 96 components
(plates, bolts, washers and nuts) each of the three tools takes about half the time, 2.5 to 4 s instead of
5 to 6 s, with identical answers.

Every engine call on an assembly first checks that all source files are current and then places every body. The
three tools did that once per body, and `tool_access_check` again per screw, which also validated every part
again. `doc_query` now takes several bodies (`body_ids`) and `eval_envelope_clearance` the tools of several screws,
each with its own `ignore`. `tool_access_check` also reads the faces of the screws only. With 240 components, 80 of
them screws, it takes 3 s instead of 40 s. For the bores of a body the engine now describes each neighbouring face
once, where a plate described its top and bottom again for every hole.

What closes or opens the ends of a bore does not depend on where the part is, and finding it took two thirds of a
query. The engine now keeps it per part geometry for as long as the solved assembly is current, so the copies of a
part share it. `fastener_check` compared every screw with every bore one by one. It now leaves out the bores that
are clearly turned away or off the axis in one step and tests only the others exactly. With 240 components of 12
parts it takes 4 s instead of 10 s. An opening in the outermost plane of a body with crossing bores, which could be
reported as `unknown` depending on the position of the body, is now always `open_to_exterior`.

A query for several bodies measured their faces one body at a time, and one body rarely has enough faces to share
out. All bodies of the query are now measured together on all threads. The search for bores and bearing rings takes
the areas and names of the faces from that, where it measured them again. The engine also keeps the last whole-document
measurement up to 32,768 faces or edges instead of 4,096, and counts the faces of a part once for all its copies.
With 1,000 components, on a busy computer:

| | Before | After |
|---|---:|---:|
| `fastener_check` | 8.4 s | 4.4 s |
| 32 queries for all faces with `fastener_geometry` | 9.1 s | 3.3 s |
| 32 queries for all faces | 5.4 s | 1.8 s |
| second query with `side` on the whole assembly | 0.55 s | 0.08 s |

All 273 answers that were compared, on this assembly and two single parts, are the same.

A query numbers every face and edge within its own body. It found that body by walking along all of them from the
first, which grows with the square of the assembly; it now looks it up in the running totals. The records of the reply
are built on all threads, and the kept measurement holds up to 65,536 faces or edges. `verify_battery` picked the two
faces for its sample measurement by comparing every flat face with every other. Two faces of one body always win, so
it now compares those first, and only looks across bodies when no body has such a pair. It also looks up the density
of a material once instead of once per body. With 1,000 components, on an idle laptop:

| | Before | After |
|---|---:|---:|
| Query for all 16,000 faces | 0.30 s | 0.19 s |
| Query for all 39,000 edges | 0.72 s | 0.37 s |
| `verify_battery` | 2.1 s | 0.6 s |
| `describe_part` | 1.3 s | 0.7 s |
| `describe_scene` | 1.5 s | 0.9 s |

All 350 answers that were compared, on two parts and three assemblies, are the same, and so is the chosen pair of faces
for 6,000 random sets.

### Interface check of an assembly

`interface_check` measures the contact of every pair of mated parts. Each measurement described
every face of both parts to find the two it was given, then integrated over each found face twice
more for its position and its description. With many pins in one plate this was the whole plate
for every pin. The engine now keeps the faces of each placed body, and the description of the last
planes, until the part or assembly is solved again. Spheres and splines are still described each
time, because their normal comes from bounds that change once they have a display mesh. The check
also reads the faces of 32 bodies per query instead of one.

Seconds for one plate with a hole for each pin, medians of six calls in alternating runs on a busy
12-thread Linux desktop:

| Pins | CPU before | CPU after | Elapsed before | Elapsed after |
|---:|---:|---:|---:|---:|
| 75 | 1.5 | 0.4 | 1.9 | 0.5 |
| 150 | 5.5 | 1.1 | 7.6 | 1.6 |
| 300 | 20.5 | 4.0 | 31.7 | 7.7 |

What remains still grows faster than the assembly: the closest distance from a pin to the top of
the plate looks at every hole in it.

The replies for 360 random assemblies and multibody parts are the same: 16,560 measurements and
1,440 checks, before and after parts were moved, turned, renamed, suppressed, added, deleted,
edited in their own file or undone, with references from before the edit as well. So are 640
measurements on 16 imported parts.

### Curvature and CAM reading of parts with many holes

`eval_curvature` meshed the body a second time with the kernel's mesher and never read that mesh.
The kernel takes seconds on a flat face with hundreds of holes, so this was nearly all of the time.

`cam_extract` tells for each hole whether a drill can reach it from above. It intersected a bore
with the whole part each time. `bore_is_open` now looks at the faces near the bore first: when none
of them enters it and the wall of the hole stands around it, the hole is open. In any doubt, such
as a pin in the hole, a crossing hole or a lip over the rim, the intersection still decides.

Milliseconds on a Windows laptop, medians of three calls, lower of two alternating runs:

| | Before | After |
| --- | ---: | ---: |
| Curvature, 100 countersunk holes | 1,346 | 27 |
| Curvature, 400 plain holes | about 11,000 | 45 |
| CAM reading, 100 countersunk holes | 2,264 | 868 |
| CAM reading, 400 plain holes | stopped after 25,000 | 2,257 |

### Nesting flat parts

`cam_nest` needs a no-fit polygon for every orientation of a part against every part already on the
sheet. Each is a union of up to thousands of small quads, and together they took 98% of the time
when all parts differ, one after the other. They do not depend on each other, so those that a part
needs are now made on all threads before it is placed. Placing stays serial, so the layout is the
same.

Seconds elapsed on a 1,500 x 1,000 mm sheet at four rotations, medians of three alternating runs on
a 12-core Linux machine that was busy with other work (the processor time did not change):

| | Before | After |
| --- | ---: | ---: |
| 12 different parts | 1.0 | 0.7 |
| 25 different parts | 13.9 | 4.6 |
| 50 different parts | 44.7 | 10.9 |
| 100 different parts (one run) | 187 | 42 |
| 12 different parts, 25 of each | 7.5 | 6.0 |

With many copies of a few parts two thirds of the time is the serial placing. 400 random requests
(holes, mirrored and rotated parts, defects, sheets with an outline, several sheets, parts that do
not fit, open outlines) gave the same replies as before, with 3,732 placed parts.

### CAM reading an open part directly

The CAM panel, `cam_program_from_part` and the agents' CAM tools wrote the open part to a STEP file
and read it back, which took two thirds of the time. `cam_extract` now also takes a `doc_id` and
reads private copies of the document's solids, without the display's mesh. It uses the document's
exact box: the one measured from the file's shapes was up to 1.4 mm too large where a hole breaks
out of a side, and so was the stock. The file was also named after the document alone, so two
engines reading documents with the same id could get each other's part. On 80 random parts the
holes, pockets, sections and triangle counts were the same both ways.

Milliseconds on a Windows laptop, fastest of at least nine calls, lower of two alternating runs:

| | Before | After |
| --- | ---: | ---: |
| 100 countersunk holes | 459 | 125 |
| 400 plain holes | 1,394 | 301 |

### Reading the pockets of a part

`cam_extract` with `kind="pockets"`, `cam_program_from_part` and the CAM panel's pocket operations
look at each level face that opens upward and cut the part just above it to get the outline. That
cut took about nine tenths of the time, and was made again for every floor. Pockets in one part
share a few depths, so each height is now cut once. The test for material above a floor also
loaded every face of the part again per floor; it now loads them once.

CPU seconds, medians of alternating runs on a busy 12-core Linux machine:

| | Before | After |
| --- | ---: | ---: |
| 20 rounded pockets | 1.20 | 0.10 |
| 55 rounded pockets | 10.1 | 0.44 |
| 110 rounded pockets | 48.3 | 1.38 |
| 125 round holes, every second one blind | 4.1 | 0.30 |
| 250 round holes, every second one blind | 18.4 | 1.03 |

260 random parts (rounded, stepped, open, tilted, touching and covered pockets, islands, holes
through the floor, depths a hair apart, several bodies, four deflections) and 16 imported parts at
two deflections gave the same replies as before, with 1,226 pockets.

Pockets were also missed: a point of the floor was taken close to a corner, and had to lie inside the
outline. Near a rounded corner it can lie between the arc and the chords of the outline. Which loop
surrounds a floor, and what lies over it, is now told at points well inside the floor, from outlines
within 0.005 mm of the part. The returned outlines keep the requested deflection. At the default
deflection of 0.1, 276 of 513 random plates with known pockets had missing or wrong ones; now none has.

### Text pictures of an open part

`render_ascii` sent the feature tree to `doc_drawing_views`, which built the whole part again for one view. It now
names the open document, and the engine projects the bodies that are already there. For a plate with 192 holes the
front view takes 0.1 s instead of 2.7 s. An assembly, or a part with a failed feature, still goes through its tree.
81 views of 27 documents are the same as before.

### BREP files without the display's mesh

A BREP export wrote the display's triangles and every edge's polygons into the file as text. They
are left out now, unless a face has no surface and is only a mesh. An imported file gets a new
display mesh, as a STEP file does.

A plate with 400 holes on a Windows laptop, lower of two alternating runs, imports the fastest of
four calls:

| | Before | After |
| --- | ---: | ---: |
| File size | 20,961 KB | 378 KB |
| Export | 1,990 ms | 663 ms |
| Import | 2,811 ms | 234 ms |

### Pictures of assemblies

`doc_render_view` and `doc_render_contact_sheet` shaded and projected every triangle of every body
before finding out that most of them cover no pixel. A picture now projects each vertex once and
leaves out the triangles between pixel centres first. The views of a contact sheet are drawn at the
same time. 128 pictures of parts and assemblies, with sections, cutaways, cameras, close-ups and
wall thickness, are the same byte for byte.

100 brackets (1.7 million triangles) on a Windows laptop, two alternating runs:

| | Before | After |
| --- | ---: | ---: |
| Contact sheet of four views | 9,829-10,165 ms | 681-811 ms |
| One view | 2,565-2,642 ms | 507-538 ms |

To choose the cameras of a picture, `doc_view_metrics` measures some 160 candidates at 192x144 pixels. In an
assembly of 240 components that is 734,000 triangles and 376,000 edge points for each of them, nearly all smaller
than a pixel. The triangles are now kept in blocks of 1,024 with packed vertices, so each vertex is projected once
and a block outside the frame is skipped. The points of an edge are projected together too, and whether one is
visible is one comparison. Preparing the bodies runs on all threads. For 162 cameras:

| Computer | Before | After |
|---|---:|---:|
| Clock held down by a simulation on half the threads | 2.8-3.8 s | 2.0 s |
| One camera on one thread, full clock: triangles / edges | 104 / 55 ms | 23 / 24 ms |
| Preparing the bodies | 150-200 ms | 22 ms |

`render_views` as a whole takes about 0.4 s less of 5 s. 1,366 answers for 1,355 cameras, among them near and
turned ones, ones inside a part and ones with a section, are identical, and so are the pictures.

The arithmetic for a block of triangles, and for the pieces of an edge, runs in short loops that the compiler turns
into vector instructions; before, it did so for none of the edge loops. Only triangles that may hold a pixel centre and
pieces longer than a pixel take the full path. With 1,000 components (3 million triangles, 1.6 million edge points) a
camera takes a third less time on 4 threads, and 10 to 15% less on 16, where the laptop's power limit slows every core.
The 76 answers compared, with sections, close-ups and other frame sizes, are the same byte for byte. Measuring several
cameras per pass over the triangles would not help: with a scene that fits the cache the time was the same.

One picture is drawn on all threads as well. Each body is projected and rid of the triangles between pixel centres
on its own, and then every thread draws the rest in its own rows, in the same order, so the pixels cannot differ.
Placing the meshes of the instances runs at the same time too. On the same 240 components, on a quiet computer and
together with the measuring above:

| | Before | After |
|---|---:|---:|
| One picture, 480x360, median of 11 cameras | 102-108 ms | 62-63 ms |
| Measuring 162 cameras | 1,916 ms | 1,158 ms |
| `render_views` | 5.2-5.5 s | 4.1-4.5 s |
| `contact_sheet` | 4.2-4.3 s | 3.2-3.7 s |

149 pictures with their depth and face records are the same byte for byte: cameras near and far, sections with and
without the removed half, close-ups, cutaways, wall thickness and contact sheets.

The Python side around the pictures (`services/mcp/shot_planner.py`, `cad_common.py`):

- `_edge_faces` sorts one mixed number per position instead of three coordinates, falls back to the coordinates
  if two positions share a number, and keeps the answer with the document's mesh: 584 to 296 ms, then 3 ms.
- The score tables grow by the views that the planner adds instead of being built again.
- The thin edge lines look at each point once instead of as the end of one segment and the start of the next:
  204 to 149 ms per picture for 376,000 points.

With the same engine, `render_views` goes from 4.6 to 3.4 s and `contact_sheet` from 3.3 to 2.6 s for the 240
components. The replies are the same, pictures included.

The score tables have a column per face or edge and a row per view, 250 MB for 600 components. They are
now freed when the plan is made (`features.forget`); the last two plans used to stay. Five of the twelve tables
served only to compute the others, and are no longer kept. Memory above the start in MB. The engine service
takes up to 430 MB more for 600 components, as before:

| Process that asks for the pictures | 300 components before | after | 600 components before | after |
|---|---:|---:|---:|---:|
| `render_views`, peak | 443 | 312 | 928 | 675 |
| `render_views`, afterwards | 443 | 133 | 813 | 287 |
| `contact_sheet`, peak | | | 926 | 644 |

The pictures and captions of 60 parts and assemblies, whole and aimed at a feature or at faces, are the same.

Every view asks the engine for the mesh handle and for the component names. Both replies used to carry the whole
document, and a mate stores a hash of each feature of the parts it joins: 7 MB for 300 pins in one plate, read 26 times
per `render_views`. `doc_activate` with `with_tree:false` and `doc_tree` with `keys` leave the rest out:

| Pins, each with two mates | 75 | 150 | 300 |
|---|---:|---:|---:|
| `render_views`, before | 1.0 s | 1.6 s | 4.5 s |
| `render_views`, after | 0.8 s | 1.2 s | 1.7 s |
| `render_views` of two named views, before | 0.20 s | 0.30 s | 1.24 s |
| `render_views` of two named views, after | 0.09 s | 0.13 s | 0.22 s |

An assembly without mates has a small document and gains nothing; there the time goes into measuring the cameras.

### Exports of assemblies

A STEP, IGES, BREP, DXF, DWG or SAT export checks every solid it writes and every solid it reads
back. Each distinct solid is now checked once, and the checks run at the same time. The DXF reader
decodes and heals up to 64 ACIS bodies at a time; the size budget still counts them in file order.
On 360 exports of random parts and assemblies the reports and the solids read back were the same.

240 components of 24 different parts on a Windows laptop, fastest of two calls, two alternating
runs:

| | Before | After |
| --- | ---: | ---: |
| BREP | 1,148-1,334 ms | 101-120 ms |
| DXF | 5,121-5,404 ms | 1,978-2,222 ms |
| SAT | 4,332-5,836 ms | 3,070-3,966 ms |
| STEP | 5,628-6,128 ms | 4,247-4,514 ms |

3MF, GLB, glTF, OBJ, PLY and 3DM exports mesh the bodies at the same time. The files are the same
as before, apart from the IDs and times that differ on every run:

| | Before | After |
| --- | ---: | ---: |
| GLB | 1,558-2,378 ms | 558-598 ms |
| 3MF | 1,942-2,779 ms | 702-738 ms |
| OBJ | 2,450-2,591 ms | 1,131-1,243 ms |

The size estimate in the export dialog (`export_tess_estimate`) meshes the bodies at the same time
too, and `eval_geometry_analysis` checks them at the same time. On the same assembly the estimate
went from 1,654 ms to 323 ms and the analysis from 881-902 ms to 208-211 ms, with the same
results.

The first face query (`doc_query`) traces every element to the feature that made it. The placed copies
of a component share those answers, and the elements are measured at the same time. In five pairs of
runs on a busy machine it went from 1,043-3,427 ms to 500-1,099 ms, with the same answers.

### Attachment check of long histories

`eval_feature_attachment` splits the finished part by every feature, one after another. The splits
now run at the same time, one batch ahead of the verdicts, which keep their order. The reports of
150 random parts were the same. A part with 120 features went from 4,490-4,708 ms to
1,770-2,240 ms.

### Solid health of repeated parts

`eval_solid_health` checked every copy of a part in an assembly. A placed copy now takes the report
of the first one under its own body ID. A part with free, non-manifold or tiny edges or sliver
faces is still checked copy by copy, because its report names places in the assembly. The check of
300 copies of a bracket went from about 5 s to 0.04 s.

### Measuring without changing the part

An OCCT Boolean writes tolerances and curves into the shapes it is given unless it runs with
`SetNonDestructive(true)`, and a prism adds curves to the edges it is swept from. Section
properties, the symmetry check, the removal check of an assembly and the open-bore test for CAM
did this to the open part. One removal check of four brackets took the assembly from 229 edge
curves to 2,423, and native files grew by 3-5% after one `dfm_check` and one symmetry check.
They now leave the part as it is, and so must every new measurement.

The symmetry check also runs its Boolean in parallel: 64 checks of eight imported parts take
18 s instead of 31 s. A section takes 10-20 ms more, because it can no longer reuse the curves
that an earlier one left behind. The results of 360 sections, 64 symmetry checks and 294 removal
directions are the same to the last digit.

### Integrity census of an assembly

`eval_model_integrity` (`inspect_model_integrity`) checked and measured every solid one after another. Copies of
a part now share one validity check, and volumes, centroids and boxes are measured on several threads, each at
its own place, so no digit changes. The first census of 1,000 components of 12 parts takes 0.5 s instead of
2.7 s. Later ones already used the kept results and still take 0.3 s. The reports of 24 random assemblies with
overlaps, contacts, mirrored parts and moved components are the same to the last byte.

Solids closer than `proximity_mm` are then measured against each other: their distance and the volume they share.
These pairs are now measured on several threads, and the report is still made in their order. A pair that fails or
runs out of time beside the others is measured again on its own, so a busy computer adds no failures. Seconds for
the first census of 200 components of 12 parts, on Linux with 12 threads, two alternating runs each:

| Pairs measured | Overlapping | Touching | Before | After |
| ---: | ---: | ---: | ---: | ---: |
| 2,681 | 895 | 1,003 | 12.8-14.1 | 3.5 |
| 1,425 | 552 | 27 | 5.7-5.9 | 1.4 |

These reports, those of the 24 random assemblies, and one where every pair runs out of time are the same as before.

### Mesh exports of plates with many holes

STL, 3MF, GLB and OBJ exports, their size estimate and `cam_extract` mesh a private copy of the part
at the requested quality. The kernel takes seconds for a flat face with hundreds of holes, so these
faces now go through the display's method for them (`mesh_with_flat_faces_apart`). It uses exactly
the nodes on the face's edges, as the kernel does. Clipping ears can leave needles between nodes of
different holes that are almost in line, so exports swap diagonals until the triangles are as well
shaped as the kernel's (`even_out`). On 60 random plates the exports had the same nodes, triangle
counts and volumes as before, and every one was closed.

Milliseconds on a Windows laptop for a plate with 400 holes, fastest of several calls in
alternating runs. Other work was running, so only the ratios count:

| | Before | After |
| --- | ---: | ---: |
| Size estimate | 2,234 | 342 |
| STL | 2,347 | 500 |
| 3MF | 2,262 | 456 |
| GLB | 2,360 | 398 |
| OBJ | 2,577 | 588 |
| CAM reading | 5,449 | 3,173 |

Three more callers mesh a copy or new faces and now use the same method: the lines of the symmetry
check, the regions of a sketch and the overlap meshes of `eval_interference`. Square plates with n x n
through holes, CPU seconds, medians of alternating runs on a busy 12-core Linux machine:

| | 15 x 15 | 23 x 23 | 30 x 30 |
| --- | ---: | ---: | ---: |
| Symmetry check | 2.72 → 0.84 | 9.02 → 1.41 | 23.33 → 2.15 |
| Sketch regions | 0.44 → 0.16 | 1.67 → 0.42 | 3.47 → 0.61 |
| Clash check of two plates, with overlap mesh | 3.25 → 2.65 | 14.95 → 10.56 | 33.47 → 25.55 |

600 random plates with round, slotted and polygonal holes, upright and tilted, and 16 imported parts
at four deflections gave the same nodes (to 1e-12 mm), triangle counts, areas and volumes as the
kernel, and identical curved faces. Of 180 plates with holes less than 0.001 mm apart, the kernel left gaps in the
mesh of 22, in some over most of the face, and this method in none. `face_points` and
`eval_fit_cylinder` stay with the kernel: they work on the document's own faces, where it keeps a finer
mesh that is there and this method would replace it.

#### Holes that touch a pocket or each other

Where a pocket's side is tangent to a hole, the two outlines of the plate's top share a corner. The sweep gave up
on those, ear clipping then took quadratic time and came out two triangles short for every shared corner, and the
kernel meshed the face a third time. The sweep now pairs the edges around such a corner so that each piece of the
plate between two of them is a corner of its own, and both outlines have one node there, as in the kernel's mesh.
A plate with 1,600 holes and a 20 mm pocket that touches eight of them, the engine in its own process on Linux,
medians of three alternating runs (CPU seconds and MB):

| | CPU | Peak | After |
| --- | ---: | ---: | ---: |
| Cut the pocket, with display | 11.6 → 4.8 | 549 → 397 | 395 → 269 |
| One more cut | 8.4 → 1.2 | 660 → 416 | 532 → 288 |
| `cam_extract` mesh | 12.6 → 1.2 | 1,829 → 465 | 636 → 401 |

141 random plates with holes that touch pockets, each other or the rim gave the same nodes, triangle counts,
volumes, regions and toolpaths as before; some diagonals between the same nodes differ.

Rings that touch where one of them has no corner are still left to the kernel. The sweep could read freed memory on
them, which it no longer does.

### Importing meshes of plates with many holes

An STL, 3MF, OBJ, GLB or 3DM import turns a closed mesh into a solid, in which each flat side of a
plate is one face with a wire of short edges around every hole. Two steps grew with the square of
the edges of such a face:

- BRepCheck looks for each corner among all edges of the face. The import now uses `brep_valid`,
  which checks a flat face with many holes in parts. It does so from 17 holes on when the face has
  more than 512 edges, because faceted holes are neither few nor simple, and ends a part after 128
  edges, or twice those of the outer wire.
- `exact_volume` integrates the edges of a large face in batches, and loading the face for a batch
  walks all its edges. A face is now split into at most 48 batches.

Plates with round holes saved as STL, CPU seconds, medians of alternating runs on a busy 12-core
Linux machine:

| Holes | Triangles | Before | After |
| ---: | ---: | ---: | ---: |
| 30 | 4,392 | 1.00 | 0.78 |
| 60 | 8,772 | 2.4 | 1.4 |
| 125 | 18,260 | 5.7 | 2.7 |
| 250 | 36,512 | 16.3 | 6.0 |
| 500 | 73,012 | 54.9 | 12.9 |

The elapsed time fell in the same way, for 250 holes from 31 to 9 s. 300 random meshes (up to 70
holes; also with noise, moved holes, flipped or missing triangles, other units and two bodies) and
STL exports of 16 imported parts gave the same bodies, volumes, checks and messages as before.

#### Memory

An imported mesh became a face per triangle, or per flat side, and then took eleven kilobytes of memory
per triangle at the peak. Most of it was spent on nothing:

- The display mesh went through BRepMesh, which models every face and edge before it finds that the
  face has its triangles already. `mesh_changed_faces` now leaves out a face that carries the triangles
  of its import (`keeps_imported_mesh`), and passes it only as the neighbour of a face that is meshed.
- The solid is stored in the document as text, and up to seven copies of that text were alive at once:
  for the feature, the edit, the compiler, its normalized feature, the hash of the feature, the decoder
  and the reply. The text is now moved, read in place, hashed while it is written, and written and read
  in pieces. `import_part` asks for a reply without it (`compact_tree`).

Plates with round holes, memory above the start in MB, in a new engine service with tcmalloc as in the
releases, and in the process that asks it for the import:

| | Triangles | | Peak before | Peak after | CPU seconds |
| --- | ---: | --- | ---: | ---: | ---: |
| 400 holes, STL | 59,212 | engine service | 572 | 292 | 10.1 → 8.8 |
| | | caller | 93 | 0 | |
| 1,600 holes, 3MF | 236,812 | engine service | 2,467 | 908 | 41.9 → 34.4 |
| | | caller | 389 | 0 | |

The service still holds its peak when the import ends, before and after this change.

400 random STL, 3MF, OBJ, GLB and PLY meshes (holes, noise, missing triangles, two bodies) and the
meshes of 15 imported parts, each then cut, exported in four formats, saved and opened again, gave the same replies, display meshes and files.

#### Meshes of curved surfaces

A curved surface has no flat sides to merge: each triangle becomes a face. An STL with 1,000,000 such
triangles made the engine grow to 31 GB. Most of that is now gone or never starts:

- `BRepCheck_Analyzer` keeps its findings for the whole shape until it is done, 13 KB for each face.
  `brep_valid` checks the faces in groups above 1,024 faces, as it does for plates with many holes.
- The text of the solid was copied again while the feature was added, checked and compiled, and for
  `compact_tree` once more only to be thrown away. It is now moved or read in place.

What is left grows with the faces and edges of the body, so some meshes cannot fit. `MeshMemory`
(`core/doc/formats.h`) estimates the need from the faces, edges and triangles of the body before it is
built, for all bodies of a file together. It counts the autosave that follows an import, because that is
the peak: with the kernel's model of `geometry.step` it takes twice what the import does. The first figures were
4.5 KB, 18 KB and 0.3 KB each. Since replies leave the geometry text out and the STEP snapshot takes half the
memory (below), they are 1 KB, 11 KB and 0.1 KB: 17.6 KB for each triangle of a curved mesh, where 17.8 to 18.3
were measured with 48,840 to 99,856 triangles. Of nine meshes, no estimate is above the measured need and the
lowest is two thirds of it. The limit is `governor::free_bytes()`: all the
memory that is free, and not the share a study may take, so a file that fits is not refused. Above it
STL, OBJ and PLY files open as a mesh reference, and other formats fail; both name the two figures.

Peak of a new daemon with tcmalloc in MB (24 MB when it starts), and processor seconds of the import:

| STL | Triangles | `import_part` | App | Autosave after it | CPU |
| --- | ---: | ---: | ---: | ---: | ---: |
| curved | 19,320 | 457 → 193 | 519 → 316 | 750 → 728 | 3.4 → 3.9 |
| curved | 48,840 | 1,108 → 447 | 1,171 → 745 | 1,888 → 1,758 | 8.3 → 8.9 |
| curved | 99,224 | – → 883 | | – → 3,350 | 18.8 |
| curved top, flat sides | 50,172 | 589 → 247 | 668 → 419 | 958 → 935 | 4.6 → 4.5 |
| plate with holes | 64,512 | 290 → 265 | 331 → 325 | 723 → 722 | 8.6 → 9.3 |
| block | 50,172 | 48 | 56 → 55 | 66 | 0.2 |
| open surface, sewn | 20,000 | 296 | 392 → 407 | 735 → 736 | 18.9 → 18.6 |
| curved, 4 GB limit | 998,000 | 476, as a reference | 476 | 410 | 1.7 |

400 random STL, OBJ, PLY and 3MF meshes (holes, noise, missing, doubled and turned triangles, several
shells, other units) and STL exports of 15 imported parts gave the same replies, volumes and display meshes
as before. 250 curved bodies with one damaged face got the same verdict from `brep_valid` as from the kernel's check.

#### Working on a part with a large import

An import keeps its solid as text in the document, 1.7 KB for each triangle of a mesh. Every open, edit, undo and
change of tab sent that text to the app, which never reads it, and the service kept another copy for each open
document to send with its events.

* The app now asks for replies without it (`omit_geometry_text`, `contracts/worker_rpc.md`). The key is absent and
  not empty, so parameters that come back from a dialog cannot replace the geometry. `omitted_geometry` carries
  the identity of the whole document, which the app compares and saves with topology runs.
* Events and the service's last reply of each document never hold the text. `cache.json` in a saved file had it a
  second time, beside `document.json`.
* The undo and the redo list each kept a whole copy of the document. The first entry of one now shares the text of
  the other, and so do the snapshots for Cancel.
* `json::dump()` of a large document needs up to three times its size while the string grows. `document_json` and
  `DocumentJsonWriter` (`core/doc/geometry_text.h`) reserve the size or hash the text where it is stored. Hashes and
  files stay the same to the byte.

Service with tcmalloc, 24 MB when it starts: peak in MB and seconds of each step, before and after. Both were
measured without the change under [Memory while saving and opening a part](#memory-while-saving-and-opening-a-part).

| Step | 19,320 triangles | 48,840 triangles | STEP file of 4 MB |
| --- | ---: | ---: | ---: |
| import | 316 → 196, 2.2 → 1.8 s | 746 → 444, 6.1 → 5.1 s | 159 → 160 |
| small edit | 451 → 229, 0.9 → 0.25 s | 1,237 → 618, 2.0 → 0.7 s | 137 → 126 |
| undo | 451 → 350, 1.1 → 0.6 s | 1,196 → 771, 2.5 → 1.4 s | 133 → 114 |
| change of tab | 483 → 161, 0.7 → 0.1 s | 1,135 → 363, 1.5 → 0.3 s | 110 → 87 |
| save | 703 → 576, 5.1 → 3.8 s | refused, see [below](#saving-a-part-with-a-large-import) | 149 → 138 |
| open again | 414 → 345, 1.3 → 0.8 s | | 113 → 106 |
| at rest after the edits | 218 → 155 | 505 → 345 | 93 → 87 |

The app itself, 138 MB when it starts, with edits from a second client and its own undo and redo:

| App | 19,320 triangles | 48,840 triangles |
| --- | ---: | ---: |
| highest during an edit | 452 → 195 | 533 → 274 |
| at rest after the edits | 390 → 193 | 524 → 267 |
| highest during undo or redo | 490 → 196 | not measured |

An ordinary part takes the same memory and time as before, and the 3D view and the feature tree show the same picture.

510 random documents with imported meshes and STEP files went through edits, refused edits, undo, redo, copy and
paste, configurations, saving and opening in the old engine, the new one, and the new one with short replies.
Replies and files were the same apart from the text, and each engine opened the files of the other.

Tools of the agent still get the text in their replies.

#### Saving a part with a large import

The geometry text of an import took `document.json` past the 64 MiB a file may have in one entry from about 38,000
curved triangles on. Such a part opened and could be edited, but saving failed after 9 s (`required document and
build-state payloads exceed archive limits`), and so did every autosave, which only the log of the service said.
After a crash nothing was left of it.

* A document may now be larger by the geometry text it holds, up to 960 MiB of it (`contracts/stepplus.md` §50).
  Everything else in a file has the limits it had, and a document up to 64 MiB is written as before, to the byte.
* The reader takes the text out of the document before it parses the rest (`parse_document`,
  `core/doc/geometry_text.h`), because `json::parse` holds a long string three times over.
* The feature tree of an assembly reads the document of each part in the app. It now leaves the text out: for a part of
  48,840 triangles that takes 87 MB and 0.35 s in place of 335 MB and 0.96 s, and the rows no longer keep the text.
* An import that would exceed the new limit is refused when it is opened, as a mesh reference for STL, OBJ and PLY.

Service with tcmalloc, 24 MB when it starts, parts from a curved closed STL: peak in MB and seconds. Left of the
arrow is the version before "Working on a part with a large import" and "The STEP snapshot", whose savings are
included. The autosave comes right after the import, the save six seconds later.

| Step | 19,880 triangles | 40,000 | 48,840 | 64,512 | 99,856 |
| --- | ---: | ---: | ---: | ---: | ---: |
| import | 355 → 200, 2.0 → 1.9 s | 689 → 376, 4.7 → 3.4 s | 791 → 452, 5.2 → 4.4 s | 588, 5.6 s | 895, 9.1 s |
| autosave | 684 → 382, 3.7 → 3.7 s | refused → 722, 5.9 s | refused → 866, 7.4 s | 1,151, 9.4 s | 1,716, 14.9 s |
| save | 711 → 382, 4.0 → 3.0 s | refused → 711, 5.8 s | refused → 761, 7.7 s | 1,105, 9.3 s | 1,770, 15.2 s |
| save again | 601 → 382, 2.0 → 1.4 s | 789, 2.7 s | 759, 3.4 s | 1,026, 4.4 s | 1,757, 7.5 s |
| open again | 458 → 210, 1.4 → 0.5 s | 353, 1.0 s | 504, 1.3 s | 651, 1.7 s | 986, 2.5 s |
| `document.json`, in the file | 34.1, 10.2 MB | 69.4, 19.7 MB | 84.6, 25.9 MB | 111.8, 34.5 MB | 173.1, 53.8 MB |
| file | 50.7 → 40.4 MB | 80.1 MB | 100.3 MB | 132.8 MB | 206.0 MB |

Beside a document above 64 MiB the writer does not count `geometry.step` in the budget of the caches, as no reader
does. When it did, parts of 64,512 triangles and more lost their display mesh and were meshed again when they opened:
99,856 triangles took 2,246 MB and 7.2 s. Smaller documents keep that reserve, so that their files do not change.

Compressing the text in the document, or a member of its own for it, was ruled out. With the B-rep deflated before
base64 the document of 49,950 triangles has 27 MB in place of 86, but earlier versions would open such a file
without its geometry unless the container version changed, and a file they can read must not change. The file itself
would shrink by no more than 8 MB, as the archive compresses the text already.

### Chamfers and fillets on plates with many holes

OCCT's blend builder and its self-intersection check go through every edge of a flat face for each
hole in it, so their time grew with the square of the number of holes. A body with a flat face with
more than 24 holes or bosses is now taken apart there (`geom::BodyParts`): each piece is a closed
solid with a few of them, and the rest filled in. The pieces are blended one by one and joined in
the face and edge order OCCT gives them on the whole body, which references depend on. Where the
pieces do not fit together, or the result fails its checks, the whole body is blended as before;
variable-radius fillets always are. The self-intersection check works through such a body the same
way, and checks it whole when a piece is not clear.

A chamfered body also went through `BRepCheck` three times; now it goes through once. And the
mesher places the points on a body's edges on one thread, because on Windows its threads spent
that time waiting for one lock.

Changing the chamfer on the top rims of a plate with n holes, milliseconds until the reply,
the fastest of six alternating runs on a 22-thread Windows laptop that was also running other
work:

| Holes | Before | After |
|---:|---:|---:|
| 25 | 138 | 104 |
| 49 | 279 | 175 |
| 100 | 590 | 306 |
| 196 | 1600 | 589 |
| 400 | 4450 | 1248 |

Where only some of the edges around a hole or boss are picked, the whole body is blended as before:
OCCT then orders the loops of the flat face, and with them all faces and edges of the body, by more
than the picks. The first version did not do this and numbered them differently. 294 random plates
with round, rectangular, L- and T-shaped pockets and sharp or rounded outlines, their edges picked
in any order, gave the same volumes, faces, edges and owners, in the same order. 860 bodies, a part
of them with real collisions, got the same self-intersection verdicts.

Constant-radius fillets were added later. Changing the 0.3 mm fillet on the top rims of n holes,
milliseconds, medians of three alternating runs on the same laptop, with the meshing described in
the next section in both:

| Holes | Before | After |
|---:|---:|---:|
| 25 | 160 | 158 |
| 100 | 523 | 448 |
| 196 | 1161 | 856 |
| 400 | 3140 | 1693 |

302 random plates as above gave the same result as OCCT on the whole body, in the same order.

### Showing bores, cones and rounded rims

The display mesh of a hole's rounded rim is a plain grid of about 2,000 triangles, but OCCT finds
them with a general triangulation, one node at a time. The same goes for bores and conical
chamfers. OCCT still places the nodes; when they form a full grid, `GridMeshAlgo` now splits its
cells into triangles directly. Any other face is triangulated as before. The volume and area shown
for each body are now added up from the triangles (`shape_volume`, `shape_area`), which gives what
OCCT's own integration over the mesh gives in a fraction of the time.

Changing the 0.3 mm fillet on the top rims of a plate with n holes, milliseconds until the reply,
medians of three alternating runs on a 22-thread Windows laptop:

| Holes | Before | After |
|---:|---:|---:|
| 25 | 370 | 172 |
| 100 | 1211 | 548 |
| 196 | 2522 | 1205 |
| 400 | 5912 | 3172 |

On 2,690 random bodies all but 3 of 22,200 faces got the same nodes and as many triangles as from
OCCT; on those 3, OCCT had left out one node of the grid.

### Changing a fillet on Windows

A fillet is built in a separate helper process, so that a kernel crash cannot end the app.
Starting that process took longer than a small fillet. The next helper is now started in the
background after each fillet and waits up to a minute for its job
([contract](../../contracts/shape_build_worker.md), v8). It holds about 26 MB while it waits.

Changing the radius on a 100 x 70 x 30 mm box, 0.3 s apart, ms until the reply, medians of three
alternating runs of eight edits on a 22-thread Windows laptop that was also running other work:

| Fillet | Before | After |
|---|---:|---:|
| 4 upright edges | 158 | 61 |
| Top outline | 180 | 71 |
| All 12 edges | 286 | 170 |

The first fillet after a minute without one still waits for its helper to start.

### Fillets larger than the part has room for

A radius that cannot be built is corrected to the largest one that can. That took 16 to 20 attempts,
each built in the helper process. The failures are quick. The successes are not, and the closer to
the limit, the slower: the self-intersection check alone was about 60 % of their time.

* The check intersected every pair of faces and edges whose boxes overlap, and next to a rounded
  rim nearly all do. `NearbyPairs` drops the pairs whose convex hulls (`geom::Hull`) are further
  apart than their tolerances. This helps every fillet that is checked.
* The search halved its way to the limit. That is nearly always where a face runs out of room, so
  `fillet_size_limits` reads those radii off the part, and the search first tries the two steps
  around them. A right guess ends it; a wrong one still narrows it. The steps are the same as
  before, and so is the radius found.
* The corrected radius is written into the document, which then compiles again. That compile now
  takes the fillet the search built (`known_fillet`) instead of building and checking it again.

Milliseconds until the reply, medians of five alternating runs on a 22-thread Windows laptop that
was also busy with other work:

| Part | Asked → built, mm | Attempts | Before | After |
|---|---|---:|---:|---:|
| 100 x 70 x 30 box, all edges | 25 → 15 | 18 → 6 | 3729 | 1233 |
| The same, 4 upright edges | 50 → 35 | 20 → 6 | 1489 | 423 |
| The same, top outline | 45 → 30 | 20 → 6 | 1482 | 422 |
| L-shaped bracket, all edges | 12 → 5 | 20 → 9 | 4919 | 1414 |
| Block with a pocket, all edges | 8 → 5 | 17 → 6 | 7299 | 1443 |
| Plate with 12 bosses, round edges | 5 → 2 | 17 → 7 | 4643 | 1028 |
| Plate with 6 bosses, all edges | 4 → 2 | 18 → 7 | 5771 | 939 |
| Plate with 36 holes, top | 3 → 2 | 16 → 6 | 11299 | 1058 |
| Plate with 16 holes, round edges | 5 → 2 | 17 → 7 | 7071 | 871 |

220 random parts, 145 of which needed a correction, gave the same radii, volumes, messages and face
owners, but for one: there some radii below the limit fail too, and the search now ends at 10.9996 mm
instead of 10.972 mm for 11 mm asked. They took 41 % fewer attempts. Limits set by something else,
such as a slanted pocket that meets the outline at a corner, still take the full search and a few
attempts more than before.

### Clash checks in large assemblies

Without a clearance threshold, as in the app's own dialog, a clash check reports the exact gap of
every pair of parts: 4,950 gaps for 100 parts. Three things made that slow:

* The gap came from a search over pairs of edges and faces, and one measurement between two
  curved ones takes 5 to 100 ms. Most parts simply lie side by side. Then the gap is that of
  their convex hulls (`core/geom/hull_gap.h`), found in about 10 µs, provided the nearest points
  of the hulls are points of the parts. Where they are not, the hulls of single edges and faces
  rule out most measurements.
* The exact box of an overlap ran OCCT's particle-swarm search on every rounded edge and corner.
  A sphere or torus reaches furthest at an edge or at one of six known points, so
  `core/geom/optimal_box.cpp` tries just those.
* The features behind each overlap were looked up face by face, and each lookup measured the
  whole part again. All faces of a part are now looked up together.

Medians of three alternating runs on a 22-thread Windows laptop that was also running other work,
in seconds:

| Assembly | Clearance | Before | After |
|---|---|---:|---:|
| 100 filleted brackets, 90 clashes | every gap | 16.1 | 1.6 |
| | threshold | 14.2 | 1.5 |
| 2 drilled plates, 36 bolts, 36 nuts | every gap | 41.7 | 1.9 |
| | threshold | 1.8 | 1.3 |
| 60 different brackets | every gap | 16.2 | 3.0 |
| | threshold | 3.0 | 1.8 |

Both builds gave the same reports for these assemblies. Among 5,800 random pairs of shapes, 39
gaps differed by more than 1e-7 mm. In 24 the old search had missed the closest points of a cone
and gave up to 0.8 mm too much. It also called six pairs touching that are up to 4 mm apart, and
the other nine differ by about 1e-6 mm. Dense samples of the surfaces agree with the new values.
Gaps between spline edges and faces that no hull rules out are still slow.

**Plates with many fasteners.** A Boolean goes through every face of both solids, also of those
far from the other one. With 300 pins in one plate that was 300 times 300 holes. Before the
Common of two solids, `core/geom/near_part.h` leaves out the holes, pockets and bosses of each
that lie away from the other. It cuts the faces apart at the inner wires of flat faces; a group
whose whole border is such wires can go, and the flat faces simply continue there. A group
stays when anything else of the part passes through the space that would change. When the
Boolean of what is left fails or has a warning, the whole parts are used as before.

**Asking again.** The material that two parts share does not depend on the clearance asked for, so
the document now keeps it when the request changes: `describe_assembly` and then
`check_interference`, or two minimum clearances, intersect the parts once. The faces around an
overlap are kept as well.

Medians of three alternating runs on Linux while other work used the machine, in seconds (CPU
seconds in brackets). "Asked again" is the same document asked with another clearance:

| Assembly | | Before | After |
|---|---|---:|---:|
| plate with 75 seated pins | first check | 0.97 (1.4) | 0.46 (0.4) |
| | asked again | 1.1 (1.5) | 0.11 (0.1) |
| plate with 150 seated pins | first check | 3.1 (5.0) | 0.56 (0.9) |
| | asked again | 2.5 (5.3) | 0.33 (0.2) |
| plate with 300 seated pins | first check | 9.2 (19.1) | 1.5 (2.3) |
| | asked again | 10.8 (19.4) | 1.2 (0.5) |
| 300 brackets, 1,170 clashes | first check | 11.8 (19.3) | 11.7 (19.5) |
| | asked again | 12.3 (18.8) | 0.75 (1.1) |
| | the same check again | 1.1 (1.5) | 0.25 (0.1) |
| 300 parts, 50 copies of one unit | first check | 1.7 (2.9) | 2.0 (3.0) |
| | asked again | 2.3 (3.2) | 0.33 (0.4) |

The replies of 500 random assemblies and of 136 pairs of imported parts are the same but for the
last bit. In 34 of the assemblies the faces of an overlap come in another order, so their sum
rounds differently, by at most 1e-14 of the value.

A result is not reused for copies of the same two parts elsewhere in the assembly. It would be
exact only where the relative placement agrees to the last bit, and the location of the overlap
would be rounded differently. 300 parts made of 50 copies of one unit take about 1 s in all.

**The first check of imported parts.** An assembly of 75 detailed imported parts took about 185 s of
CPU. The same questions were asked several times, and some did not need their exact answer:

* Two solids whose faces have overlapping boxes went to a Boolean. Now each such pair of faces is
  first held against a plane between their convex hulls. The hulls contain the faces, and the plane
  must leave the tolerances of both plus 1e-6 mm free, so faces that touch or nearly touch never
  pass. Corners of every shell then tell whether one solid lies inside the other. Without that
  proof the Boolean runs as before. It answers 298 of the 664 pairs of solids here.
* Only the tightest gaps are listed (20 by default), but every gap was measured exactly. The search
  now stops for a pair once its gap is proven larger than the last one that is listed.
* A pair whose Common lost material is measured along lines. The mesh for that was made twice. It
  is now kept until the pair is done, and stores each corner once.
* The kernel tested each solid for being inside out again in every Boolean. That is now asked once.
* The faces around an overlap are first tried by the distance to their plane, cylinder, cone, sphere
  or torus.

Ranges of three alternating runs in a daemon on Linux, memory in MB:

| 75 imported parts, 2,775 pairs, 89 clashes | Before | After |
|---|---:|---:|
| CPU seconds | 183-187 | 133-139 |
| seconds | 26.5-28.3 | 23.2-25.1 |
| memory at the start | 108-109 | 108-110 |
| peak | 797-891 | 689-717 |
| right after | 592-800 | 256-261 |
| some seconds later | 169-171 | 165 |

Assemblies of 300 simple parts take as long and as much memory as before. The remaining time is
mostly Booleans of parts that do touch.

A gap that is not listed is no longer measured, so a failure to measure it no longer makes the
report incomplete. A pair that a plane separates no longer mentions a Boolean that failed.

### Assembly edits and open documents

Three Windows runs per build used `--assembly-copies 8`. These builds
(`67ec1f40769` and `84f97e3fb45`) already include the part and IPC
changes. The plate instances produced a 78.7 MiB display. All mesh
hashes matched, including the reloaded final position. Times are medians
in milliseconds. The memory columns give the **largest sampled increase**
in process private commit among all calls of that type, in MiB.

| Operation | Before ms | After ms | Before MiB | After MiB |
|---|---:|---:|---:|---:|
| Insert all eight | 1,904 | 1,562 | 200 | 91 |
| Unchanged mate solve | 265 | 5.2 | 79 | <1 |
| Unchanged rebuild | 265 | 5.4 | 79 | <1 |
| Move one plate | 415 | 222 | 163 | 10.2 |
| Explode | 377 | 285 | 65 | 50 |
| Collapse | 372 | 261 | 84 | 74 |
| Save | 2,413 | 2,383 | 182 | 181 |
| Reopen | 827 | 794 | 158 | 158 |

Each build contributed nine solves, nine rebuilds and fifteen moves.
Each other operation ran three times. The save and reopen still handle
the full archive. The Windows publisher can map its own large temporary
files read-only. This reduces private memory even when the mapped pages
still count toward the working set.

A part that fails to rebuild is remembered like one that loads, until its file changes
or an assembly is opened or explicitly rebuilt. Those try again, because a feature can
also fail on a time limit. In a robot arm of 27 components, one failing fillet had made
every mate solve take 22 s; a solve now takes 15 ms.

The archive still contained a redundant copy of the display. In one further
paired run (`84f97e3fb45` and `518429cac396`), moving the archive entry and
publishing directly from its bytes cut the sampled private increase on save
from 184 to 83 MiB and on reopen from 158 to 79 MiB. The open document keeps
the archive for playback until a live solve replaces it. The test took a
recovery snapshot before the first edit after reopen, moved one plate and
saved again. Reopening the snapshot and the new file restored their two
different mesh hashes in both builds.

A separate Windows run used `--live-copies 10`. Forty live revisions
with identical geometry went from 40 mappings (394 MiB) to one (9.84 MiB).
Changing colors instead produced 31 distinct packets. The original held
40 mappings. The revised build held 26 mappings (256 MiB) and six files
(59 MiB). Deduplication checks a recent candidate, so identical geometry
can still have more than one publication. All revisions remained readable
until close, which released the mappings and files. Private memory in the
color workload remained near 531 MiB. Shared payload bytes and private
commit measure different resources.

Every command on an assembly first checks that its source files are unchanged. That check looked for the
project folder once per source file, in every parent folder, though only an assembly's own components
need it. On an assembly of 240 components with 24 part files, `doc_resolve_pick` went from 12.6-13.7 ms to
5.7-6.8 ms and `doc_solve_mates` from 36-42 ms to 23-28 ms.

### Memory after the last document closes

An engine that had closed everything kept hundreds of MB, for three reasons.

* glibc gives each thread its own heap and keeps the free end of it, up to 64 MB a thread once a large
  block was freed. `malloc_trim` returns free pages inside a heap but not that end. The daemon now keeps 2 MB
  (`M_TRIM_THRESHOLD`), and maps blocks from 4 MB on their own. Fewer heaps (`M_ARENA_MAX`) saved less and cost
  5% CPU on a clash check. These two settings cost none there, when drawing 24 parts or editing a plate.
* Projected drawing views stayed in a cache of 48 entries after their source closed, though a document ID is never
  used twice. Opening, drawing and closing an assembly of 50 pins ten times left 117 MB in use, now 21 MB.
  An edit of the source also forgets the views of its older states.
* Closing an assembly with a drawing open compiled it and hid its lines again, to show the drawing as it was. A
  drawing that already shows the final state now keeps its lines. The other build also lost the folder of a saved
  assembly, whose component paths are relative to it, so its drawing turned empty when the assembly closed.

Anonymous and shared memory of one engine process in MB, 46 at the start, and after `malloc_trim`:

| Workload | Open | Closed, before | Closed, after | Time to close |
|---|---:|---:|---:|---:|
| Plate with 900 holes, 20 edits | 859 | 192-382 | 35 | 0.4-0.5 s either way |
| 300 pins, clash checks and a drawing | 307 | 280 | 63 | 6.7 s before, 0.14 s after |

The released Linux daemon links tcmalloc, which `malloc_trim` did not reach: it gave back nothing at all.
`core/hostd/tcmalloc_trim.cpp` now sends those calls to tcmalloc (the two settings above only matter to a daemon
built without it). That daemon, 24 MB at the start, old and new in turns:

| Workload | Open, before | Open, now | 18 s after closing, before | 3 s after closing, now |
|---|---:|---:|---:|---:|
| Plate with 324 holes, 25 edits | 268-270 | 192-194 | 300 | 77-78 |
| 150 pins, a clash check and a drawing | 154 | 138 | 154 | 83 |

The daemon returns free pages two seconds after the last close, edit, large reply or request of a second or more, and
every 15 s in any case. It used to do so between two requests of the same client, and after a clash check or a drawing
only on the timer. Returning them right after each edit cost 7-10 ms of 255 per edit, because the next one fetched
them back; after two quiet seconds it costs nothing measurable.

Parts of a closed assembly stay loaded within the limits under [What the caches retain](#what-the-caches-retain),
so reopening it is quick. Two minutes after the last document or drawing closed, they go too, with the owner
builds of picks, scaled copies and prepared studies.

Ten rounds of opening, working and closing leave the memory in use level for parts, assemblies, drawings, boards,
their 3D models, schematics and CAM jobs. Ten different assemblies add their parts to the cache (1.2 MB each
here), up to its limit.

Windows has no `malloc_trim`, and its heap returns large free blocks by itself. The drawing and cache changes apply
there too.

### The 3D view with a form open

The app keeps the finished picture of the 3D view and shows it again while nothing in it changed. It did
so only in the Model workspace with no form open. With a feature or mate form open, and always in Simulate
and Manufacture, it drew the whole model again in every frame: each key typed in the form and each move of the
mouse over it. The stamp of the picture now also covers what these views add to it: the picks of the open
form, the signs, arrows and welds of a study, flow lines, toolpaths and the stock. CPU time of the GUI
thread for one frame, with OpenGL in software (Mesa llvmpipe), as on a PC without a usable graphics
driver, two runs each:

| Document | Fillet form open | Simulate | Manufacture |
|---|---|---|---|
| Plate, 1,030 faces | 81-83 -> 2.5-2.8 ms | 81 -> 2.2 ms | 80 -> 2.4-2.7 ms |
| Plate, 3,031 faces | 212 -> 2.6-2.8 ms | 210-216 -> 2.0-2.5 ms | 208-213 -> 2.5-2.7 ms |
| Assembly, 75 members | 35-36 -> 2.1-2.3 ms | 35-36 -> 2.2-2.3 ms | 35-36 -> 2.4-2.5 ms |
| Assembly, 300 members | 130-133 -> 2.1-2.3 ms | 130-131 -> 2.1-2.2 ms | 128-130 -> 2.4-2.5 ms |

With a graphics card most of this time is the card's. Turning the model, a preview of the form, a hover
and a pick draw it once, as before. Toolpath playback, the exploded view, piping and hydraulic scenes,
measurements and drags still draw every frame. `CHUDWARE_SHOT=sketchstall` fails if an idle form
redraws the view.

### Opening a board in the app

Opening a KiCad file held up the whole app until the engine had read it. The app now keeps running
and the status line counts the seconds, as for a part. Going back to the tab of a schematic or board
fetched and parsed the whole document each time. The app now names the revision it shows, and the
engine sends the document only if it has moved on. The longest GUI-thread frame, in CPU time, when
opening a board of 100, 200 and 400 parts went from 188, 404 and 826 ms to 19, 43 and 82 ms (up to
98 in a second run), and a schematic of 400 resistors from 150 to 20 ms. Most of what is left reads
the answer into the editor. Going back to the board of 400 parts took one frame of 82 to 85 ms and
now none above 22 ms; an ordinary frame of that board takes 17 to 19 ms. `CHUDWARE_SHOT=docstall`
checks both.

### Motion studies of large assemblies

`simulate_motion` and `sweep_envelope` already reuse the result of a pair that did not move
relative to each other. In an assembly of 300 parts with one moving, that is nearly every pair in
every frame, and what was left was bookkeeping:

* Each frame wrote a row for all 45,000 pairs, though a study reads only overlaps and gaps that are
  too small. The other pairs are now counted without a row.
* Each solve copied the selectors of all mates, and compared every face of a part with every mate
  on it, looking up the selector's fields again for each face. Selectors are read in place, and the
  centre is compared first.

A plate with seated pins, one of them driven through 24 steps. Medians of three alternating runs on
Linux, in seconds (CPU seconds in brackets):

| Parts | Check | Before | After |
|---|---|---:|---:|
| 76 | none | 0.37 (0.28) | 0.23 (0.15) |
| | overlaps | 1.5 (2.2) | 1.3 (1.8) |
| | 1 mm clearance | 1.8 (2.5) | 1.2 (2.0) |
| 151 | none | 1.4 (0.86) | 0.42 (0.35) |
| | overlaps | 3.8 (7.9) | 2.8 (6.7) |
| | 1 mm clearance | 5.1 (8.8) | 3.1 (6.7) |
| 301 | none | 2.0 (2.0) | 0.73 (0.73) |
| | overlaps | 9.9 (41.8) | 6.0 (35.8) |
| | 1 mm clearance | 10.9 (42.5) | 6.4 (39.3) |

Most of the remaining time is the first frame, which intersects every pin with the plate. The
complete replies of 160 random mechanisms, seven studies each, are identical.

### Large sketches and mate solves

Systems with at least 128 unknowns solve each step with a sparse QR. Eigen's version pivots
column k on row k and does not move rows, so the damping rows come first, in the column order
chosen for the Jacobian. A closed chain of 284 arcs then factors in 0.7 ms instead of 450 ms,
and the factor holds 10,000 entries instead of 650,000. Whether each entity is fully defined
comes from a pivoted QR; singular values are only computed when a pivot is near the threshold.

That sketch now solves in 0.25 s instead of 1.0 s. All 2,626 distinct sketches from local parts
and the test corpus gave the same diagnostics, and coordinates within 3e-14.

### One conflicting mate in a large assembly

When a mate cannot hold, the damping of every attempt falls until the directions the mates leave
free no longer have a unique step. Each such step used to take a dense factorization of the whole
assembly, and one solve makes up to eight attempts. Parts that no mate ties together, except
through a fixed part, are now factored separately. A plate with n pins, each concentric and seated,
and a distance that contradicts one of them, in seconds of CPU time per tool call (median of three
runs; the old build with 300 pins ran once):

| Pins | Add the conflicting mate | Solve again | Drag a pin |
|---:|---:|---:|---:|
| 75 | 5.4 to 0.23 | 2.7 to 0.17 | 2.6 to 0.09 |
| 150 | 47 to 0.56 | 23 to 0.40 | 24 to 0.19 |
| 300 | 463 to 1.5 | 210 to 1.0 | 238 to 0.50 |

Without the conflict the times are as before. An attempt that succeeds after a step without a unique
solution is repeated with all parts together, because rounding in such a step can move a part within
its freedom. Every pose was therefore the same bit for bit in the 931 of 2,740 random assemblies
that solve. Of the other 1,809, 152 ended in another pose, 35 of them with another status for some
mate. The worst residual grew in 16 and shrank in 31. In the two sets where it was tried, moving the
mate points by one rounding step changed statuses and residuals of the old build more often than
that. Sketches do not use the separate groups.

Parts in one large connected group are still factored together: a free plate with 150 pins and a
conflict takes 10 to 13 s, nearly all of it in 32 dense factorizations of all 906 unknowns.

### Redundant mates in a large free group

A mate is redundant if it does not raise the rank of its group, which is the number of singular values
above a fixed limit. They used to be computed for the whole group at every mate. With nothing fixed
all parts are one group. Now each group keeps the motions its mates leave free, and a mate adds one for
each of its rows that clearly moves something in them. Two bounds make that exact. No motion left over
changes any row by half the limit, so the rank is no higher; one count for the finished group shows
that the rows that were added are independent, so it is no lower. Where a bound does not hold, the
singular values are counted as before. A plate and its pins, nothing fixed, CPU seconds of a solve:

| Pins | Before | Now |
|---:|---:|---:|
| 75 | 1.9 | 0.3 |
| 150 | 20 | 0.9 |
| 300 | not run | 1.6 |

Eigen's `BDCSVD` must not decide such a count, or give a null space, unchecked. It is wrong for some
matrices with independent or equal blocks (`core/solver/row_space.h`).

### Defining a new sketch

`add_features` adds relations and dimensions to every new sketch until it is fully defined, once in
the dry run and once for real. In a grid of plates only one line in each row and column gets its own
horizontal or vertical; the others are collinear with it. Each of those was still given an angle to
the axis. No such angle can be kept, and a solve with one of 0 or 180 degrees does not converge, so
the batch was halved again and again, with a failed solve each time. A line that is exactly
horizontal or vertical no longer gets one. `sketch_fully_define` on plates with a hole each,
processor time on a busy machine:

| Lines and circles | Before | After |
|---:|---:|---:|
| 25 | 0.6 s | 0.03 s |
| 50 | 2.1 s | 0.05 s |
| 100 | 20 s | 0.13 s |
| 200 | not finished after 7 minutes | 0.35 s |

2,000 random sketches (plates, slots, chains, circles; square, turned, mirrored and slightly crooked)
were defined by both builds. None kept a different number of degrees of freedom and 1,981 gave
identical constraints. In 13 only label positions or a rounded angle moved, by at most 0.006 mm and
0.13 degrees. In 6 crooked ones an angle of 0, 90 or 180 degrees became another dimension that fixes
the same line.

### Undo and electronics edits

The following single Windows runs used the same changes, edit order and
validation calls for each build. On a part with 12,000 circles in a
suppressed sketch, 100 small study edits added 147.8 MiB to private
commit before and 2.2 MiB after. Median edit time went from 27.4 to
17.3 ms. The test undid and redid ten changes and reverted checkpoints.

An extreme test replaced a 3 MiB string on each of 105 edits. Edits,
undo, redo and cleanup took 258 and 111 seconds. Peak working set fell
from 325 to 267 MiB. This traded RAM for disk space. Temporary journal
storage grew from 45 to 102 MiB because the new budget includes spare
string capacity. The test damaged one spilled entry, checked that
restoration failed and verified that clearing history removed the files.

For electronics, a batch of 1,000 route operations went from 849 to 92 ms
and 1,000 tracks from 1,010 to 108 ms. Creating 1,000 notes went from
845 to 29 ms. Editing 100 notes in separate requests took 6.30 s before
and 1.26 s after. Private commit grew by 11.2 and 0.4 MiB respectively.
The IDs, tree and validation output matched across builds.

### Placing parts on a board

`services/ecad/place.py` seats each part at the first free position of a spiral
around its target. It tried every position against every part already placed, so
a crowded board of 100 parts took 143 million box tests in Python. Now arrays
rule positions out, one placed part at a time, by a margin above their rounding.
What is left goes through the exact test in the same order, so the same position
wins. Once a free position off the board is known, the search also ends where the
board is out of reach. `drc.ratsnest` measured every pair of terminals again for
each airwire; each terminal outside the tree now keeps its nearest one inside.

CPU seconds in `place_board` on generated boards: mixed packages (left) and
equal resistors with few nets (right).

| Parts | Mixed before | Mixed after | Resistors before | Resistors after |
|---:|---:|---:|---:|---:|
| 50 | 0.27 | 0.03 | 0.16 | 0.02 |
| 100 | 29 | 0.15 | 14.8 | 0.10 |
| 200 | 348 | 0.5 | 340 | 0.5 |
| 400 | not run | 2.3 | not run | 2.5 |

Another board of 100 parts, with 190 pads on the ground net, went from 7.4 to
0.14 s. 330 boards of 5 to 60 parts, with fixed parts, holes, keepouts, parts
on both sides and outlines too small for them, came out identical, as did the
routed documents and saved files of the whole flow. Routing is now what takes
the time from 100 connected parts on.

### Placing many symbols in one call

`ecad_place_symbol` applies each symbol of a batch as its own edit, so each is an
undo step with its own revision, and a bad entry leaves the others in place. For
each one it also read the whole schematic back four times and wrote the recovery
snapshot besides the file. `ecad_session.batch` now leaves the reading back and the
snapshot to the end. The check before an edit asks for the status only, and the pin
list comes from the reply to the edit. Equal resistors, recovery snapshots on, CPU
seconds of the process, median of three runs taken in turns (one at 400):

| Symbols | Before | After |
|---:|---:|---:|
| 50 | 0.85 | 0.40 |
| 100 | 2.7 | 1.1 |
| 200 | 10.1 | 4.2 |
| 400 | 41 | 18 |

The file is still saved after each symbol. Saving is what gives a symbol its KiCad
UUID, and the undo steps keep the UUIDs the document had when they were taken: with
one save at the end, undoing one symbol gave all the others new UUIDs in the file,
which breaks their links to the board. Making the batch linear needs an engine call
that applies the operations as separate undo steps and replies once.

### Wiring many pins in one call

`ecad_wire` uses the same batch for its connections, and reads the net and the
unconnected pins from the reply to the edit. It read the schematic back three times
for each connection. A chain of equal resistors, recovery snapshots on, CPU seconds of
the process, median of three runs taken in turns (one at 400):

| Connections | Before | After |
|---:|---:|---:|
| 50 | 1.2 | 0.6 |
| 100 | 4.0 | 2.3 |
| 200 | 15.9 | 8.2 |
| 400 | 60 | 38 |

The other schematic tools take one entry for each call. Of the 0.13 to 0.17 s of a
label, power port, junction or no-connect marker on 200 resistors, one reading is
0.01 s, so they stayed as they were.

### Power check of a filled board

`ecad_run_pdn` samples the copper of a net on a 0.1 mm grid and at 16 points on every side of a
cell. For a pour it tested each of those points against each edge of the filled outline, and a pour
has a few edges around every pad it clears. Each edge is now only looked at in the rows it spans.
Generated four-layer boards, +3V3 net with one filled plane, processor time on a busy machine:

| Parts | Before | After |
|---:|---:|---:|
| 60 | 50 s | 1.2 s |
| 125 | 314 s | 2.4 s |
| 250 | not finished after 30 s | 4.8 s |

The tool gives up waiting after 30 s, so before this it never answered directly on these boards (60 parts
took 50 s or more).
The sparse solve is now most of what is left. 5.6 million points against 6,000 random outlines, some
running exactly through the points, gave the same answer, and so did the whole report for two nets of the 60-part board and one of the 125-part board.

A pour that was never filled is filled in Python for this check. That now tests only the cells near
each pad, track and relief, and finds the seam to each hole with arrays: 7.6 s became 0.95 s for one
plane of the 60-part board. 2,100 random boards gave the same outlines.

The solver needs about a kilobyte for each cell of copper. The arrays that built its matrix, and two
earlier copies of the matrix, stayed in memory beside it, and so did the 16 samples of every cell side.
They are now freed before it starts. Generated four-layer board with 400 parts, ground net, memory
above the start in a fresh process:

| Cells of copper | Peak before | Peak after |
|---:|---:|---:|
| 343,000 (0.25 mm) | 657 MB | 503 MB |
| 930,000 (0.15 mm) | 1,951 MB | 1,431 MB |
| `ecad_run_pdn` at its own 0.1 mm | 4,621 MB | 3,457 MB |

The reports for 60 nets of a 100-part board and 80 nets of the 400-part board are the same as before.

The rest was the factors of the direct solver, which grow faster than the board. The network is now
solved with conjugate gradients on a series of coarser networks (`_solve_spd` in `services/ecad/pdn.py`):
each level joins 3 × 3 cells of copper that touch, apart for each layer, until 2,000 nodes are left for the
direct solver. Joining the layers as well took three times as many steps. The copper is also sampled one
layer at a time, and node numbers take 32 bits. Same board and net:

| Cells of copper | Peak before | Peak after | After the step | CPU before | CPU after |
|---:|---:|---:|---:|---:|---:|
| 343,000 (0.25 mm) | 454 MB | 122 MB | 27 MB | 1.7 s | 1.1 s |
| 930,000 (0.15 mm) | 1,400 MB | 305 MB | 73 MB | 5.3 s | 2.4 s |
| 2,058,000 (0.1 mm, its own) | 3,407 MB | 642 MB | 20 MB | 15.2 s | 4.8 s |

The whole call of `ecad_run_pdn` at 0.1 mm went from 3,463 to 715 MB and from 16.0 to 6.1 s. What is left after
the step is free memory that glibc holds; `malloc_trim(0)` returns all of it.

443 random boards (2 to 8 layers, islands, open pads, blind vias, arcs, up to 1.1 million cells) were also
solved with a direct solver that is refined in 80 bits. Voltages, drops and current densities are the
same in all three; the current of a few plated holes rounds the other way in its fourth decimal. The heat of a net was up to 3.4 × 10⁻⁷ W away from the refined solution before, and is
at most 6 × 10⁻⁹ W away now. Where cells, vias or parts carry equal values, another one can come first in a list.
None of them fell back to the direct solver (`MAX_ITERATIONS`).

A net that does not fit in memory used to end in `SUPERLU_MALLOC fails for buf` with the advice to
check the routing. The reply now says that memory ran out and to pass a coarser `resolution_mm`.

### Filling copper pours

Filling the pours of a board took longer with every pad, track and pour, although the
grid it works on only grows with the area:

* Each pour collected the copper of the whole board again, and searched the list of nets
  for the class of each piece. `fill_zones` now does both once. Every edit of a board
  with pours fills them, on a coarser grid, so this shortens edits as well.
* The count of pour islands in the reply of `ecad_fill_zones` measured every pad against
  every edge of the pour in JSON. It now works on plain numbers and leaves out edges whose
  box is out of reach. It also takes the airwires from the check that follows the fill.
* Holes are joined to the outline of a pour by a seam between their closest corners, which
  looked at the whole outline and copied it for each hole. The outline is now kept in runs
  of 64 corners with a box each, and the first look only sets a limit.

Generated boards with mixed parts, tracks and vias, CPU seconds of the call. The smaller
numbers of pours are one on each copper layer, the larger ones have others on top:

| Parts | Layers | Pours | Fill before | after | Adding a track before | after |
|---:|---:|---:|---:|---:|---:|---:|
| 100 | 2 | 10 | 0.65 | 0.26 | 0.22 | 0.15 |
| 200 | 2 | 18 | 1.8 | 0.64 | 0.66 | 0.36 |
| 400 | 2 | 2 | 5.1 | 1.4 | 1.2 | 1.0 |
| 400 | 2 | 35 | 6.9 | 1.9 | 2.9 | 1.2 |
| 400 | 4 | 4 | 6.1 | 1.7 | 1.6 | 1.1 |
| 400 | 4 | 37 | 7.6 | 2.0 | 2.8 | 1.1 |

The seams, corners and their order stay the same. 330 random boards and 40 larger ones came
out identical.

### Cleaning up the traces of a large board

For each corner and teardrop `ecad_optimize_traces` went through all tracks several times: for the copper
near it, for the next free track number and to sort the list. `_Guard` now keeps the bounds of all copper in
arrays and compares a change with them at once, and its checks leave out the airwires, which are not errors.
The teardrops are numbered by counting and sorted together at the end. Processor time without the KiCad
check that follows, middle of three alternating runs on a busy Linux laptop:

| Board | Before | After |
|---|---:|---:|
| 241 parts, 1,140 tracks | 3.1 s | 0.8 s |
| 485 parts, 2,332 tracks | 11.8 s | 1.9 s |
| 993 parts, 4,898 tracks | 52.8 s | 4.7 s |

1,000 generated boards (arcs, locked tracks, differential pairs, impedance targets, 978 with errors before the
start) gave the same tracks in the same order and the same report, also in a second pass.

### KiCad catalog

Three fresh processes per build ran `--kicad-catalog` in alternating
order. Windows used KiCad 10.0.8 with 22,922 symbols and 15,482
footprints. Linux under WSL2 used 10.0.9 with 22,948 symbols and
15,486 footprints. All six reports per OS matched on every result hash.
Numbers are median elapsed milliseconds. Each repeated text search has
nine samples. Each other row has three.

| Operation | Windows before | Windows after | Linux before | Linux after |
|---|---:|---:|---:|---:|
| First symbol search | 17,621 | 2,267 | 11,071 | 2,702 |
| Repeat symbol search | 946 | 55 | 590 | 29 |
| Resolve Device:R again after power:GND | 520 | 5 | 169 | 2 |
| Return every symbol | 1,396 | 780 | 1,231 | 547 |
| First footprint search | 13,183 | 2,141 | 10,643 | 825 |
| Repeat footprint search | 178 | 63 | 235 | 121 |
| Return every footprint | 456 | 366 | 945 | 283 |

The Linux full footprint scan was sensitive to machine load, ranging
from 445 to 1,073 ms before and 197 to 758 ms after. At the end of the
profile, median Windows private commit fell from 168.4 to 79.8 MiB.
Median Linux anonymous resident memory fell from 232.6 to 95.2 MiB.
The largest symbol response still has to be materialized. The sampled
peak during that call fell from 218 to 123 MiB on Windows and 246 to
106 MiB on Linux.

### Local communication

A worker fallback test streamed a 32 MiB line through an OS pipe in
4 KiB fragments followed by a short line and an empty line. On Windows
the median went from 7.52 s to 0.214 s. On Linux it went from 19.20 s to
0.412 s. This measures framing only, including the writer thread.
Previously the input string kept capacity for 34.7 MiB and 64 MiB
respectively. Both revised readers returned to their small inline buffer.

A separate end-to-end test launched an isolated daemon, echoed 4, 16
and 32 MiB strings and then arrays of 25,000 and 75,000 records, with
three repetitions per size interleaved with small requests. For the
6,513,900-byte array, Windows daemon CPU time fell from 1.63 s to
0.72 s, and sampled peak private commit from 356 to 99 MiB. Private
commit after the final small request fell from 110 to 29 MiB.
Linux daemon RSS at the end fell from 337 to 41 MiB. These figures
exclude the test client and child services.

### The MCP server in a long session

An agent's MCP server keeps running between calls, often for hours. Nothing large in it grew with the number of parts
or edits: it keeps the mesh, face list and face points of one document, and a close or the next document replaces
them. But its C heap kept most of the memory that the largest picture had needed once.

* `services/mcp/idle_memory.py` gives the heap of each thread the limits that the daemon uses (2 MB of free memory,
  blocks from 4 MB mapped on their own). It returns free pages after two quiet seconds, which takes 6 ms, and
  forgets the geometry after two quiet minutes. That also covers a document that the app or another client closed.
  Mapping blocks from 1 MB took 14.7 s of CPU time instead of 8.4 in the assembly session below.
* `_doc_mesh` drops the old mesh before it reads the next, and fills the result from views of the packet.
* `_edge_faces` compares sorted positions one coordinate at a time instead of making a sorted copy.

The limits and the free pages need glibc. Windows and macOS get the rest.

Anonymous, shared and swapped memory of the server in MB, with the engine in the daemon, one number per run. The assembly
has 600 components and is edited, measured and drawn in five rounds. The 36 parts are built, measured, drawn and closed in turn.

| | Before | After |
|---|---:|---:|
| Assembly: at the start | 115, 116, 115 | 119, 116, 116 |
| at the peak | 535, 564, 801 | 463, 512, 471 |
| 4 s after the last call | 408, 415, 669 | 202, 203, 204 |
| 4 s after closing | 171, 178, 250 | 140, 141, 142 |
| after closing and `malloc_trim(0)` | 138, 142, 232 | 140, 141, 142 |
| Assembly still open after 125 quiet seconds | 319 | 125 |
| 36 parts: 3 s after the last one closed | 201, 180 | 116, 115 |

With the assembly open, 69 MB of this is its mesh and 16 MB its face list.

The heap limits cost CPU time, because large arrays are mapped anew each time. Four pictures and descriptions at once of a
290-part assembly, after each of four edits, took 9.7 to 10.3 s with them and 8.1 to 10.0 s without (three runs each in
turn). They peaked at 336 to 348 MB instead of 436 to 478, and kept 153 to 159 MB instead of 169 to 268 once the free
pages were returned. Limits of 8 and 4 MB took about 0.6 s less than 2 and 4 MB and kept about 14 MB more.

Reading the mesh of a plate with 599 pins, 1.2 million vertices, takes 71 ms instead of
650, because the normals of each placed copy are no longer rotated and then dropped. Right after an edit it peaks at
106 MB instead of 222. Finding the faces at its edges peaks at 135 MB instead of 153. A question about an unchanged
document still takes 4 ms there, nearly all of it asking the daemon for the revision.

To read the faces that a mate names, the engine opens each part once more, unseen, and keeps it open for the next mate.
These copies now close with the other geometry after two quiet minutes, and the app's agent worker drops both when it
stops an idle agent runtime: 88 to 73 MB in the daemon for 12 plates with 36
holes each. Opening one again takes about 10 ms. They also stayed open until the server ended when another thread of the
server closed the assembly, because a close only let go of that thread's connection; it now closes them for all threads.

Revisions whose meshes are equal byte for byte share one handle, and that handle alone was the key of these caches. After
one hole was suppressed and its twin shown in one batch, pictures still credited the faces to the suppressed hole. The
key now includes the revision.

### Helper processes beside the app

The app keeps a daemon, several Python workers and the agent runtime next to it, and every agent
session adds an MCP server. Each worker has its own lane, because a call on one that runs an
hour-long turn would wait for it. Memory each process holds alone (anonymous pages and swap, MB; median of
two or three private runs on Linux, old and new in turns):

| Process | Before | After |
|---|---:|---:|
| Agent runtime for the model list and sign-in, with the process it starts, unused for a minute | 205 | 0 |
| Agent worker after it prepared its tools | 125 | 103 |
| General worker after the parts, PLM and reverse-engineering panels | 96 | 49 |
| MCP server after listing its tools, engine in the daemon | 139 | 101 |
| Daemon after nine parts were edited and closed | 100 | 67 |

- The service runtime ends after a minute without a call (`_SERVICE_IDLE_SECONDS`) and the next
  call starts it again, which adds about 1.2 s to that call. The app keeps showing the lists it has
  meanwhile. It reads the model list every five minutes while the composer is visible, so a longer
  limit would never end it. The idle runtime also used about 1.4% of a core for its command poll.
- `LazyTool` keeps a tool's argument model only once the tool is called. The list needs its schema.
- Panels look up tool functions in a `FunctionRegistry`. A private MCP server for that loaded the
  protocol library into a worker without clients. OpenCV loads with the first image that needs it.
- A restored parts index is read from its mapped snapshot file. On Windows an open file cannot be
  replaced, so each process still copies it into memory (12 MB).
- The MCP server preloads tcmalloc only when the engine runs inside it.
- The Linux daemon links tcmalloc, which `malloc_trim` does not reach. `core/hostd/tcmalloc_trim.cpp`
  sends those calls to tcmalloc.

A daemon that never opened a document holds 24 MB. Simulation jobs and isolated shape builds on
Linux start for one task and end with it; on Windows one shape worker waits for the next task.

### Contours of a large terrain

Joining the segments of a contour searched a growing list for every point of it, so the time rose
with the square of the contour's length. Every level also looked at every triangle; each triangle
is now listed once under the levels it reaches.

CPU seconds on a busy 12-thread Linux desktop, medians of three alternating runs (one for the last
row), random heights between 0 and 20 m:

| Points | Interval | Before | After |
|---:|---:|---:|---:|
| 2,000 | 1 m | 1.5 | 0.4 |
| 4,000 | 1 m | 5.8 | 0.8 |
| 8,000 | 1 m | 23.2 | 2.5 |
| 8,000 | 0.1 m | 232 | 26 |

The contours of 1,200 random surfaces are the same, including the order of the lines and of their
points. 529 of them have points exactly on a level, 247 have flat triangles on one, and 588 have
holes or missing triangles.

Every touch of a facet and a level was still kept in a list, and so was every point of every contour,
although `civil_surface_analyze` only reports how many there are unless `detail` is set. The facets are
now cut with arrays, 50,000 touches at a time, and only the joining walks from point to point. Without
`detail` nothing but the counts is kept. Saving the unchanged site in the document again after an
analysis that only reads took another 140 MB for 80,000 points; it is now left out. Memory of the call
above its start, interval 1 m:

| Surface | Peak before | Peak after | CPU before | CPU after |
|---|---:|---:|---:|---:|
| 20,000 points, random heights | 113 MB | 24 MB | 4.6 s | 0.6 s |
| 80,000 points, random heights | 486 MB | 83 MB | 41 s | 3.1 s |
| 80,000 points, smooth hills | 224 MB | 63 MB | 1.9 s | 0.9 s |

4,300 random surfaces gave the same contours to the last bit and in the same order, among them 1,733
with repeated points, 1,323 with holes, 1,168 with points exactly on a level and 700 with flat facets on one.
Daylight lines of graded pads use the same joining; 20,000 random sets of segments and 25 pads came out the same.

### Internal pipe flow

The built-in solver is a steady finite-volume solver on cut cells. It budgets
1,300 bytes per fluid cell and refuses a grid that does not fit the memory budget,
naming a voxel size that does. It also checks live memory while it iterates and
stops a small solve at a checkpoint when memory runs low.

These figures come from three Linux runs of `--pipe-flow` (Ryzen 5 7600X3D), one
solver thread, with other work running on the machine. Times are medians in
seconds; memory is the largest sampled increase in resident memory. The two
smaller cases follow in the same process and add nothing to it. All three
report hashes matched between runs.

| Case | Steps | Elapsed | CPU | MiB |
|---|---:|---:|---:|---:|
| Dense, stopped | 41 | 21.5 | 17.2 | 174 |
| Laminar | 81 | 1.2 | 0.9 | - |
| Turbulent | 188 | 3.5 | 3.0 | - |

All three are straight pipes, to which the solver adds no pipe, so the longer
outlet that laminar bends have since December 23, 2026 does not change them. A
laminar bend costs more than before: at Re 472 on 12 cells across it solves
66,000 cells in 189 steps. The dense case is stopped on purpose; such a run now
ends in the refusal `not_converged` and reports its steps, not a pressure drop.

Do not compare them with figures from before December 22, 2026: those describe
the lattice Boltzmann solver this one replaced, on another machine, and its
steps are not the same kind of step.

For verification, solve a straight pipe and a contraction and compare the
pressure profile, mass balance, step count and convergence status. A turbulent
bend or contraction is refused by this solver. The native `test_sim` tests also
cover thread counts, cancellation and low memory. Accuracy is measured by
`benchmarks/pipe_flow/verify_pipe_flow.py`.

### Water networks and fire flow

The available fire flow comes from about 35 solutions of the whole network. Each hydraulic
iteration computed the head loss of every pipe again for the step it had just accepted, and once
more at the start of the next iteration. It also worked out the constants of each pipe, and one
power twice, every time. The accepted step is now kept until a valve, pump or check valve changes
state, and the constants are computed once per solution.

CPU seconds for the available fire flow at the far corner of a square grid, on a busy 12-thread
Linux desktop, medians of alternating runs:

| Junctions | Before | After |
|---:|---:|---:|
| 400 | 3.9 | 2.0 |
| 900 | 13.4 | 6.3 |

The time still rises faster than the network, because larger grids need more iterations (10 per
solution for 400 junctions, 15 for 900) and more trial steps in each. All 1,800 replies for 600 random networks are the same to the last digit: one solution,
one given fire flow and one available fire flow each, with both head-loss formulas, pumps, valves,
tanks, check valves, pressure-driven demands and extended periods.

### Selecting faces for finite element analysis

Run the release `test_fea_prepare` executable with
`--test-case="selection: large block*" --duration=true`. Use
`--subcase="one side"`, `"three sides"`, `"corner"` or `"all sides"` to time
one case. The test creates a 26 mm cube with 105,456 linear tetrahedra,
checks node and facet counts and integrates the loaded area twice.
Doctest includes fixture construction in the reported time.

To isolate selection, these measurements timed `resolve_boundary_selection`
on the prepared mesh. Three pairs of fresh processes each ran two calls
per case, alternating the order of the builds. Values are median elapsed
milliseconds on one logical CPU. Linux used GCC 15.2 in WSL. The machine
also ran other work. These times exclude meshing and solving.

| Mesh | Selection | Windows before | Windows after | Linux before | Linux after |
|---|---|---:|---:|---:|---:|
| 105,456 tet4 | Corner | 578 | 4.3 | 340 | 6.8 |
| 105,456 tet4 | One side | 1,542 | 16.0 | 665 | 17.5 |
| 105,456 tet4 | Three sides | 1,879 | 42.8 | 551 | 26.5 |
| 105,456 tet4 | All sides | 1,113 | 121.7 | 538 | 140.2 |
| 39,304 hex8 | One side | 839 | 12.8 | 252 | 9.8 |
| 34,992 tet10 | One side | 535 | 23.8 | 172 | 19.1 |

For the single tet4 side, peak private commit on Windows fell from
43 to 30 MiB. This includes the mesh and runtime. With 360,000 nodes,
72 distinct whole-mesh picks and the same picks in reverse order, the
increase **after** releasing all 144 results fell from 88 to 34 MiB of
private commit on Windows and from 91 to 32 MiB of anonymous resident
memory on Linux. Forcing low memory for a separate 64-call run left
less than 1 MiB on either platform.

The search filters out impossible candidates before counting owners
by exact corner IDs. It still integrates the surviving facets in element
order. On each platform, 753 comparisons matched the original node IDs,
facet order, areas, weights, normals and errors. A separate comparison
against direct distance tests found 34 missed selections in 4,200 trials
before the grid fix and zero afterwards. A valid planar pick can now
include a node the old grid missed when the perpendicular tolerance
exceeded the sample radius. Check selections at the exact tolerance,
with a large coordinate offset and with the two tolerances set independently.

### Point-force lists

For at least 16 nonzero single-point forces in a load case,
`deposit_mechanical_load_list` searches the exterior mesh once at the largest
requested radius. Each point then selects from these candidates at its own
Euclidean tolerance. The candidate list expires with the load case. Small
lists and low-memory runs use individual searches. Pressure, normals, curved
faces, trims and compound selectors keep their own facet tests.

Run the release `test_fea_prepare` executable with
`--test-case="loads: 1000 independent*" --duration=true`. The fixture applies
1,000 forces to distinct nodes on a 40 × 24 × 20 mm block with 1 mm cells.
It checks every nodal force, a resultant of (−5, −3, −5000) N and a moment
about the origin of (−58440, 98900, −189) N·mm. Doctest includes fixture
construction. The other `loads:*` cases cover repeated nodes, zero loads,
interior nodes, quadratic edges, different tolerances and mixed pressure.

These Windows MSVC Release medians cover five pairs of fresh processes with
alternating build order. The timer surrounds `resolve_mechanical_load_case`
on a prepared mesh and excludes meshing and solving. Peak working set
includes the mesh, input loads and runtime. Other builds ran on the host.

| Elements | Point forces | Elapsed before (ms) | Elapsed after (ms) | Peak before (MiB) | Peak after (MiB) |
|---|---:|---:|---:|---:|---:|
| 115,200 tet4 | 1,000 | 6,995 | 83 | 19.4 | 19.5 |
| 11,520 tet10 | 825 | 2,600 | 55 | 17.5 | 17.6 |
| 19,200 hex8 | 1,000 | 4,555 | 77 | 18.2 | 18.3 |

The hex8 case uses the same block without splitting the cells. The tet10
case uses all 825 top nodes of a 16 × 12 × 10 mm block, including edge
midpoints. Both use the tet4 test's load sequence. The node lists, labels,
force arrays, resultants, moments and deposition notes matched the original
implementation in every run.

### Contact and topology optimization

The Windows `mesher_advanced` curved-bore test with the direct LDLT solver
took 294.16 s before and 95.81 s after. Both runs meshed 119,711 elements
and found 35 active pairs from 974 candidates at a 0.255365 mm interface
resolution. The revised solve converged in 11 iterations. The test keeps
the original 270 s time limit, accuracy checks and 3 GiB refusal case.
This measurement includes meshing. The contact factorization runs on
one thread.

The optimizer measurements below used the native physics evaluators in
MSVC release builds without SuiteSparse. Each case used a cube with one
millimeter cells and six tetrahedra per cell. Interior points moved by
up to 14% of a cell per axis using `std::mt19937` seeded with 412.
Structural tests clamped x = 0, used a 200 GPa solid with Poisson ratio 0.3
and applied two separate loads of (1250, 0, 0) and (0, 100, −500) N to
the opposite face. Thermal tests used a 25 °C sink, 10 W on the opposite
face and conductivity 200 W/(m·K). Each run started with solid material.
Subsequent evaluations used densities uniformly distributed over [0.25,
0.95] with seeds 14, 15 and, for four evaluations, 16.

Times are medians per evaluation in seconds, including gradients. Peak
process private commit in MiB includes setup. The largest structural
reference used the original solver with the new density filter to isolate
solver storage. The other references used the original filter. These are
short samples under varying machine load, so check both clocks.

| Case | Elements | Evaluations | Elapsed s before → after | CPU s before → after | Peak MiB before → after |
|---|---:|---:|---:|---:|---:|
| Structural | 10,368 | 4 | 2.77 → 0.27 | 1.63 → 0.27 | 113 → 68 |
| Structural | 20,250 | 3 | 8.53 → 0.99 | 5.20 → 0.81 | 199 → 142 |
| Structural | 34,992 | 3 | 31.49 → 3.88 | 20.42 → 2.03 | 282 → 259 |
| Thermal | 34,992 | 4 | 1.44 → 0.29 | 0.77 → 0.13 | 390 → 207 |
| Thermal | 63,888 | 3 | 5.57 → 0.54 | 2.16 → 0.36 | 661 → 385 |

Objectives and gradient components agreed within 10⁻¹¹ relative to each
reference array's largest absolute value. Both displacement fields in the
largest structural job and all thermal fields met the same bound. Four
smaller cases below the direct solver crossover were within 5% of their
original elapsed times over six alternating batches. Peak commit for these
cases fell by 29–45%.

### STEP files with many solids

While reading a STEP file, the kernel repairs each solid, one after another. That was more than
half of the reading, for imports and for the read-back that proves every export.
`step_solids_together` has the reader leave the repair out and then runs the same one, with the
same tolerances, on several solids at once. A file with anything but separate solids, or with
fewer than four of which none has a face with many holes, is still read the old way. After a
rebuild with eight or more new bodies, their validity checks also run at the same time
(`exact_geometry_stats`).

Best time in seconds on a 22-thread Windows laptop, three alternating rounds of four imports and
two of the exports:

| Operation | Before | After |
|---|---:|---:|
| Import 240 solids, 16 MB file | 4.79 | 3.98 |
| Import 30 placed parts, 1 MB file | 0.57 | 0.51 |
| Export an assembly of 240 components | 3.39 | 2.77 |

83 files with 646 bodies were stored with byte-identical geometry, names and measurements both
ways. More threads would not help much: the kernel counts references to one shared allocator in
every small list it makes, and the threads compete for that counter.

A STEP export of an assembly wrote the geometry of every component, also when one part is placed many times, and
then read all of it back to check it. A repeated solid is now written once, with a named placement for each
occurrence, as saved assemblies already did. For 240 components of 12 parts, on a computer busy with other tests:

| | Before | After |
| ---: | ---: | ---: |
| `export_part` to STEP | 6.2-10.9 s | 0.5-1.0 s |
| File size | 14.6 MB | 0.8 MB |
| Reading the file into Chudware | 10-12 s | 1.8-2.5 s |

The file reads back as the same 3,840 faces in the same places, with the same names, and simulations of repeated
parts give the same mesh, deflection and stress from either file.

### Saving and exporting parts with many holes

Three steps took the square of the number of holes in a face:

* **Writing STEP**, in every save, autosave and export: the kernel's `SplitCommonVertex` compares
  every two loops of a face. `choose_step_preparation` leaves it out when no two of them share a
  corner, where it does nothing. That was half of a save.
* **Checking the export.** `check_solids` uses `geom::brep_valid`, as a rebuild does. That was four
  fifths of an export.
* **Reading the export back.** `step_solids_together` now also takes a file with few solids when a
  face in it has more than 32 loops.

The kernel keeps the settings of its STEP writers in one controller for the whole process.
`isolate_step_writer` gives each writer its own, so nothing set for one file reaches another. Make
every STEP reader and writer, and write every file, under `lock_step_tables`. Each new reader or
writer resets a table that a thread writing a file looks things up in, and that crashed the engine.

Processor time in seconds for plates with n round holes, middle of three alternating runs on a
12-thread Linux laptop busy with other work:

| | 100 holes | 400 holes | 900 holes | 2,000 holes |
| ---: | ---: | ---: | ---: | ---: |
| Save or autosave, before | 0.07 | 0.41 | 1.37 | 5.3 |
| after | 0.06 | 0.24 | 0.59 | 1.4 |
| STEP export, before | 0.38 | 3.96 | 18.2 | 92.9 |
| after | 0.22 | 0.94 | 2.5 | 7.4 |
| STEP export of 4 different plates, before | 1.53 | 15.4 | 70.5 | |
| after | 0.89 | 3.9 | 10.2 | |

Apart from the time and the numbers in names the kernel makes up, the STEP files are the same to
the byte: 440 generated parts, half of them with loops that share a corner, 372 documents, and 16
real models.

### Memory while saving and opening a part

With hundreds of hole features, the build checkpoints (`cache.ckpt`) are most of a file: each one
repeats the tables of all features before it. The engine keeps those tables in blocks of 32 rows that
checkpoints share. The encoder now encodes a block once and lists it in every checkpoint that has it,
and does not join them: for a history of 257 features it holds a third of the bytes it writes.
`util/byte_pieces.h` has the run of pieces. `LargeMembers` takes such runs to the archive writer, which puts one piece after another
into the file. The display mesh goes there from the bytes the document already has.

`geometry.step` is joined only after the kernel's model of the file is gone. On opening, the mesh of a
part is read into the bytes the document keeps, and the shapes in the checkpoints are read where they
are, without three copies. The owner tables are no longer built as JSON first.

Peak of a daemon with tcmalloc, in MB (24 MB when it starts), middle of three to five runs. Most of what stays after a step is free
memory that the allocator keeps for a while; four seconds after an open both hold the same.

| | 400 hole features | 900 hole features | one pattern of 1,600 |
|---|---:|---:|---:|
| Save, before | 152 | 507 | 270 |
| after | 130 | 361 | 227 |
| Autosave after an edit, before | 212 | 724 | 353 |
| after | 185 | 547 | 309 |
| Open, before | 175 | 590 | 193 |
| after | 128 | 376 | 148 |

Saves take as long as before. An open of the plate with 900 features takes 1.6 s of processor time
instead of 2.0 s. What is left of a save of the patterned plate is mostly the kernel's model of
`geometry.step`. What is left of an open is mostly the bodies of all checkpoints, which the document keeps
for the next edit.

The files are the same to the byte, apart from times and the hashes of members that hold times: 150
generated parts with their edits and autosaves, 15 assemblies and 16 real models. Both engines opened,
edited and saved the files of the other with the same replies and meshes.

The display mesh (`cache.aicm`, 34 MB of the 39 MB file of the patterned plate) is stored
uncompressed, as the contract says. Deflate would make it 7.8 MB for 0.10 s a save and 0.04 s an
open.

#### The STEP snapshot

`geometry.step` was the peak of most saves. The kernel's model of it takes about 6 KB for each planar
face with three edges, and as much again was spent beside it:

- The kernel made a graph of the entities, which only `STEPControl_Writer::Write` needs.
- Its text writer keeps every line as an object of its own until the last one is done, three times the
  text. `write_step_model` writes 4,096 entities at a time. The bytes are the same.
- The table of every face and edge the writer has transferred lived until the end. The model now outlives
  the writer. OCCT's session empties its model when it goes, so it gets another one first.
- The reply for `cache.json` was there before the snapshot was made. It is now made after it. The B-rep
  cache stays in front: the STEP writer changes a flag of the curves that the cache stores.

The hash of every document, and its size for the archive, are now taken while `write_document_json` makes
the text, without keeping it. For 900 features that takes 1.6 ms instead of 2.7. An autosave no longer
copies the document of a part.

After a snapshot of more than 4 MB the engine returns free memory to the system. The model lay in small
pieces that the large blocks of the rest of the save do not fit in.

Peak of a new daemon with tcmalloc in MB (24 when it starts). The autosave comes right after the
import, the save six seconds later. The meshes are compared with the engine that already leaves the geometry
text out of replies (see "Working on a part with a large import"), the plates with the one before it:

| Document | Autosave | First save | Save of the same again |
| --- | ---: | ---: | ---: |
| curved mesh, 29,240 triangles | 861 → 543 | 752 → 483 | 452 → 418 |
| curved mesh, 19,320 triangles | 568 → 365 | 539 → 345 | 317 → 303 |
| plate, 1,600 holes in a pattern | 254 → 226 | 215 → 205 | 179 → 178 |
| plate, 400 hole features | 126 → 124 | 129 → 126 | 122 → 122 |

Saves take no longer. In two engines that saved in turns the new one was ahead by 0.3 ms of 10 for a
plate with one hole, 15 of 288 ms for 400 holes and 0.2 of 3.9 s for the smaller mesh.

A document that no file can hold was refused only after the save had built the rest, with a peak of 1,836 MB
for an imported mesh of 48,840 triangles. It is now refused first (`require_savable_size`), with the same message.
That mesh itself can be saved since [Saving a part with a large import](#saving-a-part-with-a-large-import).

400 random sets of bodies (mirrored, nested, reversed, open, invalid, empty) gave the same text as the
kernel's writer. So did the files of 250 random histories (edits, face colours, names with accents and
Japanese, assemblies of repeated, mirrored and nested parts) and of 16 imported parts, in which every other
entry was the same as well. To compare nested assemblies, give each run an empty `XDG_CACHE_HOME`: a
subassembly read from the assembly cache has solids of its own, so a part used inside and beside it is
written twice. After a reopen that can still go either way, from run to run of one engine.

Windows gets all of this except the return of free memory. Ruled out: writing one face at a time, which
would also save the 6 KB a face. The kernel numbers the entities from the root down, and the curves of an
edge name the surfaces of both its faces, so it takes a STEP writer of our own.

### 3D models of circuit boards

`ecad_to_3d` drills the board, writes it to STEP with a box for each component and imports that file.
In both steps the kernel took the square of the number of holes in the board:

* Reading, the repair of a face asks the list of replaced parts for the whole face once per wire.
  `RememberedReplacements` answers from memory until something is replaced. It is used for a solid
  with more than 32 wires in one face, in any STEP file.
* Writing, `SplitCommonVertex` compares every two loops of a face. `write_board_step` leaves it out
  when no two loops of the board share a corner (see the section above).

The import also measured every body exactly, for values the reply does not contain.

Middle time of three alternating runs on a 12-thread Linux laptop busy with other work, processor time
including the process that reads the file:

| Board | Before | After | Processor time before | After |
|---|---:|---:|---:|---:|
| 241 parts, 390 vias | 2.25 s | 1.95 s | 4.4 s | 3.9 s |
| 485 parts, 792 vias | 6.7 s | 4.8 s | 10.2 s | 8.1 s |
| 993 parts, 1,643 vias | 19.7 s | 14.0 s | 26.8 s | 19.5 s |
| 932 parts, 2,040 pad holes | 23.8 s | 16.1 s | 34.0 s | 24.2 s |
| 1,000 resistors, no holes | 6.7 s | 5.6 s | 7.9 s | 7.1 s |

239 generated boards (cutouts, slots, both sides, open and round outlines, no parts) gave the same
document, bodies, names, colours, mass properties and STEP geometry both ways. A component without a
reference gets a product name with a running number, which now starts again in each file. 390 pairs of
plates with crossing, touching and damaged loops read the same as with the kernel's own reader.

Most of the rest is the kernel's Boolean cut (a quarter), its STEP parser and its search for crossing
loops. The cut cannot be replaced by building the drilled board directly, because the order of its
faces and holes would change.

### Symmetry check

`eval_symmetry` intersected the body with its mirror image. Such a pair has many near-coincident
faces: on an imported part the Boolean ran for minutes inside one face pair, and on others it lost
most of the volume and still reported success. `geom/line_volumes` measures the same volume
without a Boolean. Along a line square to the plane, mirroring only flips the stretches inside the
body, so one grid of lines gives both the body and its image. The check uses it alone for bodies
with more than 150 faces when the verdict is clear (with the error of the mesh, below the
tolerance or above three times the tolerance), and to check the Boolean otherwise.

Cutting the body at the plane first and comparing one half with the image of the other saves only
20% and is no more reliable.

The lines of the whole grid were measured first and added up afterwards, for the body and again for its mirror image. On a
plate with 1,600 holes that was 1.5 GB. The grid is now walked a band of rows at a time, with about two million crossings
at once, and the image uses the crossings of the body. `check_symmetry` peaks 330 MB above its start instead of 1,487 MB
on that plate, and 137 MB instead of 739 MB with 400 holes, where it takes 1.2 s instead of 1.9 s. What is left is
the meshing of the flat faces. The sums are added in the same order, so the volumes are the same to the last bit. That was
compared on 432 random pairs of meshes and on 16 imported parts.

### Comparing two parts

`eval_compare` and `render_diff` split two bodies with Booleans. When the bodies nearly coincide the
kernel can lose most of the volume: of ten imported parts compared with themselves moved by 0.5 mm,
five matched 0% instead of 95 to 99%. Usually shared and missing volume then do not add up to the
body, but one result added up and was 14% off. `geom/line_volumes` measures the same volumes along
lines, in about 0.1 s for a part with 100 faces. Wrong volumes are replaced by those of the lines,
and bodies with more than 1000 faces together go straight to them: a pair that did not finish in
60 s takes 3 s.

Flat faces with many holes are meshed as for display, because the kernel's mesher takes quadratic time
on them: two plates with 900 holes each take 0.9 s instead of 19 s. The symmetry check uses the same
lines.

A picture of the difference needs the pieces, so `render_diff` still asks the kernel. The largest
imported part (663 faces) against itself moved by 0.01 mm took it 344 s, and then the volume was
wrong. Each of its two Booleans now stops after 60 s, as in the clash check. The reply then has the
volumes of the lines and a grey picture of the newer part. The limit is wall time: at 0.1 mm the
same part takes 41 s in all on a quiet computer, but on a very busy one it ran into the limit.
A comparison of two revisions asks for four pictures, and now stops at the first that fails.

The lines are measured a band at a time here too (see "Symmetry check"). Comparing two revisions of a plate with 400 holes
peaks 69 MB above its start instead of 688 MB.

### Rebuilding a part from its shape

`reverse_engineer` compares the rebuilt body with the source after every batch of features. The
comparison took most of the time, and the one that found an exact match took longest, because a
Boolean is slowest when all faces coincide. `geom/same_boundary` now recognizes two such bodies by
their faces: the flat and round surfaces must pair up, and the outlines on each must cancel
when one body's are followed backwards, however the faces are split. It answers only for planes,
cylinders, cones, spheres and tori bounded by lines, circles and ellipses; for everything else the
Boolean runs. The report also repeats the comparison of the last batch kept instead of making it again.

| Plate with | before | after | CPU before | CPU after |
|---|---:|---:|---:|---:|
| 60 holes | 1.6 s | 0.7 s | 2.0 s | 1.0 s |
| 120 holes | 3.1 s | 1.4 s | 3.9 s | 1.9 s |
| 240 holes | 8.2 s | 3.3 s | 8.7 s | 3.5 s |

Parts that cannot be rebuilt exactly gain only the last comparison.

### Overlaps of bodies that nearly coincide

`check_interference` called two copies of a part that lie 0.1 mm apart clear: the Common came back
empty, valid and without a warning. Of 75 such pairs made from 15 imported parts (moved by 0.01 to
0.5 mm or turned by 0.01 rad), 10 lost the whole overlap, one lost a part of it, and 15 did not
finish in 60 s. Adding up the volumes does not show it: the Cuts of the same pair keep the lost
material, so common and cut still make the whole body. Nor does a retry with a fuzzy tolerance or
with the operands swapped help.

`geom/common_check` takes up to six points just inside the faces of either body. One that lies in
both bodies must lie in the Common. Only when one does not is the pair measured along lines
(`geom/line_volumes`), and only a difference above three times their error replaces the result. In
263 pairs six points found all 23 Commons that had lost material; four points missed one. When one
body has more than four times as many faces as the other, only its points are tested, in the smaller
body: that finds the same 23 and keeps the cost for 64 screws in two plates at 1 to 6% of the CPU
time. A Common that holds too much is not found (one pair, 1.6% too large). On the 199 pairs whose
Common was right or nearly so the lines differ from it by 0.02% in the median, and by up to 13% where
the overlap is only about 2 mm^3.

### Disassembly check

`eval_removal_clearance` does not join the space that a part sweeps into one solid. That join took
most of the time and often failed on imported parts. Each piece of the sweep (the part, and the
prism of each face that looks along the move) is intersected with the other members by itself;
pieces whose box misses a member cost nothing. The pieces can overlap each other, so their
overlaps are only added to prove a member clear. `measure_overlap:false` skips the exact volume,
which `disassembly_check` does not use.

On Linux, 12 random assemblies (294 directions, equal verdicts) went from 15 to 3.8 s. Five
imported parts, each with one block beside it, took 1.2, 32, 7, 5 and 35 s, with 12 of 30
directions answered, and now take 4.5, 1.4, 1.0, 0.5 and 1.3 s with all 30 answered.

OCCT can return a prism that is inside out, or has no volume, and call it valid. Check that its
infinite point is outside and that points the face passes are inside. Check verdicts against rays
shot back along the move, with obstacles in every path: an obstacle on one side leaves most
directions trivially clear. Do not use the solid classifier as the reference for an invalid solid;
it can report points outside the bounding box as inside.

Meshes of both bodies now go first (`geom/swept_mesh`), and they answer most directions without a
Boolean. Each triangle carries a bound on how far the surface can be from it. A direction is clear
when every triangle, swept along the move, keeps more than both bounds away from the other body.
It is blocked when a ball that lies deep enough in the part passes through the other body. Anything
closer goes to the prisms as before. Faces whose prism fails are then decided by the same test on
meshes ten times finer, so most slanted rings and free-form faces get an answer too.

Moving 15 imported parts in 8 directions with 24 blocks around each (2,880 answers):

| | Before | After |
| --- | ---: | ---: |
| Not evaluated | 112 | 41 |
| CPU seconds | 644 | 182 |

No other verdict changed, and rays agree with all 71 new ones. The 41 are on one invalid solid whose
three tube faces have a wrong boundary. The mesh takes more of the surface for such a face, which
can prove a direction clear but never blocked. 12 random assemblies take 0.6 s instead of 5.8 s.

Two free-form bodies a few micrometres apart gain the least: they need the fine meshes and often
the prisms too, and can still end as `not_evaluated`. With `measure_overlap:false` the overlap of a
blocker is mostly that of the ball, far below the real one.

### Parts with many bodies

After a rebuild the display meshed the new bodies of a part one after another. For an imported file this was often
half of the wait or more. `MeshAhead` now meshes them on several threads while the build still goes through them in
order: it takes a mesh that is ready, waits for one that is being made, and meshes a body itself when no worker has
started it. So a body that hangs or crashes the mesher is still the one that gets the blame. Bodies that share a
face or an edge stay on one thread in their order, because the mesh is written to these. Bodies from the cache, and
those that share something with them, are left to the build's own thread: a build that was given up may still have
workers running when the next one starts from the same cache.

Seconds to import real STEP files on Linux with 12 threads, medians of three alternating runs, except for the last
file, which ran once each way:

| File | Meshing before | Meshing after | Import before | Import after |
| --- | ---: | ---: | ---: | ---: |
| 40 bodies, 17 MB | 2.34 | 1.18 | 4.79 | 3.15 |
| 36 bodies, 12 MB | 0.64 | 0.29 | 2.00 | 1.65 |
| 202 bodies, 8 MB | 0.39 | 0.10 | 1.28 | 0.99 |
| 30 bodies, 15 MB | 1.34 | 1.18 | 2.97 | 2.85 |
| 24 swept cables, 8 MB | 38.8 | 22.8 | 39.8 | 24.0 |

One large body limits what this can gain, as in the last two files. The meshes are the same to the last byte in
seven files and in 550 steps of 66 random documents, with splits, copies, undo, new colours and display qualities.
The exception is a face that uses up its 20 seconds (`kFaceMeshBudget`), like one of the cables: where it stops
depends on the computer's speed, and two runs of the old version differed there too. That limit now counts the
thread's own work instead of the time on the clock, so other work on the computer no longer costs a face triangles.

### IGES files with many solids

An IGES export read its whole file back twice: once in the writer and once more in
`doc_export_file`, whose check is stricter. The writer now hands over the bodies it read, and both
checks use them. Reading an IGES file sews its faces into shells, repairs them and turns the closed
ones into solids. Shells that have nothing in common are now repaired, turned into solids and
checked at the same time (`repaired_parts` and the IGES branch of `read_kernel_bodies`).

Best time in seconds on a 22-thread Windows laptop, three alternating rounds of three:

| Operation | Before | After |
|---|---:|---:|
| Export 240 solids, 14 MB file | 8.71 | 4.06 |
| Export 30 placed parts | 0.52 | 0.27 |
| Import 240 solids | 5.85 | 4.89 |

82 exports had the same files and replies both ways, and 83 imports stored byte-identical geometry.

### IGES and flat patterns of parts with many holes

An IGES export reads its file back, repairs the part and checks it twice. Developing the flat pattern
of a sheet metal part ends with the same check. Both asked `BRepCheck_Analyzer`, which compares every
two loops of a face, only for a yes or no. They now ask `geom::brep_valid`, which checks a face with
many holes in parts and leaves the last word on a "no" to the kernel. The repair now uses
`RememberedReplacements`, as for STEP.

Seconds elapsed on a 12-thread Linux laptop busy with other work:

| | 400 holes | 1,024 holes | 1,600 holes |
| --- | ---: | ---: | ---: |
| IGES export, before | 2.9 | 16.5 | 41 |
| after | 0.8 | 3.1 | 6.7 |
| `cam_sheet_metal`, before | 0.9 | 4.1 | 6.7 |
| after | 0.7 | 1.6 | 2.9 |

The peak of the export at 1,600 holes is 60 MB above the start instead of 98.

`geom::brep_valid` and the full check agreed on 9,700 shapes, 7,000 of them not valid: faces and loops
left out, doubled, reversed or moved, corners and edges shifted, and all of that after a round trip
through IGES. 429 IGES exports and imports of generated parts, real models and damaged files gave the
same files, bodies and errors as before.

The solid health check, the geometry analysis, the model integrity check, `refine` and the clearance for
taking a part out also ran the full check only for a yes or no, and now ask `geom::brep_valid`. Elapsed
seconds for a plate with 1,600 holes, and peak above the start in a daemon with tcmalloc:

| | before | after |
|---|---:|---:|
| `eval_solid_health` | 7.2 s, 39 MB | 1.5 s, 15 MB |
| `eval_geometry_analysis` | 5.6 s | 0.3 s |
| `eval_model_integrity` | 5.5 s | 0.2 s |

With 400 holes, `eval_removal_clearance` runs a third fewer instructions and `refine` an eighth fewer.
`eval_check` lists what is wrong, and keeps the full check for a body that is not valid. Shelling,
threads, splits, fillets, `heal`, imports, exports, interference and comparisons gained nothing or under
4% from the same change, so they keep the kernel's check.

### SAT files with many solids

Every SAT export is read back too, and the reader healed and checked the bodies one after another.
It now builds all bodies first and heals them at the same time (`Reader::heal_lump` in
`acis_read.cpp`), then puts them together in the order of the file. A file with wires, or whose
bodies share an edge or a vertex, is read in the old order, because healing changes edges in place.

Best time in seconds on a 22-thread Windows laptop, three alternating rounds of three:

| Operation | Before | After |
|---|---:|---:|
| Export 240 solids, 3 MB file | 3.32 | 2.34 |
| Export 30 placed parts | 0.21 | 0.11 |
| Import 240 solids | 4.86 | 3.74 |

82 exports and 82 imports gave the same results both ways, except for the time of day in the
file's header.

### Chats kept in their files

The app read every saved chat at start and kept it until it closed, with a second copy to notice changes,
the encoded form of each message and the bytes of the whole file: about five times the size of the files. A
chat whose file holds exactly what the app would write now stays in that file. The Sessions list needs its
title, its number of messages and its time; opening the chat reads the rest, and a chat that is left again
unchanged is dropped again. A small list in `<data>/cache/chat_sessions.json` names such files with their
size and time, so that a start reads only files that changed since. Without it, or after an update, the
start reads every file once. A chat changed in this run stays in memory, because the file does not hold
everything that is on screen, such as opened rows. The code is in `host/src/ui/copilot/saved_sessions.h`
and `conversations.cpp`; `CHUDWARE_SHOT=chatstore` checks it.

Measured with 220 chats of 50 MB, nothing open, the engine in the app's process and OpenGL in software,
where an app without chats takes 246 to 260 MB:

| | Before | Now |
|---|---|---|
| Memory once the chats were saved | 504-507 MB | 246 MB |
| Reading the chats at start, on a busy computer | 0.5-1.6 s | 0.02-0.07 s |
| Opening another chat, median | 6-15 ms | 1.1-1.2 ms |
| Opening another chat, longest | 94-123 ms | 70-112 ms |

The first start after an update reads every file as before. Files that an older version wrote in another form
are written again once, and those chats stay in memory in that run.

glibc keeps freed memory in the process. Two seconds after a tab was closed or a chat dropped, and when
nobody is using the app, the app hands it back to the system (`host/src/core/heap_trim.h`). That takes 20 to
85 ms once. Windows has no such call, so nothing changes there. Memory of the process after everything was
closed, two runs each, with the engine in the app's process, glibc for both and OpenGL in software:

| Opened and closed | Before | Now |
|---|---:|---:|
| Plate, 1,000 faces | 700-721 MB | 419-456 MB |
| Plate, 3,000 faces | 879-1,018 MB | 362-629 MB |
| Assembly, 300 members | 611-640 MB | 425-443 MB |
| Board, 8,000 tracks | 330-344 MB | 253-254 MB |

A release gains less than this table: its engine is a process of its own, which returns its memory itself
(`core/hostd/tcmalloc_trim.cpp`). The app uses glibc in a release, so its own meshes, buffers and chats go back
this way.

Highlights and picking drew from two equal copies of the model on the graphics card. They now share one,
which saves 52 MB of graphics memory for the plate with 3,000 faces. A running motion study still has its own.

Picking and the 3D view also had a copy each of the same vertices, triangles and edges. Picking now draws from the
buffers of the 3D view when they hold exactly the same model, and adds only its numbers
(`render::ModelBuffers` in `host/src/render/buffer_batch.h`). A preview, a motion study or a result plot puts
other geometry on screen and then gets buffers of its own, so picking keeps the model. Memory of the app on the
graphics card in MB, of which about 170 are pictures and not the model (AMD, Mesa):

| Model | Before | Now |
|---|---:|---:|
| Plate, 1,600 holes | 243-245 | 217 |
| 300 members of one part | 257 | 223 |
| 1,000 members of one part | 446 | 338 |
| 1,000 different parts | 436-446 | 342 |

Integrated graphics take this from the computer's memory, and OpenGL in software from that of the app.

### Memory of the app with a large model open

The app keeps the mesh of every open tab, for sketch snapping, thumbnails, motion studies and a quick return to
the tab. With it, it kept the arrays that only the upload to the graphics card reads: the pick number of every
vertex and edge point, and the edges as a line list. They are half as large again as the mesh. They are freed after
the upload now (`releaseUploadArrays` in `host/src/render/aicm_loader.h`), and a return to the tab makes them
again, exactly the same. A part that an assembly shows once is moved to its place instead of copied, so its mesh
is no longer in memory twice while an assembly of different parts loads. Free memory left from loading goes back to
the system: each thread keeps at most 2 MB of its own, as in the engine, and the app trims the rest two seconds
after a model was shown, as it does after a tab closed.

A scan shown beside the part grew page by page and kept the spare room of its lists, and scans of up to 256 MB
stayed after the last document closed. Both go now.

Anonymous and shared memory of the app in MB, 48 to 52 at the start, without the web view, with the engine in its
own process and on a graphics card (AMD, Mesa):

| Model | Open, before | Open, now | Highest, before | Highest, now | After closing, before | After closing, now |
|---|---:|---:|---:|---:|---:|---:|
| Plate, 1,600 holes | 105-108 | 81-83 | 124-140 | 132 | 53-55 | 48 |
| 300 members of one part | 153 | 92 | 153 | 127 | 79-80 | 49 |
| 1,000 members of one part | 317-365 | 196 | 317-365 | 292 | 52-71 | 49 |
| 300 different parts | 147-150 | 92 | 147-177 | 138 | 68-89 | 49 |
| 1,000 different parts | 382-386 | 198 | 406-493 | 363 | 50-62 | 50 |
| Board in 3D, 500 parts | 95-106 | 76-84 | 105-115 | 88 | 65 | 51 |
| Scan of 1,000,000 triangles | 104 | 85 | 104 | 89 | 86 | 47 |

"Open" is two seconds after the model appeared. The highest value of an assembly of different parts contains the
engine's copy of the mesh, which the app reads in place. Reading a mesh takes as long as before. A return to a tab
makes the arrays again in 1 to 7 ms, of the 140 to 210 ms that it takes for the plate. The web view adds 13 MB to
each value while no page is open.

Windows gets the smaller meshes. Its heap returns large blocks by itself and has no such settings.

## CPU and memory limits

The automatic solver budget starts with the CPUs available to the process.
Windows and Linux account for CPU affinity. Linux also accounts for finite
cgroup v2 CPU quotas, including parent slices. The default uses 75% of that
capacity, rounded down with a minimum of one worker. `CHUDWARE_SIM_THREADS`
still sets an explicit count. The static, thermal and modal solvers cap
`CHUDWARE_FEA_THREADS` at eight or the available CPUs minus two, whichever
is smaller, with at least one thread.

Exact bounds, camera measurements and parallel assembly tessellation use the
shared pool. The pool creates threads as jobs arrive. It can use fewer workers when
the OS denies a thread request, including running on the caller if none can
start. A small FEA phase or circuit sweep limits its own parallelism. Check
that a later job can still use the previous pool budget. Other libraries
such as OCCT and BLAS may have their own worker threads.

The default low-memory warning threshold is the smaller of 2 GiB and
one quarter of host RAM. An explicit `CHUDWARE_HEADROOM_GB` sets the host
threshold to half the specified headroom with a 1 GiB minimum. On Linux,
live checks also compare each finite cgroup limit with anonymous and shared
memory use. The threshold there is capped at one quarter of the limit.
Reclaimable file cache alone does not trip the check. A pressure check
can evict a cache or stop an ongoing study at its next checkpoint.

* For direct LDLT contact with at least 1,024 free nodes, build the graph
  from nonzero 3 × 3 stiffness blocks at each step. The diagonal pivots
  remain scalar. Require positive finite pivots and a full-system relative
  residual at most 10⁻⁸. Unsupported layouts and failed checks return to
  Eigen's original solve and fallback path. The default solver is unchanged.
* For contact with the default solver, order the unknowns of the contact faces
  last (`SupernodalLLT::analyze` with `changing`). Only the stiffness between
  them differs from one step to the next, so `refactorize` keeps the rest and
  gives the full factorization bit for bit. The faces go last only where the
  extra fill pays within six steps and the memory check admits the updates it
  keeps. Measured on a busy 11-core computer, whole study: two blocks with
  friction and 95,643 unknowns 31 s before and 9 s after, a pin in a bracket
  with 24,900 unknowns 21 s and 13 s. A finer mesh at the same pin has too many
  unknowns on the faces and takes 27 s either way.
* In optimizer builds without CHOLMOD, use the existing supernodal solver
  from 2,048 free unknowns, with the original scalar implementation as
  fallback. Store only the lower column chunks of temporary updates. The
  dense kernel uses AVX2 and FMA only on supported CPUs and operating systems.
* Reduced operators store sorted row indices and per-element column offsets.
  Up to 255 entries in a column fit in byte offsets with one value reserved
  for constrained degrees of freedom. Wider patterns use full indices.
  The density filter sizes its sparse matrix before filling rows directly.

## What the caches retain

| Resource | Retention and invalidation |
|---|---|
| Modeling and selection | A solved document owns measurements. Changing the solve invalidates them. Material, density, requested filters, ambiguity and ownership are evaluated for the current request. The faces that measurements look up are kept for up to 65,536 faces in all, and the descriptions of up to 64 planes. |
| Undo | Each stack targets 256 MiB. Local edits can share the unchanged ends of an immutable JSON snapshot with one full copy. Older mechanical entries can spill to an ephemeral journal. The latest stays in RAM. Electronics keeps at least the most recent ten entries, subject to availability. |
| Assembly displays | The previous result pins the local meshes and identifies byte ranges for unchanged components. Changed chunks are encoded separately. A save still needs a contiguous archive entry. Idle loaded components, parsed documents and local meshes each use at most 128 MiB or 1/16 of the engine budget, whichever is smaller, by estimate. Trimming under pressure discards idle entries, and so does having no document open for two minutes. |
| Drawings | Projected views in up to 128 MiB, for the current state of each open source. The ones last used longest ago go first. An edit or the close of the source drops the older ones. An open drawing also keeps the lines of its views, packed, and the cut bodies of up to eight sections. |
| KiCad | Cached tables, symbol summaries and footprint lists have separate estimated budgets of 2, 32 and 16 MiB. A file stamp change invalidates a lookup. Active readers hold immutable entries. Symbol resolution loads the selected definition and its ancestors. |
| Local IPC | Readers scan only new bytes and release excess input capacity after consuming large frames. Ordinary buffers can keep 64 KiB. A partial line or queued replies can still require more space. The Windows worker pipe uses 64 KiB buffers. |
| Incremental builds | Adjacent checkpoints share unchanged blocks of up to 32 entries, individual entries and tool records. The ordered lists of bodies, statuses and tools share their unchanged blocks too. A face or edge owner table takes eight bytes a row, and there is one for each state of a body. Current writers emit one snapshot at a time. The reader decodes integer columns directly into arrays. For older files it locates the snapshot array first, then restores it once the referenced tables are available. |
| Meshes of earlier states | Large flat faces of bodies the document no longer shows keep their display mesh in 32 MiB, the last left first, and only its triangles in another 32 MiB. An undo makes the rest again exactly. With little memory left the next edit drops all of them. The volume of a body stays known for as long as the history holds the body. |
| Repeated part saves | The session retains sizes and SHA-256 fingerprints. A repeat save can read the previous STEP and B-rep from the current file while the live solve and file stamp still match. Reusing checkpoints also requires the document hash and compile cache stamp to match. Missing or changed members are generated again. Archive entries are released at the end of the save. |
| Serialized meshes | Immutable bytes are shared by the compile cache, live document and readers. Mutation detaches shared storage. A revision keeps its publication alive until released. Equal packets can share it after a full byte comparison in the same workspace. Document, field and diagnostic mappings share up to 256 slots and the smaller of 256 MiB and 1/8 of the engine budget. Further packets use files. |
| Linux file fallback | A repeated activation of the same live packet can reuse its private file after checking the root, ownership, permissions, size and contents. A missing or changed file needs a new publication. |
| Analysis overlays | Each document can keep one field mesh up to 16 MiB. Up to four recent overlays remain readable during asynchronous display. A byte limit of 64 MiB or 1/32 of the engine budget, whichever is smaller, trims older entries. The latest result stays available even if larger. Closing the document releases these publications. |
| Wall studies | Each study uses the solved geometry, body and requested spacing. The cache uses at most the smaller of 512 MiB and 1/16 of the engine memory budget, about 35 bodies of usual size. A body with exactly the same display mesh in a copy of the document shares the study. An oversized study can still run. |
| Face selections | Up to 64 lists of node IDs share the smaller of 32 MiB and 1/64 of the study budget. Lookup checks the mesh coordinates and face request. Low memory clears the lists on lookup. Active selections and temporary face ownership tables use additional memory. |
| Simulation meshes | The cache uses the STEP content and meshing options. Up to 16 entries share 1/8 of the study memory budget, or 512 MiB when the budget is unknown or the governor is disabled. Capacity includes spare point and connectivity storage. A larger mesh can be used without keeping it in the cache. |
| Static analysis | Up to eight prepared systems share 1/6 of the study budget, or 1 GiB when the budget is unknown or the governor is disabled. The mesh and factor caches trim on lookup and insertion and drop their entries under low memory. A running solve can finish using the entry it already holds. |
| Printability | Smooth groups and cylinder detection reuse position IDs for the current build orientation. For curved walls, each search patch can also store the center and smallest measured radius of its samples. Both the box and radius tests include borderline candidates. |
| Simulation overlays | Identical plots share a publication after byte comparison. At most 32 live shared mappings together use the smaller of 64 MiB and 1/32 of the engine budget. Further distinct results go to temporary files so earlier studies can still be displayed. |
| Camera measurements | Each worker reuses one depth buffer for the raster and visibility passes. The main pixel arrays use 16 bytes per pixel, or 17 when processing sections. Scene data, per-face arrays and the result are additional. |
| Preview worker | One document's mesh, face list and surface samples, in packed arrays where they are large. Closing the document clears them, and so do two minutes without a call in an MCP server. Rasterization processes bands of pixels and reduces them into the depth and face buffers as it goes. |
| Chats | A chat stays in its session file until it is opened or changed (see "Chats kept in their files"). The open chat, and any chat changed in this run, stay in memory until the app closes. |
| Viewport | The active document is outside the parked limits. Up to six parked graphics entries share a 256 MiB buffer budget. Inactive, reloadable tabs have a separate 256 MiB geometry budget. The picking arrays of any tab go once they are uploaded, and a return to the tab makes them again. Their mirror and path survive eviction. |
| Loading | The reader stops preloading when two parsed results are waiting, including pending uploads. Visible and synchronous loads can proceed, falling back to the caller if a worker cannot start. Thumbnails validate the packet and skip the picking buffers and simulation fields. The renderer borrows geometry only during upload. |

These are limits on the listed buffers. An open B-rep, undo history, driver
allocations, topology maps, in-flight work, buffers pinned by readers and tabs
without a valid reload path can add to the process total. A study can be
displayed again after an undo. Its publication metadata and temporary files
can live until explicit release or normal engine exit. Account separately for
free space on the temporary volume. A RAM-backed file system such as tmpfs
uses memory. A forced process exit can leave files behind.

## Correctness checks

* Open files saved by both builds. Check the number of restored checkpoints,
  cold and warm body counts, volume, face ownership and the display mesh. Edit
  both the last feature and one in the middle, then undo and redo. Verify the
  number of executed features as well as the result.
* Compare [profile_picks.py](../../tools/profile_picks.py) reports from the two
  libraries. Include stale selectors, transformed bodies and selection after an edit.
* Build [profile_viewport](../../tools/profile_viewport.cpp) with the native host.
  Use `--require-memoized` and save the `--hits` CSV for both ID formats. Test
  a real framebuffer resize, repeated hover, revision replacement and a full
  tab cache. Run with hardware GL and software Mesa when available.
  The Windows NVIDIA and Linux Mesa runs matched across 114,048 picks
  after normalizing line endings in the CSV.
* Check both numeric reports and mesh bytes for draft, curvature and thickness
  **in sequence**. OCCT can refine the triangulation used by a later operation.
  Wall sampling counts rejected trial subdivisions before building the final
  mesh. The search preserves equal-distance priority and region sums use the
  original vertex order.
* Include overlapping concave fillets under CPU contention. The merged
  result must be a valid closed solid containing the original body. Check
  the requested radius, added volume and surviving face references. Keep
  the time limit enabled.
* Exercise publication with shared memory available, exhausted and disabled by
  a private workspace root. Keep a mapped reader across replacement and release.
  On constrained Linux systems a successful file-size change alone does not
  reserve the pages for a subsequent shared-memory write.
* Run [the simulation phase test](../../services/mcp/test_prof_phases_bridge.py)
  with a meshing-enabled engine. It verifies that the second static solve reuses
  the mesh and the first-mode preview matches the explicit overlay RPC.
  Cycle through the same modes repeatedly, then through more than 32 distinct
  modes. Reopen every result, compare the bytes and count mappings and files.
* Run [the preview tests](../../services/mcp/test_render_resources.py) with the
  normal NumPy settings and again with `OPENBLAS_NUM_THREADS=1`. Check depth
  ties, section cuts, coincident edges and close-time cleanup. Compare the
  same cameras and remove `timing_ms` before comparing view reports.
