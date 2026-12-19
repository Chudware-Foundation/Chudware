// KiCad schematic/board and symbol-library interchange.
//
// S-expressions are parsed into nlohmann::json trees (list -> array, bare
// symbol/quoted string -> string, int -> integer, float -> double). Importers
// produce aicad.sch/1 and aicad.pcb/1 documents. KiCad uses +y-down;
// document coordinates use +y-up.
//
// Errors: malformed input throws std::runtime_error. The session layer wraps
// importer failures in its normal OpError envelope.
#pragma once

#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::ecad::kicad {

// Shared by the tokenizer and the outer library scanner. Avoid a locale
// lookup on every ASCII byte while preserving non-ASCII classification.
inline bool sexpr_space(unsigned char c) {
    return c == ' ' || (c >= '\t' && c <= '\r') || (c >= 128 && std::isspace(c));
}
inline constexpr std::size_t kMaxInputBytes = 64 * 1024 * 1024;

// engine/ecad/library/sexpr.py::parse — parse full S-expression text into a
// nested json tree. Throws std::runtime_error on malformed input.
nlohmann::json sexpr_parse(const std::string& text);

// Read one symbol or footprint for library search. The node retains
// properties, inheritance and unit names with pin counts, omitting graphics.
struct LibraryMetadata {
    nlohmann::json node;
    std::size_t pads;
};
LibraryMetadata library_metadata(std::string_view text);

// engine/ecad/formats.py::import_kicad_sch — *source* is a filesystem path or
// raw S-expression text (raw when it starts with '('). Returns an aicad.sch/1
// document. Throws std::runtime_error on read/parse failure.
nlohmann::json import_kicad_sch(const std::string& source);

// Assign missing KiCad v4 UUIDs in-place before saving. Writers never mutate
// the document or invent identities.
void assign_uuids(nlohmann::json& doc);
std::string write_kicad_sch(const nlohmann::json& sch);
std::string write_kicad_pcb(const nlohmann::json& board);

// Convert a resolved library node into the native library representation.
nlohmann::json symbol_def(const nlohmann::json& node, const std::string& nickname);
nlohmann::json footprint_def(const nlohmann::json& node, const std::string& fpid);

// Parse a .kicad_sym library. Unqualified symbol names remain unqualified
// because the library nickname is not encoded in the file itself.
// Returns {"symbols": {libid: SymbolDef, ...}, "warnings": [...]}.
nlohmann::json parse_kicad_sym_library(const std::string& text);

// A footprint property that is not one of its fields: KiCad's own and Chudware's. The rest
// (LCSC, MPN, ...) are the symbol fields "Update PCB from Schematic" copied to it.
inline bool footprint_own_property(const std::string& name) {
    return name == "Reference" || name == "Value" || name == "Footprint" || name == "Datasheet" ||
           name == "Description" || name.rfind("Chudware.", 0) == 0 || name.rfind("ki_", 0) == 0;
}

// What opening a board had to repair because an older Chudware saved it (kicad_frame.h).
struct BoardUpgrade {
    bool changed = false;  // the document no longer matches its file until it is saved
    std::vector<std::string> warnings;
};

// engine/ecad/formats.py::import_kicad_pcb — same contract, aicad.pcb/1 result.
nlohmann::json import_kicad_pcb(const std::string& source, BoardUpgrade* upgrade = nullptr);

// Names in a zone node's `layer` or `layers`, with `*.Cu` and `F&B.Cu` spelled out for a board
// with these copper layers.
std::vector<std::string> zone_layers(const nlohmann::json& zone,
                                     const std::vector<std::string>& copper);

}  // namespace chudware::ecad::kicad
