# Contract: `.step+` container — v1

> Chudware's native file. A ZIP that travels like a STEP file: any other CAD opens the embedded
> `geometry.step`; Chudware gets the full parametric document, studies, and AI memory back.

## 1. ZIP layout

| entry | required | contents |
|---|---|---|
| `thumbnail.png` | yes | 256×256 offscreen render; **STORED (uncompressed), first entry** so shell previewers can read it cheaply |
| `meta.json` | yes | `{"container": "aicad.step+/1", "app_version": "…", "kind": "part"\|"assembly", "created": iso8601, "modified": iso8601, "units": {"system": …}, "name": …}` |
| `document.json` | yes | the full `aicad.part/1` or `aicad.asm/1` document (doc_schema.md) |
| `parts/<uuid>.json` | asm only | embedded component part documents referenced via `source.embedded` |
| `geometry.step` | yes* | AP214 snapshot of the **last successful rebuild** (all bodies). *Omitted only if the document has never rebuilt successfully |
| `studies/<id>.json` | no | simulation study definitions (material, fixtures, loads, mesh density, type) |
| `studies/<id>/results.npz` | no | cached results; **cap 20 MB per study** — larger results are dropped on save with a note (re-run to regenerate) |
| `studies/<id>/overlay.aicm` | no | result overlay chunks for instant display on reopen |
| `ai/memory.json` | no | `{"design_intent": str, "decisions": [{"when": iso8601, "what": str, "why": str}], "conversation_digests": [str], "named_dims": {label: "f5.params.depth"}}` — written by the M9 memory role, read by intake on follow-up sessions |

## 2. Load order (normative)

1. Read `meta.json`; reject unknown major container version.
2. Parse `document.json` → full rebuild.
3. If the rebuild fails (e.g. version skew, kernel change): offer the user `geometry.step` as a
   frozen `import` feature instead, preserving the broken document JSON untouched on disk.
4. `studies/*` load lazily when the Simulation tab opens; cached overlays display immediately
   with a "cached — re-run to refresh" tag.

## 3. Rules

- Writers MUST preserve unknown ZIP entries on resave (forward compatibility).
- `document.json` numbers are canonical units (mm/deg/g) like everywhere else.
- Extension is literally `.step+`. Save As also offers plain `.step` (geometry only) with a
  one-time "parametrics are not included in plain STEP" notice.
- Atomic save: write through an exclusively created file in a new owner-private
  staging directory, then publish that open file over the destination; no fixed
  `<name>.tmp` path is opened. Archive members are matched case-sensitively.

## 4. Persisted-geometry cache entries (additive, 2026-07-12)

Optional, display/build-acceleration only; `document.json` stays the sole source of truth.
All are written by `doc_save` ONLY after a fully-ok rebuild and are erased first on every
save, so combined with atomic save a crash mid-rebuild can never persist a half-built cache.
Readers validate `cache.json`'s `engine` (engine+cache-schema key) + `doc_hash` (FNV-1a of
canonical `document.json`, volatile `id` stripped) + `solved: true` and treat ANY mismatch
or parse error as a cache miss (full rebuild). Writers that don't understand these entries
just preserve them (rule §3.1) or drop them — both are safe.
The native engine key includes a geometry/topology semantic epoch as well as the
OCCT version. Changes to compiled geometry or selectable topology must invalidate
that epoch even when the source document and OCCT version are unchanged. An older
epoch is a cache miss, never a reason to relax native selector resolution.

| entry | doc kind | contents |
|---|---|---|
| `cache.json` | part + asm | header `{engine, doc_hash, solved: true, response}`; for assemblies also `components`: fingerprints `[{path, size, mtime}]` of every non-suppressed component's resolved source file — reopen replays the cache only if ALL still match |
| `cache.aicm` | part + asm | the saved tessellation (AICM blob), STORED uncompressed |
| `cache.brep` | part | compiled bodies as `"AICBREP1"` magic · u64 count · per-body u64 length + BinTools stream (**no triangulation** — BinTools-restored triangulation triggers runaway BRepMesh refinement on NURBS faces, OCCT 7.9); lets an assembly load this part as a component without re-running `compile_document` |

Optional `.step+` mesh caches are admitted only after source and unknown entries.
STORED `cache.aicm` blobs may use the remaining 256 MiB aggregate archive budget;
compressed mesh caches retain the 64 MiB per-entry and compression-ratio caps.
A cache that does not fit is skipped before allocation/decompression, and writers
omit mesh caches that exceed the budget left by all other payloads. Entry-count,
per-entry, aggregate-expansion and compression-ratio limits remain unchanged for
source documents and unknown entries; caches cannot crowd out that data.

## 5. Nonbinding recovery snapshots (2026-09-12)

Native `doc_save(..., preserve_path=true)` produces the same container format
from cached scratch without rebinding or clearing the live document. Relative
component paths in that snapshot resolve against the live document's original
directory, not the recovery directory. Unknown entries remain preserved;
discarded geometry/cache entries are regenerated under the existing rules.
This does not embed external component files or make an assembly portable by
itself. Ordinary saved relative-source bundles still require those files to
travel with the containing assembly. See `doc_ops.md` §24.

## 6. Selected-face display-cache epoch (2026-09-12)

The native geometry/display semantic key is now `chudware-geomcache/3` plus
the OCCT version. Epoch 3 invalidates caches produced before selected-face
finishes and shared cylindrical bore/boss fingerprints were supported.
An older writer may preserve unknown authored appearance fields while
retaining an unpainted display cache; matching document content alone is
therefore insufficient. Reopen must treat the older epoch as a cache miss,
then compile the authoritative source appearance without requiring a later
user edit or lazy rebuild to correct the initial display.

## 7. Exact-fingerprint display-cache epoch (2026-09-12)

