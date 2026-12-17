// Native board -> 3D (ecad_to_3d without KiCad).
//
// Builds the board as B-rep with OCCT: the Edge.Cuts outline (lines, arcs, circles, cutouts)
// extruded to the stackup thickness with every drilled pad and via hole cut through, plus one
// box body per placed component. A component's box is its F.Fab/B.Fab body outline, else its
// courtyard less the usual 0.25 mm margin, else its pads, at a height read from the footprint
// name (an "H<mm>" / "<w>x<l>x<h>" size, else the package family's typical height). These are
// envelopes for enclosure work and renders, not vendor models; KiCad's STEP export (used when
// KiCad is installed) carries the real 3D models.
#pragma once

#include <string>
#include <vector>

#include <TopoDS_Shape.hxx>
#include <nlohmann/json.hpp>

namespace chudware::ecad {

struct BoardBody {
    std::string name;          // "Board" or the reference designator
    std::string kind;          // "board" | "component"
    double color[3] = {0, 0, 0};
    TopoDS_Shape shape;
};

struct Board3d {
    std::vector<BoardBody> bodies;  // the board first, then components in board order
    nlohmann::json warnings = nlohmann::json::array();
    double thickness = 1.6;
};

// Throws OpError when the board has neither an outline nor any footprint to size one from.
Board3d build_board_3d(const nlohmann::json& board);

// Writes the bodies to `path` as STEP (AP214) with names and colours.
void write_board_step(const Board3d& model, const std::string& path);

}  // namespace chudware::ecad
