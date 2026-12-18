// core/cam/cut/nest.h — true-shape nesting of flat parts on sheets for laser /
// plasma / waterjet cutting, plus the contour classification the cut generator
// shares. OCCT-free; the no-fit polygons are Clipper2 Minkowski sums (BSL-1.0).
#pragma once

#include <string>
#include <vector>

#include "cam/model.h"

namespace chudware::cam::cut {

// ── contour classification ───────────────────────────────────────────────────
// A closed contour has a non-trivial area; an open one is a cut or mark line.
// depth counts the closed contours that contain this one; parent is the
// innermost of them (-1 at top level). Even-depth closed contours bound
// material on their inside (part outlines), odd-depth ones are holes.
struct ContourInfo {
    bool closed = false;
    int depth = 0;
    int parent = -1;
    double area = 0;  // |area| for closed contours, 0 for open ones
};

bool contour_is_closed(const Path2&);
// Drop a repeated closing vertex so closed loops are stored once around.
Path2 strip_closing_point(const Path2&);
// Entries from first_open on are open lines whatever their shape; earlier entries
// are closed when contour_is_closed says so.
std::vector<ContourInfo> classify_contours(const std::vector<Path2>&,
                                           size_t first_open = static_cast<size_t>(-1));

// ── nesting ──────────────────────────────────────────────────────────────────
struct NestPart {
    std::string id;
    std::vector<Path2> contours;    // closed loops: one outline and its holes
    std::vector<Path2> open_paths;  // open cut / mark lines that travel with the part
    int quantity = 1;
    double rotation_step_deg = -1;  // < 0 inherits NestOptions
    int allow_mirror = -1;          // -1 inherits, 0 no, 1 yes
};

struct NestSheet {
    std::string id;
    Path2 outline;                  // usable sheet boundary (a rectangle or a remnant)
    std::vector<Path2> exclusions;  // defects / clamps nothing may overlap
    int quantity = 1;
};

struct NestOptions {
    double spacing = 0;             // minimum gap between parts (mm); >= kerf
    double margin = 0;              // minimum gap between parts and the sheet edge (mm)
    double rotation_step_deg = 90;  // 0 = no rotation; 90 = 0/90/180/270 ...
    bool allow_mirror = false;
    bool part_in_part = true;       // small parts may go inside the holes of larger ones
    double tolerance = 0.05;        // outline simplification for placement (mm)
};

struct NestPlacement {
    std::string part_id;
    int instance = 0;               // 0-based copy number of the part
    int sheet = 0;                  // index into NestResult::sheets
    double rotation_deg = 0;
    bool mirrored = false;          // x -> -x applied before the rotation
    Vec2 translation;               // p' = R(rotation) * M * p + translation
    std::vector<Path2> contours;    // transformed: outline CCW, then holes CW
    std::vector<Path2> open_paths;  // transformed open lines
};

struct NestSheetReport {
    int index = 0;
    std::string sheet_id;
    double sheet_area = 0;
    double parts_area = 0;
    double utilization = 0;         // parts_area / sheet_area
    Vec2 used_min, used_max;        // bounding box of the placed parts
    double remnant_x = 0;           // remnant starts here (used_max.x + spacing)
    double remnant_area = 0;
    std::vector<Path2> remnant;     // reusable sheet right of remnant_x
    std::vector<int> placements;    // indices into NestResult::placements
};

struct NestUnplaced {
    std::string part_id;
    int count = 0;
    std::string reason;             // nest_part_larger_than_sheet | nest_sheets_exhausted
};

struct NestResult {
    bool ok = true;
    std::string reason;             // refusal code when !ok
    std::vector<NestPlacement> placements;
    std::vector<NestSheetReport> sheets;
    std::vector<NestUnplaced> unplaced;
    std::vector<std::string> warnings;
};

// Split a plain list of closed contours into parts: every even-depth contour is an
// outline and its direct children are its holes. Open lines go with the innermost
// outline containing them. Refuses (empty result + error) open lines outside every
// outline and lists without any closed contour.
std::vector<NestPart> parts_from_contours(const std::vector<Path2>& contours,
                                          const std::vector<Path2>& open_paths,
                                          std::string* error);

NestResult nest(const std::vector<NestPart>&, const std::vector<NestSheet>&, const NestOptions&);

// JSON request/response for the cam_nest RPC (contracts/cam.md §10). Throws
// std::invalid_argument for malformed requests.
json nest_request(const json& params);

}  // namespace chudware::cam::cut
