// core/cam/library.h — the machining library (aicad.cam_library/1, contracts/cam.md §11):
// reusable tools, holders, operation templates and machine profiles that outlive a job.
//
// Two layers, merged by id per kind: a read-only starter library shipped with the app
// (core/data/cam/library.json, exported by hostd as CHUDWARE_BUNDLED_CAM_LIBRARY) and the
// user's writable library (<data root>/cam/library.json, or CHUDWARE_CAM_LIBRARY). A user
// entry with a starter id shadows the starter entry. Built-in MachineDB profiles are listed
// as read-only machines.
//
// Import/export speaks open tool-library formats so users can bring what they have:
// Fusion 360 tool library JSON (.json, or the zipped .tools), LinuxCNC tool tables (.tbl)
// and FreeCAD CAM toolbits/libraries (.fctb/.fctl). The readers are clean-room, written
// from the formats' public descriptions; unknown fields are ignored with a warning.
#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "cam/model.h"

namespace chudware {
namespace cam {

// Pure format readers/writers (no file I/O; tested directly). Readers return
// {"tools":[record...], "holders":[record...], "warnings":[string...]}.
json library_from_fusion360(const json& doc);
json library_from_linuxcnc(const std::string& text, const std::string& units /*mm|inch*/);
json library_from_freecad_bit(const json& bit, const std::string& fallback_name);
json library_to_fusion360(const json& tools, const json& holders, json& warnings);
std::string library_to_linuxcnc(const json& tools, json& warnings);
json library_to_freecad_bit(const json& tool_record, json& warnings);

// A library tool record as a job Tool: holder envelope folded in from `holder_id`,
// `cutting_data` copied into `cutting_overrides`. Throws OpError for an unknown id.
Tool library_tool(const std::string& id);

// RPCs (contracts/cam.md §11).
json cam_library_list(const json& params);    // {kind?, origin?}
json cam_library_search(const json& params);  // {query?, kind?, type?, diameter?, ...}
json cam_library_get(const json& params);     // {kind, id}
json cam_library_save(const json& params);    // {kind, entry, replace?}
json cam_library_delete(const json& params);  // {kind, id}
json cam_library_import(const json& params);  // {path, format?, units?, save?, replace?, id_prefix?}
json cam_library_export(const json& params);  // {path, format?, kind?, ids?}
json cam_library_apply(const json& params);   // {doc_id, kind, id, number?, setup_id?, ...}

}  // namespace cam
}  // namespace chudware
