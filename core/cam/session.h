// core/cam/session.h — the stateful CAM job document session: new / apply_ops /
// tree / generate / simulate / post / save / open, with a revision counter and
// bounded JSON-snapshot undo/redo. Mirrors the chudware::ecad::session contract so
// the host routes cam_* exactly like ecad_*.
//
// The CAM Job (core/cam/model.h) is the document. Operations carry their geometry
// inline (tests / MCP) or have it filled by the OCCT extraction adapter before
// generation. The session is OCCT-free; extraction lives in the OCCT-gated layer.
#pragma once

#include <string>
#include <cstdint>

#include <nlohmann/json.hpp>

namespace chudware {
namespace cam {

struct TriMesh;

using nlohmann::json;

// Error envelope, identical shape to chudware::ecad::OpError / chudware::doc::OpError:
// {code, message, detail}. Thrown by the session; the C ABI converts to a nonzero
// return carrying the envelope.
struct OpError : std::runtime_error {
    std::string code;
    json detail;
    OpError(std::string c, const std::string& msg, json d = json::object())
        : std::runtime_error(msg), code(std::move(c)), detail(std::move(d)) {}
    json envelope() const {
        return json{{"code", code}, {"message", what()}, {"detail", detail}};
    }
};

bool dirty_document_count(std::uint64_t& count);  // nonblocking, false = unknown

// cam_new {name?, units?, post?} -> {doc_id, revision, tree}.
json cam_new(const json& params);

// cam_apply_ops {doc_id, base_revision?, ops:[...]} -> {revision, id_map, tree}.
// Ops vocabulary: add_setup, update_setup, remove_setup, add_operation,
// update_operation, remove_operation, reorder_operations, add_tool, update_tool,
// remove_tool, set_stock, set_wcs, set_machine, set_post, set_job.
json cam_apply_ops(const std::string& doc_id, long base_revision, const json& ops);

json cam_undo(const std::string& doc_id);
json cam_redo(const std::string& doc_id);
json cam_tree(const std::string& doc_id);     // {revision, tree, stats}
bool cam_close(const std::string& doc_id);
json cam_describe(const std::string& doc_id);
json cam_job_json(const std::string& doc_id);  // the full Job::to_json (library apply reads it)

// cam_generate {doc_id, setup_id?, op_id?} -> {toolpaths:[Toolpath...], warnings,
// stats}. Resolves feeds, runs the generators. Generated paths are cached on the
// session for cam_simulate / cam_post. An op_id limits generation to one op.
json cam_generate(const std::string& doc_id, const json& params);

// cam_simulate {doc_id, setup_id?, options?} -> SimResult json (+ remaining field
// when requested). Requires generated toolpaths (auto-generates if stale). `part` is the
// finished part in model coordinates for the gouge check, else params.part_mesh.
json cam_simulate(const std::string& doc_id, const json& params, const TriMesh* part = nullptr);

// cam_post {doc_id, dialect?, options?, setup_id?} -> PostResult json (gcode text).
json cam_post(const std::string& doc_id, const json& params);

// cam_setup_sheet {doc_id, dialect?} -> {html, text}.
json cam_setup_sheet(const std::string& doc_id, const json& params);

// Stateless helpers (parity harness / MCP inline path; no session):
//   cam_generate_inline {job, setup_index?, op_id?} -> toolpaths
//   cam_post_inline {job, toolpaths, dialect, options?} -> gcode
json cam_generate_inline(const json& params);
json cam_post_inline(const json& params);

// Pure reference data for the GUI / MCP:
json cam_post_dialects();         // post_dialects_json()
json cam_materials();             // cutting DB material table
json cam_tool_types();            // tool type enum + class mapping
json cam_op_types();              // op type enum + which platforms support each

// Machine profile presets (aicad.machines/1) from MachineDB.
json cam_machines();
// cam_nest {parts | contours, sheets, spacing?, margin?, ...} -> aicad.cam_nest/1:
// true-shape nesting of flat parts on sheets (contracts/cam.md section 10). Stateless.
json cam_nest(const json& params);
// cam_feeds {doc_id, setup_id?, tool_number | library_tool, material?, operation?} -> Feeds::to_json.
// `library_tool` (a machining-library tool id) computes feeds for that tool without adding it.
json cam_feeds(const std::string& doc_id, const json& params);
// cam_audit {doc_id, gcode?, dialect?, machine?, setup_id?} -> aicad.cam_audit/1
json cam_audit(const std::string& doc_id, const json& params);

// cam_save {doc_id, path?} -> {path}. Writes a .cam+ ZIP container. `part_file` is the
// bound part's file, when the caller knows it: the job stores it as a portable reference
// relative to the .cam+ folder (contracts/doc_ops.md §45), not the part's session doc_id.
json cam_save(const std::string& doc_id, const std::string& path,
              const std::string& part_file = {});
// cam_open {path} -> {doc_id, revision, tree}. A stored part reference is read the way
// any OS wrote it and resolved against the .cam+ folder; tree.part.path is then the file
// found (absolute) and tree.part has no doc_id until the caller binds an open document.
json cam_open(const std::string& path);
// Bind an opened job to the open document of its part ({doc_id, path, name}) without an
// undo step or a change to save: the file reference it was opened with is unchanged.
json cam_bind_part(const std::string& doc_id, const json& part);

// Bounded ZIP reader shared by cam_open (.cam+) and the tool-library import (Fusion .tools):
// returns the bytes of `member`, refusing oversized, bomb-like or malformed archives with an
// io_error OpError whose message starts with `what`.
std::string read_zip_member(const std::string& path, const std::string& member,
                            const std::string& what, std::uint64_t max_bytes = 64u * 1024u * 1024u);
// Sheet metal (core/cam/sheet_metal.h; params carry an aicad.sheet_flat/1 `flat`):
// cam_sheet_setup {flat, process?, cam_doc_id?, margin?, etch_bends?, kerf?, post?,
//   name?, setup_name?} -> {doc_id, created, revision, setup_id, op_ids, tool_number, tree}
//   adds a laser / plasma / waterjet cutting setup for the blank (a new CAM doc when
//   cam_doc_id is absent).
// cam_bend_plan {flat, punch?, die?, press?, min_flange_factor?, uts_mpa?, max_search?}
//   -> aicad.bend_plan/1 press-brake sequence.
json cam_sheet_setup(const json& params);
json cam_bend_plan(const json& params);

// Crash recovery: drop an orphaned session-store lock held by THIS thread after a
// Windows SEH unwound past a lock guard (mirrors force_release_ecad_lock).
bool force_release_cam_lock();

}  // namespace cam
}  // namespace chudware
