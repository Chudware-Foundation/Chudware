#pragma once

#include <string>
#include <nlohmann/json.hpp>

namespace chudware::ecad {

// All operations run the installed KiCad CLI out of process.
nlohmann::json ecad_kicad_status();
nlohmann::json ecad_kicad_check(const std::string& doc_id);
// The board's zones, in order, as KiCad's own filler pours them; the bound file is left alone.
nlohmann::json ecad_kicad_fill(const std::string& doc_id);
// `zones` with the copper KiCad gave each one. KiCad may save them in another order, so they
// pair by id, or by net, layer and outline where the file had no id. Throws on a zone without a pair.
nlohmann::json match_kicad_fills(nlohmann::json zones, nlohmann::json filled);
// files contains {name, bytes}; pathless results also include content, with
// encoding="base64" for binary files. paths lists only explicitly written outputs.
nlohmann::json ecad_export(const nlohmann::json& params);
// Produces a persistent STEP for the importer; defaults beside the bound board.
nlohmann::json ecad_kicad_step(const std::string& doc_id, const nlohmann::json& opts,
                                const std::string& path = {});

}  // namespace chudware::ecad
