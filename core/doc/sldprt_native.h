#pragma once
// SolidWorks / Parasolid / Siemens NX source resolution for import.
//
// A SolidWorks part stores its finished solid as a Parasolid transmit body. The vendored sldprt
// converter (extern/sldprt, Apache-2.0, run out of process under omp's Bun or Node) reads that
// body without SolidWorks and writes it as exact AP214 STEP. resolve_solidworks_source() picks
// the most exact lane that works on this machine and returns the file the B-rep importer reads:
//
//   .sldprt         native exact B-rep  -> SolidWorks COM STEP -> saved display tessellation
//   .sldasm         SolidWorks COM STEP -> saved display tessellation
//   .x_t / .x_b     native exact B-rep  -> SolidWorks COM STEP -> OpError("import_failed")
//
// Every lane that was tried and skipped is named in `notes`.

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::doc {

struct SolidWorksSource {
    std::string path;      // file the importer reads
    std::string format;    // "step", or "sldprt"/"sldasm" for the tessellation lane
    std::string fidelity;  // "exact_native_brep" | "solidworks_com_step" |
                           // "saved_display_tessellation"
    std::vector<std::string> notes;
    nlohmann::json provenance = nlohmann::json::object();  // native lane: saved/created release
};

// fmt is detect_format()'s key: "sldprt", "sldasm", "x_t" or "x_b".
SolidWorksSource resolve_solidworks_source(const std::string& path, const std::string& fmt);

// Native lane alone: converts `src_path` (.sldprt/.x_t/.x_b) to a temporary STEP file and returns
// the driver's JSON result ({ok, step, format, report, saved}). Throws OpError("import_failed")
// when no JavaScript runtime or converter is found, or the converter rejects the file.
nlohmann::json sldprt_native_export_step(const std::string& src_path);

// "" when the native lane can run here, else why not (no runtime / converter found).
std::string sldprt_native_unavailable_reason();

// ------------------------------------------------------------------------- Siemens NX (.prt)
// An NX part file is an SPLMSSTR stream archive (NX 8+) or an OLE2 compound file (Unigraphics,
// NX 1-7) whose model stream holds the part's bodies as Parasolid transmits
// (extern/sldprt/chudware_nx.js reads them). resolve_nx_source() picks:
//
//   part        native exact B-rep (format "step") -> NX run_journal STEP export -> OpError
//   assembly    native components (format "nx_assembly": `path` is a JSON manifest of placed
//               component STEP files that import_bodies reads) -> NX STEP export -> OpError
//
// A .prt that is not an NX file (Creo/Pro/ENGINEER also uses .prt) is refused with a pointer to
// STEP. Every lane tried and skipped is named in `notes`.

// True when `path` starts with the SPLMSSTR or OLE2 signature of an NX part file.
bool is_nx_part_file(const std::string& path);

SolidWorksSource resolve_nx_source(const std::string& path);

// The NX batch journal runner (run_journal.exe in NX's NXBIN folder): CHUDWARE_NX_RUN_JOURNAL,
// UGII_BASE_DIR/NXBIN, UGII_ROOT_DIR, then the standard Siemens install folders. "" when absent.
std::string nx_run_journal();

// Through an installed NX: write `src_path` (.prt, part or assembly) as AP242 STEP and return the
// STEP path, or write the bodies of `step_path` into a new millimetre NX part `prt_path`.
// Both throw OpError (import_failed / export_failed) when NX is absent or the journal fails.
std::string nx_export_step(const std::string& src_path);
void nx_save_part_from_step(const std::string& step_path, const std::string& prt_path);

}  // namespace chudware::doc