The current semantic key is `chudware-geomcache/4` plus the OCCT version.
Epoch 4 extends §6: exact selected-face fingerprints can independently paint
faces that share a coarse short SID. Older display caches must not hide this
authored distinction. Invalidated caches rebuild from the native source;
neither an ordinal guess nor a rewritten old engine identity is permitted.

## 8. Owner-attribution cache epoch (2026-09-27)

The current semantic key is `chudware-geomcache/6` plus the OCCT version.
Epoch 6 re-attributes `owner_map` faces/edges through operation history (a
dress-up or boolean feature owns only the faces it generates); cached display
responses from epoch 5 carry the old owner map and are a cache miss.

## 9. Build checkpoints, warm open and cache diagnostics (2026-10-05)

Additive to §4; the engine key stays `chudware-geomcache/6` (no stored format of an
existing entry changed). Files without the new entry still open warm from `cache.brep`.

| entry | doc kind | contents |
|---|---|---|
| `cache.ckpt` | part | the incremental-rebuild checkpoints: `"AICCKPT1"` magic · one CBOR document `{format:1, engine, doc_hash, quality, chain:[u64], snaps:[…], full, results, statuses, owners, tool_recs, blobs, strings, nshapes, brep}`. `chain` is the compile-input hash chain (h0 = env + active configuration + display tier + compile mode; h[i+1] = h[i] folded with feature i's JSON). Each snap is the compiler's complete loop-carried state after feature i. Every shape of every snap and of `full` lives in ONE BinTools shape set (`brep`, format VERSION_3, **no triangulation**), so TShape/geometry/location sharing — and with it TopExp ordinals and owner attribution — round-trips exactly. `full` is the identical-inputs result (statuses, bodies, owner map, datums, tool records, side channels) plus `aicm_size`/`aicm_hash` (FNV-1a) of the `cache.aicm` it was built with. STORED uncompressed |

Writing (`doc_save`, parts only):

- Written on every save, including a partially failed rebuild: only checkpoints after an
  unbroken run of successful features are kept (the failed feature is re-attempted on
  reopen, never replayed from a recorded failure); `full` only when every feature succeeded.
  `cache.json`/`cache.aicm`/`cache.brep`/`geometry.step` keep the fully-ok gate of §4.
- `cache.aicm` then `cache.ckpt` are admitted into the archive budget left by every other
  entry (the reader's same remainder). An over-budget `cache.ckpt` drops its OLDEST half of
  checkpoints repeatedly (the deepest serve the tail edit), then `full`, until it fits; an
  over-budget `cache.aicm` is omitted and `cache.json` records `"aicm": "budget"`.
- A geometry cache above the 64 MiB compressed per-entry cap is written STORED.
- `doc_save(..., cache)` (additive, 2026-12-19): `"full"` (default) as above; `"result"`
  writes no `cache.ckpt` (`checkpoints.reason: "cache_policy"`); `"none"` also writes no
  `cache.aicm` (`skipped_reason: "cache_policy"`). The choice stays with the session for its
  later saves and build-state write-backs until another is given. `geometry.step` is unchanged.

Reading (`doc_open`, parts):

- The display cache (`cache.json` + `cache.aicm`) is validated in this order: present →
  parses → `engine` → `doc_hash` → `solved` → `display_quality` → mesh present.
- `cache.ckpt` is validated independently: `engine` must match; then each checkpoint is
  content-addressed — only the prefix whose stored `chain` equals the chain recomputed
  from the opened `document.json` (at the saved tier) is restored, re-keyed to the
  session's display tier. `full` is restored only for an identical chain + appearances at
  the same tier and a byte-identical `cache.aicm`. So checkpoints also serve a document
  edited outside Chudware (matching prefix) or opened at another display tier (re-mesh only).
- On a display hit the session's compile is hydrated (from `full`, else from `cache.brep` +
  the saved response + `cache.aicm` body names, flagged partial so tool-record/weldment/
  flat-pattern readers compile once): the open and the first activate/pick/measure/save
  execute no feature, and the first edit executes only the features after the deepest
  restored checkpoint. On a display miss with usable checkpoints the open compiles from
  them (re-mesh only when the whole chain matched). A tier mismatch without checkpoints
  re-meshes the saved `cache.brep` bodies instead of recompiling.
- A geometry cache entry beyond the reader limits (per-entry, aggregate, compression
  ratio) or that fails to extract is skipped and reported; it never fails the open.

Result fields (additive):

- `doc_open` → `cache_hit` (bool, display served from the cache), `warm` (bool: the session
  holds the current compile and no feature executed during the open; assemblies: false on a
  hit, whose `asm_result` is rebuilt lazily), `cache_miss_reason` (only when `cache_hit` is
  false) in `absent | engine_key | doc_hash | unsolved | display_quality | budget |
  decode_error`, plus `components_changed` for assemblies, and `cache` diagnostics:
  parts `{entries:{<name>: present|absent|skipped:<limit>}, checkpoints:{restored,
  checkpoints, matched_features, features, full_result, full_result_reason?, reason?},
  hydrated_from?: cache.ckpt|cache.brep, hydrate_error?, features_executed}`; assemblies
  `{skipped?:{<name>: <limit>}}`. `budget` covers both a reader-limit skip and a writer omission.
- `doc_save` → `cache: {written (cache.json written), entries:[names written],
  skipped_reason? (feature_failed|empty_mesh|budget|not_converged|component_failed|error),
  failed_features?, failed_components?, error?, dropped?:[{entry, reason, …}],
  checkpoints:{written, bytes, checkpoints_total, checkpoints_written, checkpoints_dropped,
  full_result, omitted_after_failure?, reason? (feature_failed|partial_build|budget|
  no_features|too_many_features|not_built_this_session|no_checkpoints|inc_rebuild_disabled)}}`.

`CHUDWARE_INC_REBUILD=0` disables writing and restoring `cache.ckpt` with the rest of the
incremental-rebuild cache. Relocation (`native_file_operations`) invalidates `cache.ckpt`
with the other geometry caches.

## 10. Planar outward-normal cache epoch (2026-10-09)

The current semantic key is `chudware-geomcache/8` plus the OCCT version. Epoch 8 takes
every planar outward normal from the frame-handedness-aware helper
(`core/geom/face_normal.h`): a left-handed plane frame (revolve end/shoulder faces) used to
read inward, so holes, weld plates and text placed on such faces now build differently.
Older caches are a cache miss (`engine_key`) and rebuild from the native source.

## 11. Shell validation cache epoch (2026-10-09)

The current semantic key is `chudware-geomcache/9` plus the OCCT version. Epoch 9 makes the
shell feature accept an offset result only when it is BRepCheck-valid, watertight and moved
the volume the right way, trying every join/tolerance strategy before refusing, and resolves
each geometry-query element of a face-list slot (`shell.remove`, `draft.faces`, …) like the
bare query. Shells on freeform bodies and multi-face query lists now build differently.
Older caches are a cache miss (`engine_key`) and rebuild from the native source.

## 12. Geometric `near` cache epoch (2026-10-09)

The current semantic key is `chudware-geomcache/10` plus the OCCT version. Epoch 10 ranks a
geometry query's `near` point by its distance to each candidate's trimmed geometry (or its
centroid, whichever is smaller) instead of centroid distance alone (`contracts/selectors.md`
§"near: geometric distance"). A saved `near` query whose point lies on a large entity whose
centroid is far away (a flange rim) can now resolve to a different edge/face than epoch 9
did, so dress-ups referencing it build differently. Older caches are a cache miss
(`engine_key`) and rebuild from the native source.

## 13. Sectional shell cache epoch (2026-10-10)

The current semantic key is `chudware-geomcache/11` plus the OCCT version. Epoch 11 gives the
shell feature a fallback for inward shells the offset ladder refuses: a body whose opened
faces are parallel planar ends is hollowed by lofting its exact eroded cross-sections and
cutting that cavity (`core/geom/shell_sections.cpp`), validated to a wall within 2% of the
thickness. A rectangle-to-circle loft (BRepOffset_MixedConnectivity) used to fail the shell
feature and now builds. Older caches are a cache miss (`engine_key`) and rebuild from the
native source.

## 14. Strict profile region pick cache epoch (2026-10-10)

The current semantic key is `chudware-geomcache/12` plus the OCCT version. Epoch 12 applies
`contracts/selectors.md` §8: a profile region pick never moves silently to another region.
Before this epoch, a sketch edit that removed regions let a cut lose regions with `ok:true`.
A cache built that way shows the damaged geometry. Thus older caches are a cache miss
(`engine_key`). The part rebuilds from the native source, and a bad pick fails by name.

## 15. AutoCAD/ACIS import cache epoch (2026-10-11)

The current semantic key is `chudware-geomcache/13` plus the OCCT version. Epoch 13 imports the
ACIS 3DSOLID/BODY/REGION/SURFACE entities of DXF/DWG files (and `.sat`/`.sab`) as exact bodies,
and an embedded DXF/DWG/SAT import keeps one body per baked compound child (`embedded_bodies`), so
a drawing profile with construction wires stays one body. Older caches lack those solids and are a
cache miss (`engine_key`); the import rebuilds from its embedded geometry.

## 16. Joining fillet cache epoch (2026-10-12)

The current semantic key is `chudware-geomcache/15` plus the OCCT version. Epoch 15 fillets an
edge shared by two bodies by filling its concave corners and joining the bodies into one solid
(`contracts/doc_schema.md` §"Fillet on an edge shared by two bodies"). Before this epoch the
same feature failed as "too large". Older caches are a cache miss (`engine_key`).

## 17. Build-state write-back on rebuild (2026-10-12)

Additive; no stored format changes and the engine key is unchanged. A build is saved into the
file it was built from, not only by `doc_save`, so a stale cache (an engine epoch bump, a
`document.json` edited outside Chudware, a missing or unsolved cache) costs one rebuild, not one
per open:

- **`doc_open`** of a native `.step+` (not `detach_path`) that missed its cache writes the build
  it just produced back into that file: a part when the open executed features that succeeded
  (a display-tier re-mesh or a retry of the same failing features writes nothing); an
  assembly whenever its saved display missed. The response reports it in
  `cache.writeback = {written, reason?, entries, dropped?, checkpoints?, cache_skipped_reason?,
  components?}`; `components` lists `{id, build_state}` for every component the rebuild compiled.
- **Assembly component loads** of a self-contained part (no legacy file-backed import) whose
  `cache.json`/`cache.brep` did not serve compile it as a part session does and write the same
  full build state into the component file (`AsmComponentStatus.build_state`).
- Only the build-state members (`cache.json`, `cache.aicm`, `cache.brep`, `cache.ckpt`,
  `geometry.step`) are replaced. `document.json`, `meta.json`, `thumbnail.png`, drawings, studies
  and unknown entries are copied as their original compressed streams, byte for byte, so the
  vault (`services/plm/snapshot.is_derived_entry`), AI-VC (`authored_sha256`) and every other
  content comparison see an unchanged document. Budget and STORED rules are §4's.
- The write refuses, leaving the file untouched, unless the file still carries the size+mtime
  stamp taken before the read and its `document.json` still hashes to the built `doc_hash`
  (`file_changed`, `document_changed`); a save that lands while the copy is written wins.
  Unwritable files report `io_error: …`. A refusal never fails the open or the load.
- Assembly `components` fingerprint rows for native files now also carry `doc_hash`; a row
  whose size/mtime changed still matches when both rows carry the same `doc_hash`, so a
  component's build-state write-back does not invalidate the assemblies that use it.

## 18. Non-mutating unify cache epoch (2026-10-12)

The current semantic key is `chudware-geomcache/16` plus the OCCT version. Epoch 16 runs
UnifySameDomain on a topology copy of each boolean result. OCCT's unify edits the edges of the
faces it merges in place, and a NonDestructive boolean shares untouched TShapes with its
argument, which is a cached compile checkpoint. Before this epoch, a cut followed by an undo or
delete could restore a corrupted, BRepCheck-invalid prefix, and `doc_save` persisted that state
into `cache.ckpt`. A subtractive feature whose exact volume grows now fails by name
(`… produced a body LARGER than its target`). Older caches are a cache miss (`engine_key`) and
rebuild through §17's write-back.

## 19. Cache provenance and rooted native references (2026-10-13)

Derived build state carries `cache.provenance`, a JSON envelope with schema
`chudware-cache-provenance/1`, `manifest`, and lowercase hexadecimal `mac`.
The manifest is canonical compact JSON (lexicographically sorted object keys):
`{engine, doc_hash, members}`, where `doc_hash` is SHA-256 of the canonical authored
document (the existing noncryptographic cache-header identity remains unchanged), and
`members` maps every written `cache.json`, `cache.aicm`, `cache.brep`, and `cache.ckpt`
member to its SHA-256 digest. `mac` is HMAC-SHA256 over the canonical manifest.
Optional-member admission happens before signing; omitted members are not claimed.
Readers authenticate the whole signed manifest and independently verify the members
they admit and consume. Skipped or absent unrelated members do not invalidate admitted
checkpoints or component BREP state.
`cache.provenance` is derived state, replaced by build-state write-back and invalidated
on relocation, never copied as an authored attachment.

The 32-byte random signing key is `cache-provenance.key` in the cell's `--cell-state`
directory or the desktop's Chudware data directory. It is atomically published,
owner-private (`0600` on POSIX), and never read from a document or workspace. Cell
startup supplies trusted `CHUDWARE_CELL_STATE` and `CHUDWARE_NATIVE_ROOT` before loading
the engine; tenant workers do not receive the state key.

A matching MAC reports `cache_trust:"verified"` and retains warm open/activation:
zero features execute. An absent, foreign, or invalid MAC does **not** block opening
otherwise usable cached geometry: it reports `cache_trust:"unverified"` and
`cache_verification_pending:true`, displays and hydrates the saved state immediately,
and re-solves the feature history in a background scratch session with no restored
checkpoints or unverified component-cache reuse. Completion replaces derived geometry
without editing the feature history or revision, reports `cache_verification` with
`completed`, `mismatch`, and guarded `writeback`, warns `cache_mismatch` when the display
differs, and writes fresh authenticated state into the unchanged source file. Edits
arriving during verification are retained; verification restarts against their current
tree. Failed verification remains unverified and reports `cache_verification_failed`.
The asynchronous refresh sink publishes the replacement outside document locks.
Assembly component BREP loads follow the same trust policy; a containing session's
background rebuild bypasses unverified components and updates their persisted state.

With an allowed root configured (cell: `/work`), document-embedded component/import
references, pump-curve file references, and numerical system-export destinations must
be relative, contain neither NUL nor parent traversal, and resolve beneath that root
without traversing symlinks (including dangling links). Unsafe references are refused
before cached-state replay, sink access, or committing a native editing batch: rejected
insert/edit/paste operations leave the tree and revision unchanged. Inline pump CSV is
classified before filesystem access. SVG sheet IDs
and output-name components are always safe leaf identifiers, independently of root
configuration; traversal, absolute paths, separators and NUL are refused.
Import provenance is stored workspace-relative even when the native RPC has already
mapped its input to an absolute OS path; legacy file-backed imports resolve that
reference against the configured workspace root. Assembly component references resolve
against the containing document/project folder (or workspace root for unsaved cells).
Rooted save-as refuses references that would require an absolute/traversing spelling.


## 20. Sketcher overhaul cache epoch (2026-10-16)

The current semantic key is `chudware-geomcache/17` plus the OCCT version. Epoch 17 projects an
oblique straight model edge as one analytic line (it used to be a sampled run of collinear
segments), expands composite rectangles/polygons/polylines with their relations, and solves the
extended 2D relation set (junction tangency, normalized collinear/parallel residuals, no
wrong-type residuals). Converted entities and solved sketch coordinates of older caches can
differ, so they are a cache miss (`engine_key`) and rebuild through §17's write-back.

## 21. Live assembly dependency freshness (additive)

Recursive source fingerprints also govern an open assembly's exact geometry and
saved-display replay, not only its initial open. A changed or missing saved
descendant invalidates the retained assembly result even when the parent revision
and intermediate assembly files are unchanged. Interference, measurements,
tessellation, picking and tab activation refresh before consuming that result;
unavailable source geometry remains an explicit failed/incomplete result.

An unchanged dependency set reuses the result without re-solving mates. A save
refreshes dependencies before capturing solved poses and regenerated build state.
Unsaved edits in a separate source document do not change a file-backed assembly:
the source must first be saved. Container entries, cache epochs, fingerprint
identity and the authenticated-cache rules are unchanged.

## 22. Rollback-prefix geometry cache epoch (2026-10-29)

The current semantic key is `chudware-geomcache/18` plus the OCCT version. Epoch 18
compiles only the prefix through `rollback_after`; older snapshots could hold the
full history's geometry despite that marker. Older caches miss on `engine_key` and
rebuild through §17's write-back, rather than reopening the wrong geometry.

The full compile-result key also includes an active rollback marker, and prefix
checkpoint reuse stops at that marker. `cache.ckpt` status records append an optional
eighth boolean, `rolled_back`; readers treat its absence as false. Warm display/BREP
hydration preserves this flag and does not count the uncompiled suffix as reused
features. Clearing the bar restores full compilation; a valid saved prefix remains
eligible for warm open.

## 23. All-edge fillet geometry cache epoch (append-only)

The native geometry key is `chudware-geomcache/20` plus the OCCT version;
the container remains `aicad.step+/1`. Epoch 19 addressed cached nested-assembly
placement. Epoch 20 additionally requires a verified fillet on every selected
edge and records effective dimensions: older caches can contain a dropped-edge
or no-op blend and cannot represent the current result. Caches with an older
engine key are misses (`engine_key`), including display, B-rep and incremental
build state; they must not be relabeled as epoch 20.

A cold rebuild may correct literal dimensions or derive an expression-driven
effective record in the live part tree. Cache-only build-state write-back
preserves the original compressed `document.json` and unrelated authored
entries under §17, and keys the cache to that source document. Its response
contains the successful fillet status and built tree. On a matching warm reopen
the engine restores only the compiler-authorized fillet corrections from the
cached result into the source tree before matching checkpoints, rather than
replacing the source with an arbitrary cached tree. The resulting tree,
statuses, mesh, B-rep and checkpoint inputs describe the same build. The
`feature.data.fillet_effective` record is derived and excluded from the
feature compile-input chain; it is never used as a radius input.

An explicit save writes the current tree to `document.json` and keys its cache
to that saved tree. Eligible matching epoch-20 caches retain the warm-open,
activation and checkpoint behavior of §9; missing, invalid, over-budget or
mismatched entries follow the existing miss and rebuild rules. Cache
provenance and unverified-cache background verification remain subject to §19.

## 24. Failed part rebuilds and recovery

This amendment supersedes the earlier load, persistence, checkpoint, write-back
and verification rules in §§2, 4, 9, 17 and 19 where they address failed part
rebuilds. It does not change the container version, cache format or engine epoch.

`rebuild.ok` reports whether the requested part compile completed. For a rejected
editing transaction its diagnostics describe `rejected_tree`, while `tree` and
geometry remain the previously committed state. A failed live history retains
`tree`, revision and feature statuses for diagnosis and repair, reports
`cache_trust:"unverified"`, and sets `geometry_state:"incomplete"` when no complete
display is available. Its tessellation, body list, owner map, exact-body queries,
exports, mass and selector operations must not consume the failed compile's
intermediate solids. Diagnostic-only direct compiler results can still contain those
intermediates.

When a complete earlier display is available, the response may instead expose it
as `geometry_state:"last_good"` with a stale-geometry warning, even if the B-rep
is unavailable; it is a display snapshot, not current geometry for measurement,
export or selection. A
failed background verification leaves the earlier display in this state, reports
`cache_verification.completed:false` with the failed features, and never certifies
or writes the failed solve. It restores the original source if unverified cached
fillet corrections had been materialized. A successful fresh repair returns
`geometry_state:"current"` and permits normal solved-state persistence.

An automatic write-back requires a complete solved cache header and successful
feature statuses; a prefix-only or failed result is refused without altering the
archive. `doc_save` (including nonbinding recovery snapshots) refuses an incomplete
part with `rebuild_failed` before changing the destination. Before saving an
unverified warm part, it independently rebuilds the authored history in scratch;
failure leaves the live tree, revision, dirty state, prior display and existing
file unchanged. Thus the original `document.json`, `geometry.step`, full caches,
checkpoints, provenance and unknown entries remain recoverable as originally
saved, even if the newer solver cannot currently reconstruct the part.

A drawing projection likewise refuses a failed part history instead of projecting
its tool solids. This rule changes no cache format or engine epoch: successful
matching caches remain eligible for zero-feature warm reopen.
Warm-open rebuild counters and timings report current cache reuse, not the saved
build's earlier execution counts or per-feature elapsed time.

## 25. Real Thread geometry cache epoch

The native geometry semantic key is `chudware-geomcache/21` plus the OCCT version
([`core/doc/stepplus.cpp`](../core/doc/stepplus.cpp)); the container remains
`aicad.step+/1`. Epoch 21 applies
[feature parameters v4](feature_params.md#real-thread-acceptance-v4-append-only):
a real cut or raised thread succeeds only with sound material-changing geometry
across the requested run. Previously successful unthreaded fallbacks or shortened
runs cannot be certified as satisfying that contract.

Older engine keys MUST be treated as cache misses, not relabeled or reused as
epoch 21: this applies to display, BREP, incremental checkpoints and assembly
component reuse. Rebuild from the authoritative document under the existing
failure and recovery rules in §24. Explicit cosmetic threads remain distinct
from failed real threads; preview proxies are not final geometry.

Eligible matching epoch-21 caches retain the ordinary warm save, open,
activation and checkpoint behavior of §§9, 17 and 19, including the existing
validation, provenance and verification rules. This amendment changes the
geometry semantic epoch, not the container or cache entry formats.

## 26. Embedded mesh references (additive)

The container remains `aicad.step+/1`; this amendment adds authored members and
does not change compiled geometry, the geometry cache epoch, or the existing
build-state formats. A part's optional top-level `mesh_references` array contains
the entities specified by [`worker_rpc.md`](worker_rpc.md#document-mesh-references-append-only).
They are not features or bodies and do not contribute to `geometry.step`,
booleans, body counts, mass, BOM, interference, or geometry exports.

Each distinct entity `sha256` names one essential
`mesh_references/<sha256>.bin` member. The SHA-256 digest is over the canonical
**uncompressed** bytes: eight ASCII bytes `CHMR0001`, little-endian `uint32`
vertex and triangle counts, then `3*N` little-endian IEEE-754 binary64 source
coordinates and `3*M` little-endian `uint32` zero-based triangle indices.
The member payload is eight ASCII bytes `CHMZ0001`, a little-endian `uint64`
uncompressed byte length, and those canonical bytes compressed as a zlib
stream. The ZIP member is STORED (the payload itself is already compressed).
Identical canonical meshes share one member regardless of name or placement.

The saved transform maps source coordinates to millimetres. `source_path` is
retained for provenance and refresh, not used to restore the embedded mesh:
source deletion or relocation MUST NOT force a re-import, solve or rebuild.
An explicit save validates the embedded payloads, writes each referenced member
once, and refuses rather than publishing a file with missing or corrupt data or
required members exceeding archive admission limits. The reader bounds expansion
and checks the digest before serving a mesh; a missing or invalid member is an
error, not a fallback to the source. Unrelated forward-compatible members and
cache-only build-state write-backs retain the preservation rules above.

The 64 MiB per-blob and 192 MiB session-history limits, pagination, transforms,
transactions and entity fields are specified in the worker RPC amendment.
Payloads no longer referenced by the saved tree are omitted from that save while
remaining available to the open session's undo, redo and checkpoints. Reference
mutations do not invalidate a part's compiled shapes; a saved part with otherwise
valid build state continues to reopen warm under §§9, 17, 19 and 24.

## 27. Unverified component reuse (additive)

Unverified component bodies, including assemblies containing unverified
descendants, may be displayed while verification runs but are not retained as
reusable process-wide component-cache results. Rebuilding or replacing a
component's derived state can leave its authored document hash unchanged;
subsequent exact-geometry hydration must not resurrect the old unverified body
under that hash. Failed write-back does not authenticate the old cache.

## 28. Nonblocking recovery snapshots and component writeback (additive)

`doc_save(..., preserve_path=true)` captures the committed document, its
revision and metadata revision, and its available build state under the document
lock. Encoding, compression and file publication run after releasing that lock.
Recovery snapshots do not refresh or rebuild assemblies. A part without a
complete, verified current build is refused without replacing the prior
snapshot; it is not rebuilt merely for autosave. A captured assembly display is
included only when it still matches both captured live and disk sources;
otherwise the authored assembly remains recoverable without a certified display
cache. The result reports the captured `revision` and `metadata_revision`.

The daemon skips unchanged revisions, publishes snapshots atomically, and cannot
publish an older in-flight snapshot after a newer snapshot, discard or
retirement. Recovery snapshots do not bind or mark the document clean.

An assembly component cache miss still saves a successful build into the
component's file as in §17, but serialization and writeback are deferred off
the assembly document lock. Its build-state report may say
`{written:false, reason:"scheduled"}` or `"already_scheduled"` while that work
is pending. Pending writebacks keep the engine active and retain the same
authored-hash and file-stamp guards; an intervening file save wins. A warm
component-cache hit does not schedule a writeback.

## 29. Machine-portable build state (additive)

The engine key names the OCCT kernel by `major.minor` only
(`chudware-geomcache/22;occt=7.9`). A reader accepts a stored key equal to its own, or its
own followed by one maintenance number (`…;occt=7.9.3`, the spelling written before this
section): maintenance releases read the same B-rep, and keying on them rebuilt every part
of a project, and rewrote every file, each time it moved between two machines. A different
epoch or a different `major.minor` remains a cache miss (`engine_key`).

An assembly's `cache.json` `components` rows store each dependency `path` relative to the
assembly's folder with POSIX separators whenever the two share a folder
(`parts/a.step+`, `../parts/a.step+`), matching the component `source.path` rule of a
save. Only a source on another drive, or one whose sole common ancestor is the filesystem
root, is stored absolute. Rows written with an absolute path by an older engine do not
match and the assembly display is rebuilt once.

## 30. Multi-target Boolean results (additive)

The native geometry key is `chudware-geomcache/23` plus the OCCT version from §29.
Combine accepts two or more distinct targets without a separate tool. Combine and
Intersect replace every selected target when **Keep tool bodies** is enabled.
An older display, B-rep or checkpoint can include extra copies of targets
and overstate mass. Earlier epochs miss on `engine_key` and rebuild through §17.
The document and cache container formats are unchanged.

## 31. Per-sheet bend history (additive)

The geometry key is `chudware-geomcache/24` plus the OCCT version from §29.
Each checkpoint records the thickness, K-factor and default bend radius by
base feature ID. Bend records in checkpoints and in the full result retain
the feature ID and document-wide parent index used by `eval_sheet_metal_bends`.
The compiler develops only bends belonging to the active sheet, including
after restoring a checkpoint. A developed blank starts a fresh bend history.
Older caches can contain bends from a different solid or omit their owners.
They miss on `engine_key` and rebuild from the original document through §17.

## 32. Curved profiles and region picks (additive)

The geometry key is `chudware-geomcache/25` plus the OCCT version from §29.
An older result may omit an elliptical hole, a fitted segment or a nested
material island. A reader misses on `engine_key` and rebuilds from the stored
sketch under §17, even if every saved feature had a successful status.

## 33. Equation-driven sketch profiles (additive)

The geometry key is `chudware-geomcache/26` with the OCCT version from §29.
Earlier builds could cache a valid solid with a missing equation-driven
cutout. An engine key mismatch rebuilds the original expressions and
profile from the document. The saved sketch needs no schema migration.

## 34. Loft section contours (additive)

The geometry key is `chudware-geomcache/27` with the OCCT version from §29.
Older caches can contain a loft through the first loop of each sketch with
every bore filled. A cache miss rebuilds the saved sections under §17.

## 35. Weldment plates (additive)

The geometry key is `chudware-geomcache/28` with the OCCT version from §29.
Earlier keys can cache invalid polygonal gussets. A miss rebuilds the
plate from its original member faces and dimensions under §17.

## 36. Surface regions and sewn shells (additive)

The geometry key is `chudware-geomcache/29` with the OCCT version from §29.
Earlier keys can store incomplete planar or sewn sheets and lofts through
the wrong region. A miss rebuilds the original selections under §17.

## 37. Live sheet references (additive)

The geometry key is `chudware-geomcache/30` with the OCCT version from §29.
An earlier snapshot can store material made from a consumed, untrimmed
surface alongside the surviving panel. A miss rebuilds the saved feature
references under §17.

## 38. Parallel sweep guides (additive)

The geometry key is `chudware-geomcache/31` with the OCCT version from §29.
Snapshots with parallel straight guides can contain an incorrectly scaled
profile. A miss rebuilds those sweeps from the original inputs under §17.

## 39. Surface edge picks and ruled orientation (additive)

The engine key advances to `chudware-geomcache/32`. Earlier display and rebuild
caches can contain a crossed ruled sheet or a patch resolved on a different
body. The feature data is unchanged. Rebuild from the saved references.

## 40. Surface patch perimeters (additive)

The engine key advances to `chudware-geomcache/33`. Older fills and boundary
patches can contain invented closing curves, omitted edges or an approximated
plane. Rebuild from the selected edges before reusing their geometry.

## 41. Deterministic fillet geometry cache epoch

The native geometry key is `chudware-geomcache/34` plus the OCCT `major.minor` (§29); the
container remains `aicad.step+/1`. An epoch number orders nothing but the key's identity; if
another geometry change takes `/34` first, this epoch moves to the next free number.

Before this epoch the fillet correction search ran against wall-clock deadlines
([feature_params.md](feature_params.md#fillet--deterministic-search-append-only-2026-12-16)):
on a loaded or slower machine a run-off or swept build could run out of time, and the search
then returned a smaller corrected radius as if the request did not fit. Such a build-state
cache holds that degraded geometry and its compiler-authorized fillet correction, which a warm
reopen restores into the source tree (§23). Older engine keys are therefore cache misses
(`engine_key`), including display, B-rep, incremental checkpoints and component reuse, and
rebuild from the authored document under §24. A literal radius that an explicit save already
committed is authored input and is not changed by this epoch.

## 42. Instanced assembly display cache (additive)

An assembly's `cache.aicm` stores each distinct component mesh once and places it per
component ([mesh_format.md](mesh_format.md) §6), so the entry grows with the number of
distinct parts, not with the number of components. `cache.json` records this as
`"assembly_appearance": 2`. The container remains `aicad.step+/1`.

- A reader accepts `assembly_appearance` 1 (every body written in world coordinates) and 2.
  Files saved before this section open from their cache unchanged.
- An engine that only knows `assembly_appearance: 1` treats 2 as a cache miss
  (`engine_key`) and rebuilds the display from the component files, as for any other miss.
- The budget rule of §9 is unchanged: an over-budget `cache.aicm` is still omitted. The
  instanced form is what keeps an assembly of many repeated components inside it.
- An assembly's `geometry.step` is still the placed set of §1: every component body, where it
  sits. A solid that occurs more than once (one part placed several times) is written once
  and each occurrence as a STEP assembly usage of it (`NEXT_ASSEMBLY_USAGE_OCCURRENCE` with
  its own placement), as other CAD systems exchange an assembly. A reader that collects the
  solids of the file recovers the same placed solids as before. An assembly in which no solid
  repeats, and every part document, is written as before.

## 43. Open write-back runs behind the reply (2026-12-18, additive)

§17's `doc_open` write-back no longer delays the open. The checks that need no serialization
still answer in the reply (`feature_failed`, `no_rebuild`, a read-only file's
`io_error: file is read-only`, assembly `components`); a write-back that passes them is
serialized and published in the background, and the reply reports
`cache.writeback = {written: false, reason: "scheduled", …}` as §28 does for components.

- The background write holds the file's path lock and keeps §17's guards: the size+mtime stamp
  taken before the read and the authored `doc_hash`. A save that lands first wins
  (`file_changed`, logged nowhere else); a later save, close or reopen of that file waits for it.
- A reopen of the same file waits for its pending write-back and then reads the saved build.
- On success every open session of the file takes the published stamp, so its next save sees
  no outside change. Pending write-backs keep the engine active (`chudware_activity`) and are
  joined by `chudware_drain_background_tasks`.
- `doc_reload` stages its open synchronously, as before.

## 44. Cross-OS cache keys (2026-12-19, additive)

The same file opened on Windows or Linux, or after a fresh clone, keys its derived state the
same way.

- Assembly `components` fingerprint rows for non-native sources (STEP, STL, BREP, IGES, …)
  also carry `sha256`, the SHA-256 of the file's bytes. When both rows carry one, it decides
  with `size`; `mtime` is not compared. `mtime` is a local file-clock count whose epoch and
  units differ between standard libraries and which every checkout resets, so it only decides
  for rows saved before this amendment. Native rows keep §17's `doc_hash` rule.
- The OpenSCAD runtime identity in checkpoint chains and display headers is
  `sha256:<executable digest>` without the executable's path, so the same binary installed
  elsewhere still matches. Caches written with the old `<path>:sha256:<digest>` form miss
  once (`scad_runtime`) and are rebuilt.
- Selector `sid` values are a fixed hash of their fingerprint string (`core/util/stable_hash.h`,
  the algorithm the Linux builds already used), no longer `std::hash`, which differs between
  standard libraries. Linux-written sids are unchanged. A saved face finish whose sid no
  build computes still applies when the rest of its selector matches exactly one face.

## 45. Another machine's cache is kept locally, not re-signed into the file (2026-12-19)

Supersedes §19's "writes fresh authenticated state into the unchanged source file" for a
file whose cache another key signed, and the matching component update of §27. Opening a
shared file no longer modifies it: a project kept in git or on a file share shows no change
after a teammate opens it, whatever their OS.

- When a build-state write-back (§17, §19 verification, §28 component write-back) finds that
  the file's current `cache.provenance` is a well-formed envelope signed by another key for
  this same document (`doc_hash`) and engine, the file is left as it is and the report says
  `{written: false, reason: "kept_locally"}`. The rebuilt `cache.json/.aicm/.brep/.ckpt`,
  signed with the local key, are stored under the provenance state directory in
  `cache-local/<id>/`, where `<id>` is the local-key MAC of that file's signed manifest.
- Later reads of the file (`stepplus_open`, component reads) whose provenance is still that
  foreign manifest use the local members in place of the file's, so the open reports
  `cache_trust: "verified"` and runs no background verification. A changed file (new
  members, document or engine) has another manifest and is verified again.
- The local store keeps the 64 most recently used builds and at most 2 GiB; the oldest go
  first. A missing or evicted build only means one more background verification.
- Trust is unchanged: the file's own foreign members are never trusted, and only members this
  machine built and signed are. A file with no cache, an unsigned one, or one signed with the
  local key is written back as before; a save always writes the file.

## 46. Saved meshes with empty faces (2026-12-22, additive)

Builds since 2026-12-18 on Linux left the walls of extruded spline profiles without triangles
and saved that mesh. The geometry in those files is right, so the engine key stays as it is.

- `cache.json` carries `display_mesh: 2`. When it is absent or lower, `cache.aicm` is served
  only if every `FACE` row, also inside `PROT`, has triangles. A mesh saved with `2` is not
  examined, so a face no mesher can triangulate does not cost a rebuild on every open.
- Otherwise the open reports `cache_miss_reason: "mesh_incomplete"`, checked after
  `display_quality`. A part re-meshes its saved `cache.brep` bodies without running a
  feature; an assembly rebuilds its display. The write-back of §17 then replaces the mesh.

## 47. Geometry from other computers is read by the shape worker (2026-12-22, additive)

§19 decides whether saved geometry is trusted. This section says who reads it.

- `cache.brep` and `cache.ckpt` that are not `verified` are decoded by the
  [shape worker](shape_build_worker.md) (v7), with reduced rights. The engine takes only what the
  worker wrote back. If the worker refuses the data, crashes or runs out of time, the cache is a
  miss with reason `decode_error` and the part is rebuilt from its features.
- The signed manifest carries `local_geometry`: the SHA-256 digests (lowercase hexadecimal, of
  the base64 text) of the `embedded_brep` geometry in the document that this computer wrote. It
  is present whenever the document embeds geometry, and empty when all of it came from elsewhere.
  Saving a received document signs the document, not the origin of its geometry.
- `embedded_brep` is read in the engine when this process encoded it or a manifest signed here,
  for this document, lists it. A manifest signed here without the list predates it and covers all
  the geometry in its document. All other embedded geometry is read by the worker; when it
  cannot be and the source file is not there either, the import feature fails with the reason.
- The ids of `cache-local/` (§45) changed, so builds kept from before the list are not used. Each
  affected file is verified once more in the background.

## 48. A saved file is one that opens (2027-01-01, additive)

The writer of `.step+` and `.draw+` applies the reader's admission limits (4,096 entries, 64 MiB per
required entry, 256 MiB in all, ratio 200) to the finished archive before it takes the place of the target.

- A save that the reader would refuse fails with an `io_error` that names the limit, and the file that was
  there stays as it was.
- An entry that deflates beyond the ratio limit is stored. Readers of every version accept it.
- `cache/views.json` of a `.draw+` is written without indentation. Above 64 MiB it is left out and
  `drawing_save_standalone` returns a `warning`; opening draws the views from the source. When the source is
  missing, the save is refused, because the views are all that is left of it.
- A reader skips a `cache/views.json` above 64 MiB (`entry_limit`) instead of refusing the drawing, so
  drawings that earlier versions saved this way open.

## 49. The saved reply of a part has no geometry text (2027-01-02, additive)

`response.tree` in a part's `cache.json` leaves out the `embedded_brep` of imports and has
`omitted_geometry` instead (worker_rpc.md, "Replies without the geometry text of imports").
`document.json` of the same file has the text, and every reader takes the tree from there. Files that
carry the text in both places read as before.

## 50. Documents with large imported geometry (2027-01-02, additive)

An import keeps its geometry as base64 text in `embedded_brep`, 1.7 KB for each triangle of a curved mesh. From
about 38,000 triangles on that took `document.json` past the 64 MiB of a required entry, so the part opened, could
be worked on and could never be saved (§48).

- `document.json`, `source/document.json` (of a `.draw+`) and `recovery/assembly_sources.json` may hold more than
  64 MiB when the excess is geometry text, the string values of the key `embedded_brep`. All other bytes of such a
  member are still limited to 64 MiB. Readers check that on the inflated bytes, before they parse them.
- What these members hold above 64 MiB each is limited to 960 MiB (`kMaxGeometryTextBytes`) for the whole archive,
  apart from the 256 MiB for everything else, of which each of them takes at most 64 MiB. So the budget of the caches
  does not shrink. 960 MiB is a mesh of about 580,000 curved triangles, whose body needs about 10 GB until it is saved.
- A document member above 64 MiB may inflate to at most 20 times its compressed size, in place of 200. Geometry text
  has a ratio of about 3. A writer stores a member that deflates further, as in §48.
- Every document up to 64 MiB is read and written exactly as before, and the container version stays. Readers from before
  this section refuse a larger one from the archive's directory, before they inflate anything: `.step+ archive exceeds
  per-entry expanded byte limit`. They never open it without its geometry. An assembly of theirs that refers to such
  a part keeps the reference and reports that message for the component.
- An import that would take a part past 960 MiB of geometry text fails with `geometry_too_large`, before it is
  worked on ([feature_params.md](feature_params.md), last section).
- `cache.brep` is left out when it does not fit the budget beside the required members, like the other caches, and
  so are the built bodies of an assembly's recovery snapshot (`brep`, `brep_sha256` and `owner_map` of a row). The next open
  builds them again. Before, the save was refused.
- Beside a document above 64 MiB `geometry.step` does not count in the budget of the caches: no reader counts it, as an
  open never inflates it. In every other file the writer still reserves its size.
- Only a whole key counts, not one that ends in `"embedded_brep"` with its quotes, and only text that stands in the file
  without escapes, as base64 does.
- The app reads the parts of an assembly for the feature tree under the same limits and leaves the geometry text out
  (`core/doc/geometry_text.h`, which it shares with the engine). Python readers use them through
  `services/native_document.py`.
