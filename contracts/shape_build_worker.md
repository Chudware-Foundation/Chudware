# Shape-build worker contract (v8)

This internal POSIX process boundary contains native fillet construction and its named
validation policy. It is not an agent tool, public RPC endpoint, interchange format,
security sandbox, second GUI, or persistent CAD engine. The document, transaction,
selected-edge and radius-correction contracts remain authoritative in
[feature parameters](feature_params.md) and [document operations](doc_ops.md).

## Ownership and runtime placement

- [`dress.cpp`](../core/geom/dress.cpp) owns fillet search, edge coverage, endpoint
  intent, probe construction and result classification.
- [`process_isolation.h`](../core/util/process_isolation.h) and
  [`process_isolation.cpp`](../core/util/process_isolation.cpp) own the local transport,
  executable discovery, descriptor lifetime, deadline, child termination and reaping.
- [`shape_build_worker.cpp`](../core/util/shape_build_worker.cpp) is the executable entry.
  It links the same [document solid validator](../core/doc/document.cpp) used by
  explicitly in-process document builds.
- `chudware-shape-build-worker` is required beside the actually loaded POSIX engine
  library, or beside a statically linked geometry/document executable. It comes from
  the same selected build tree. It is not discovered through `$PATH` or relative to
  an unrelated Python executable.
- Packaged Linux places the helper beside `usr/lib/libchudware.so`; macOS places it
  beside the engine in `Contents/Frameworks`. Containers and cells place both in
  `/opt/chudware/bin`. Windows retains its existing in-process geometry policy and
  does not require this POSIX executable.

## Invocation and input

The parent uses `posix_spawn`, never an OCCT callback executed after forking a
multithreaded host. Each probe gets a fresh executable and process group.

The private CLI is `--fillet-v1` followed by decimal encodings of the first and second
IEEE-754 binary64 bit patterns, flags, the absolute steady-clock deadline in nanoseconds,
and the owning parent PID. It is a same-build, same-machine protocol; it is not a
portable file format. Unknown arguments or flags fail unavailable.

| Field | Meaning |
|---|---|
| Flag 1 | A second radius is present. |
| Flag 2 | The authored variable endpoints were unequal; requires flag 1. |
| Flag 4 | Preserve operation-provenance recording. |
| Flag 8 | Apply the document-solid validation policy. |
| FD 3 | One source BinTools B-rep, then a native `uint64_t` edge count and ordered pairs of native `uint32_t` edge index and orientation. |
| FD 4 | Probe response, described below. |
| FD 5, Linux only | The held verified executable used to enter the worker; closed after exec. |

Edge indices are one-based `TopExp::MapShapes` indices of the deserialized source.
The ordered selections retain each original `TopAbs_Orientation`. Source encoding
is reused across the bounded search; it must not mutate authored source shapes or
replace the selected edges with an implicit or partial selection. The worker checks
parent identity, finite values, edge bounds and transport sizes before using them.
Only the reserved transport descriptors and standard streams survive the worker
descriptor-cleanup policy.

## Validation, response and failure

The basic policy retains kernel validation. The document-solid policy uses the same
closed-solid, BRepCheck, finite nonzero face-area and non-destructive per-solid
self-intersection checks as document compilation. An arbitrary host callback cannot
cross exec. Custom basic-policy callbacks are available only with an explicitly
in-process policy; strict isolation rejects them rather than silently ignoring them.

FD 4 contains a native `uint64_t` sidecar length, those diagnostic/provenance bytes,
and, on success, the BinTools result. Construction refusal can retain diagnostics
without a shape. The parent checks the file extent, declared length, decoding and
result consistency before admitting it. No partial transport is a usable result.

| Exit or condition | Parent classification |
|---|---|
| 0 with a valid complete payload | Success; the ordinary all-edge and radius-result checks still apply. |
| 101 with a valid diagnostic payload | Construction or geometry refusal, not success. |
| 103, missing helper, failed verification, malformed transport or spawn failure | Unavailable; never an inferred radius bound. |
| 104 or expired owning deadline | Timed out; terminal for the search. |
| Signal or unexpected exit | Crash; never an inferred radius bound. |

The existing limits remain at most 72 probes, a 30-second aggregate search and
at most five seconds for an isolated probe. The parent deadline covers exec,
construction, validation and result transfer, not just the kernel constructor.
Timeout kills the owned process group and reaps the direct child. Parent death
terminates the worker. Scheduling and caller-side serialization are not hard-real-time
guarantees. A prior legacy chamfer/fork timeout must never retire strict fillet
isolation, cause an in-process retry, or poison a later operation.

## Integrity and deployment

