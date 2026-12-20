SIEMENS NX interop: open NX parts and assemblies without NX; send parts to NX users as an NX
journal that rebuilds the feature tree, or as an NX .prt when NX is installed on this machine.

IMPORT `import_part(path)` (.prt). Lanes, best first:
1. Native NX reader (no NX needed, any release from Unigraphics on: NX 8+ SPLMSSTR and the
   older OLE2 parts): the part's own Parasolid bodies are read from the .prt
   (`import_fidelity="exact_native_brep"`, `nx_source.reader="native NX reader"`). Solids
   come from the part's partition; sheet bodies only when the part has no solid.
   `nx_source.nx.display_areas_mm2` is NX's saved display (JT) area, a cross-check on the
   exact body. `nx_source.uncertaintyMM` is the fit tolerance of the exact export (0.001 mm,
   0.01 mm for a few blend surfaces). With `resolve_features=True` Recon rebuilds an
   editable tree (`feature_recovery`), seeded with what NX recorded about the part
   (`nx_source.feature_hints`: each face's NX feature, NX's chamfer setbacks, the NX feature
   type names): the features are named the NX way ("Extrude 1", "Simple Hole 2",
   "Chamfer 1") and verified against the exact body; the rebuild replaces the import only at
   a 99.9% match. Machined blocks (base or stock, pockets, steps, holes with drill points,
   patterns, chamfers, fillets) and turned parts are recognized; modelled threads, sheet-metal
   bends and multi-body parts keep the exact import; recognition on import stops trying
   after 60 s (run reverse_engineer on the doc for an unbounded pass). NX feature
   parameters are not read.
2. NX ASSEMBLY .prt: the components are read from the assembly and each child .prt is
   loaded from the assembly's folder (then from the folder NX recorded), placed at its NX
   position (nested sub-assemblies compose). `nx_source.components` lists them,
   `nx_source.missing` names children not found beside it (copy them next to the assembly
   and import again; with none found, the solids cached in the assembly file come in, with a
   warning). `nx_source.units_assumed="mm"`: the assembly unit is not read, so an
   inch assembly comes in 25.4x small. Constraints are not converted.
3. NX installed (run_journal found via `CHUDWARE_NX_RUN_JOURNAL`, `UGII_BASE_DIR` or the
   Siemens install folder): when the native reader refuses a part, NX exports AP242 STEP
   (`import_fidelity="nx_journal_step"`). `CHUDWARE_NX_TIMEOUT_S` caps the run (600 s).
- Not NX: a .prt that is not an NX container (Creo/Pro/ENGINEER also use .prt) is refused
  with that reason; ask for STEP. Encrypted or protected parts are refused too.

EXPORT AS NX FEATURES `export_nx(doc_id, path)`, a part (no NX needed here):
- Writes `<stem>.nx.py`, an NXOpen Python journal, and `<stem>.step`, the exact solid. The NX
  user runs the journal (File > Execute > NX Open, or `run_journal <stem>.nx.py`) with the
  STEP beside it; NX saves `<stem>.prt` as NX features and `<stem>.report.json`.
- Features written: sketches (lines, arcs, circles, splines) on datum planes or model faces;
  extrude and revolve (new body, join, cut; blind, mid-plane, two-direction, through all);
  edge blend; equal chamfer; shell; linear and circular feature patterns; mirror feature;
  general holes (simple, counterbored, countersunk; blind or through); primitives as a
  sketch + extrude/revolve. It reuses the SolidWorks export's build plan (cad_guide
  'solidworks'): the same feature mapping, strictness and body policy.
- Each feature runs on its own: the first one NX refuses stops the rebuild and the journal
  imports the exact STEP instead (`fidelity="imported_body"`, `feature_error`,
  `failed_step`). The report compares volume, centre of mass and body count with Chudware's
  (`verified`, `checks`); a rebuild that is not close is replaced by the exact solid too.
- The journal has NOT yet been run in real NX: its NXOpen calls are checked only against a
  recording stub. Say so to the user; the reply has `verified: null` and `run_in_nx: false`.
- Not written (listed in `unsupported`, export refused): 3D sketches, helix, sweep, loft,
  transform, boolean, sketches on a face without an engine frame. `allow_body_fallback=True`
  writes a journal that only imports the exact solid. `degraded`: sketch relations and
  dimensions are not re-created. Assemblies: send STEP (`export_part(fmt="step")`).

EXPORT AS EXACT SOLIDS `export_part(doc_id, path, fmt="nx")` writes a .prt: Chudware writes AP242 STEP and NX
imports it into a new part (exact solids, no feature history). It needs NX on this machine;
without NX it fails with that reason, so send STEP (`fmt="step"`), which NX opens directly.
The result is re-read when possible (`validated`); a solid NX dropped is reported.

3 common mistakes:
1. Telling the user an export_nx journal is verified: it is checked when NX runs it.
2. Sending STEP when an NX user wants editable features: use export_nx.
3. Reading a fallback report as a feature tree: `fidelity="imported_body"` is the exact solid.
