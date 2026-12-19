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
#include <map>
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

// Sub-sheet file texts by path relative to the root file's folder, generic separators
// ("sub/power.kicad_sch"). Used in place of the files on disk.
using SheetTexts = std::map<std::string, std::string>;

// engine/ecad/formats.py::import_kicad_sch — *source* is a filesystem path or
// raw S-expression text (raw when it starts with '('). Returns an aicad.sch/1
// document. Throws std::runtime_error on read/parse failure.
//
// A hierarchical schematic imports whole: every sheet symbol's file is read, recursively,
// relative to the file that holds the symbol, onto its own sheet. A file used by several
// sheet symbols is imported once per instance, each copy with that instance's references
// and the same KiCad uuids; the first instance is the one written back. A missing sub-sheet
// file leaves its sheet empty with a warning. Inline text loads sub-sheets only from
// *sheet_texts*.
nlohmann::json import_kicad_sch(const std::string& source,
                                const SheetTexts* sheet_texts = nullptr);

// Assign missing KiCad v4 UUIDs in-place before saving. Writers never mutate
// the document or invent identities.
void assign_uuids(nlohmann::json& doc);
// The root file of a schematic: the root sheet's content and its sheet symbols.
std::string write_kicad_sch(const nlohmann::json& sch);
// Every file of a schematic, the root first ("" path), then each sub-sheet file by its
// path relative to the root file's folder. Throws when a later instance of a shared sheet
// file was edited apart from the first, since one file cannot hold both.
struct SheetFile {
    std::string path;
    std::string text;
};
std::vector<SheetFile> write_kicad_sch_files(const nlohmann::json& sch);
// The sub-sheet files a schematic is saved to, relative to the root file's folder.
std::vector<std::string> schematic_sheet_files(const nlohmann::json& sch);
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