Each search opens the helper without following a symlink and keeps its descriptor
for all probes. Production authenticates that descriptor against the signed manifest
row of kind `worker`; there is no per-probe whole-payload rehash. Linux executes the
verified inode through `/proc/self/fd/5`. Other POSIX platforms retain the verified
canonical path while holding its descriptor, matching the native-loader policy;
this is not a claim of Linux-style inode-pinned execution on macOS. Developer builds
retain their explicit build-tree policy.

Missing, empty, nonexecutable or untrusted helpers must not silently enable an unsafe
fallback. Native bundles include the helper and its dynamic dependency closure
before signing and manifest generation. Updating mapped files atomically prevents
overwrite corruption, but does not migrate live daemon documents or holds: see
[hostd upgrades](../docs/reference/HOSTD.md). Do not deploy over sessions whose
continuity must be preserved.

## Search outcome clarification (v2, append-only)

An individual timeout remains terminal for the search and is never a radius
bound. If a previous probe already produced a fully validated all-edge result,
the parent returns that result with a conservative search resolution; otherwise
it returns the timeout. Aggregate budget exhaustion follows the same rule.
This does not change the v1 worker protocol or relax isolation and validation.

## Probe deadline and correction floor (v3, append-only)

Supersedes the five-second per-probe limit above. An isolated probe's owning
deadline is the search deadline: one probe may use all of the remaining 30-second
aggregate budget, because a sound build plus full-solid validation of a large
spline body can exceed five seconds, and a fixed per-probe cap made the same
feature fail or succeed with machine load. A probe stopped by the search deadline
is reported as budget exhaustion, naming the failure observed at the requested
radius, not as a kernel build timeout. The 72-probe limit, the terminal handling
of timeouts and the worker protocol are unchanged.

