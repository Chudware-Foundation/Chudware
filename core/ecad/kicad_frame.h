// The footprint frame: where KiCad's board files and Chudware's documents differ.
//
// A document keeps pads and footprint graphics as the library draws them: front side, not
// rotated (contracts/ecad/pcb_schema.md). A .kicad_pcb keeps child positions relative to the
// footprint but already flipped for the back, and child angles absolute. Every read and write
// of a board footprint converts here, and nowhere else.
#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::ecad::kicad {

// How a footprint sits on the board. The default is the library's own frame.
struct FootprintFrame {
    double angle = 0.0;  // degrees CCW
    bool back = false;
    bool operator==(const FootprintFrame& o) const { return angle == o.angle && back == o.back; }
    bool operator!=(const FootprintFrame& o) const { return !(*this == o); }
};

// generator_version of the boards this version writes. Boards by "chudware" 10.0 may carry
// footprint-local pad angles and are repaired on opening.
inline constexpr const char* kBoardGeneratorVersion = "10.1";

// The frame of a (footprint ...) node in a board file.
FootprintFrame footprint_frame(const nlohmann::json& footprint_node);

// A pad angle as the board file stores it, from its footprint-local angle.
double pad_file_angle(double local, const FootprintFrame& frame);

// Rewrite one footprint child node (pad, property, fp_*) from one frame to another. `layers`
// also moves its layers and text mirroring to the other side when the side changes.
void reframe(nlohmann::json& part, const FootprintFrame& from, const FootprintFrame& to,
             bool layers);

// Swap front and back on a layer name; other layers are returned unchanged.
std::string opposite_layer(const std::string& layer);

// Repair the footprints of a board file written by Chudware before kBoardGeneratorVersion.
// Returns whether anything changed; `warnings` names what could not be confirmed.
bool upgrade_board_file(nlohmann::json& tree, std::vector<std::string>& warnings);

// The same for a pre-KiCad board document (.ecad+, .ecad, .json).
void upgrade_board_document(nlohmann::json& doc, std::vector<std::string>& warnings);

}  // namespace chudware::ecad::kicad
