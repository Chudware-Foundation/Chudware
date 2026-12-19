SIEMENS NX interop: open NX parts and assemblies without NX; send parts back as NX .prt when
NX is installed on this machine.

IMPORT `import_part(path)` (.prt). Lanes, best first:
1. Native NX reader (no NX needed, any release from Unigraphics on: NX 8+ SPLMSSTR and the
   older OLE2 parts): the part's own Parasolid bodies are read from the .prt
   (`import_fidelity="exact_native_brep"`, `nx_source.reader="native NX reader"`). Solids
   come from the part's partition; sheet bodies only when the part has no solid.
   `nx_source.nx.display_areas_mm2` is NX's saved display (JT) area, a cross-check on the
   exact body. `nx_source.uncertaintyMM` is the fit tolerance of the exact export (0.001 mm,
   0.01 mm for a few blend surfaces). Recon feature recognition then rebuilds an editable
   tree (`feature_recovery`); NX's own feature history is not read.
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

EXPORT `export_part(doc_id, path, fmt="nx")` writes a .prt: Chudware writes AP242 STEP and NX
imports it into a new part (exact solids, no feature history). It needs NX on this machine;
without NX it fails with that reason, so send STEP (`fmt="step"`), which NX opens directly.
The result is re-read when possible (`validated`); a solid NX dropped is reported.