A downward correction of a constant radius never goes below min(0.05 mm, 0.1% of the
body's thinnest extent, a tenth of the request), or the edge-tolerance floor if larger. When only a
smaller candidate validates, the fillet fails with the failure at the requested
radius instead of returning that candidate.

## Run-off mode (v4, append-only)

Flags 16 and 32 together carry a run-off mode (`(flags >> 4) & 3`): 0 none, 1 ring, 2 cap,
3 separate (see [feature parameters](feature_params.md), Fillet run-off). The worker
recomputes the run-off plan from the deserialized source and selected edges, builds the
extended or separately blended body and cuts it back, all inside the isolated process, and
returns the trimmed result or a diagnostic like any other probe. Run-off applies to constant
radii without contact joins; a worker given a mode it cannot honour returns a construction
refusal, never an unmodified body. [`fillet_runoff.cpp`](../core/geom/fillet_runoff.cpp) owns
the analysis, extension and trim; `dress.cpp` owns the ladder (unchanged request, then ring,
cap and separate, then the radius search).

## Swept-blend mode (v5, append-only)

Flags 64 and 128 together carry a swept-blend scope (`(flags >> 6) & 3`): 0 none, 1 the
prismatic selected edges that share no vertex with another selected edge, 2 every prismatic
selected edge (see [feature parameters](feature_params.md), Swept blends). The worker
recomputes the scope from the deserialized source and selected edges, sweeps those edges and
blends the rest with the kernel builder inside the isolated process, and returns the result or
a diagnostic like any other probe. A swept scope combined with a run-off mode, a second radius
or a contact join is refused. Flags above 255 fail unavailable.
[`blend_sweep.cpp`](../core/geom/blend_sweep.cpp) owns the construction; `dress.cpp` owns the
ladder (unchanged request, run-off, swept blends, then the radius search).

## Windows transport and self-intersection checks (v6, append-only)

Supersedes "Windows retains its existing in-process geometry policy" above and the flag limit of
v5.

**Windows.** `chudware-shape-build-worker.exe` sits beside the loaded `libchudware.dll` and runs
the same protocol. The request is the worker's standard input and the answer its standard output,
both delete-on-close temporary files; anything the kernel prints goes to standard error instead.
The parent opens the helper once per search, denying writes and deletion while it holds it, and
authenticates that handle against the signed manifest row of kind `worker`. Each worker starts
suspended, inherits only its three standard handles, and joins a kill-on-close job before it runs,
so a deadline or the parent's death ends it and everything it started. An exit code above 255 is a
crash; a helper the loader refuses is unavailable. Where no helper sits beside the engine (a
partial developer build), Windows builds in process as before; release packaging requires the
helper, and a helper that is present but fails authentication is unavailable, never bypassed.

**Self-intersection checks.** Flag 256, alone, asks for the document self-intersection check of
the request's shape instead of a fillet. The selected-edge list is empty. The worker answers with
exit 101 and the encoded `geom::SelfCheckResult` as its sidecar: clear, interfering (with every
interfering pair), incomplete at the deadline, or failed. Flags above 511 fail unavailable. Bodies
with a collapsed-edge B-spline patch are checked there; others are checked in process.

OCCT's surface intersector can grind on one pair of faces depending only on the direction a
patch's parameters run. The check therefore races the body as built against a copy whose patches
run the other way where a timed trial of each pair says that helps, and takes the first answer;
both are the same point set. The threads of the loser cannot be cancelled, so the worker ends
without waiting for them. [`self_check.h`](../core/geom/self_check.h) owns the check.

## Reading geometry from other computers (v7, append-only)

Supersedes "security sandbox" in the list of what this boundary is not, for the command below
only. A fillet or self-intersection job works on the engine's own geometry and keeps the rights
described above.

**What goes through it.** The kernel's readers are given to the worker, never run in the engine,
for data this computer did not write:

- `cache.brep` and `cache.ckpt` of a `.step+` file whose `cache.provenance` is not signed with
  the local key ([.step+ §19](stepplus.md));
- `embedded_brep` geometry in a document, unless this computer wrote it
  ([.step+ §47](stepplus.md));
- imported `.step`, `.iges` and `.brep` files.

Files and geometry signed here are read in the engine as before and start no worker. So are the
engine's own exports when it re-reads them to check them.
[`foreign_shapes.h`](../core/doc/foreign_shapes.h) decides which is which.

**Command.** `--decode-v1 <format> <partial> 0 <deadline> <parent pid>`. Formats: 1 a
`cache.brep` blob, 2 a little-endian uint64 count and the shape table of a `cache.ckpt`, 3 BREP
text, 4 STEP, 5 IGES. `partial` 1 reports untranslated STEP/IGES roots as warnings instead of
refusing the file. The request is the data itself, or the imported file opened for reading.
Unknown formats and flags fail unavailable.

**Answer.** A uint64 length and UTF-8 JSON notes (`names`, `warnings`, or on refusal `message`
and `details`), then with exit 0 a uint64 count and one `BinTools` table that the worker wrote
from the shapes in its memory. Before writing it the worker checks every vertex, edge and face:
mesh indices inside their mesh, finite positions, no missing curve or surface. The engine reads
only this table. Sharing between shapes, orientations, meshes and normals are preserved.

**Outcomes.** Exit 101 is a refusal with a reason. A crash, or an answer that cannot be read, means
the data is damaged. The deadline is 60 s plus 3 s per
MB, for STEP and IGES 120 s plus 30 s per MB. A
missing or altered worker, or one that cannot start, is unavailable: the reason names the helper
and says how to repair the installation, and a refused import has `details.helper`
`missing_or_changed` when the worker is missing or altered. None of them falls back to reading in the engine: a
cache becomes a miss (`decode_error`, with the reason in `detail`) and the part is rebuilt from
its features, an import fails with `import_failed` and the reason in words.

**Rights.** The worker drops rights before it reads the first byte:

| | Windows | Linux |
|---|---|---|
| Identity | restricted token without privileges, low integrity, then untrusted | `no_new_privs` |
| Files | cannot write any file of the user; can still open files the user can read | read only |
| Programs | the job allows this one process | no `fork` or `exec` (seccomp) |
| Network | not restricted | no sockets (seccomp) |
| Memory | three quarters of the installed memory | the same |
| Environment | only the variables a program needs to start | the same |

macOS applies the memory limit only. The system-call filter covers x86-64 and arm64.

**What remains trusted.** The engine still reads the worker's answer with the kernel's own
reader. The check above and the limits narrow what a worker that was taken over could do; they do
not make that answer harmless by proof.

## A worker started ahead of its job (v8, append-only)

Starting the helper takes about 60 ms on Windows, more than a small fillet does. So there each
fillet or self-intersection job has the next worker started in the background, before its job is
known. At most one waits. It is still a fresh process that does one job and ends; decode jobs
never use it, and other platforms start every worker with its job as before.

**Command.** `--wait-v1`, with an anonymous pipe as standard input. The parent authenticates and
starts it as in v6: from the verified, locked file, in its kill-on-close job, with three inherited
handles. It loads its libraries and reads.

**Job message.** 256 bytes, padded with zeros: the values of two handles the parent duplicated
into the worker (request, answer), then the arguments of the v1 command line, separated by single
spaces. From there on it is the v1 job, with the same checks, deadline, answer and exit codes.

**When it is used.** Only when it was started from the same path and with the environment the
parent has now. Otherwise it is ended and a new worker is started for the job.

**When it ends without a job.** After one minute, when its pipe closes, or with its parent. Exit
105 says it took no job, and the parent then starts a new worker for it. Any other end after the
message was written is classified as in the tables above, never retried.

**Joining the job.** Supersedes "starts suspended" and "joins a kill-on-close job before it runs"
in v6, for every Windows worker. The worker is created inside its job, in one step. A worker that
was created first and assigned to its job afterwards stayed behind, suspended, when the parent
ended in between.
