// core/cam/turn/plan.h - turning geometry shared by the turning generators and the
// lathe post: profile parsing (with arcs), the insert model (orientation, nose radius,
// reach limits), the reachable roughing envelope, the nose-compensated finish path and
// the thread pass plan. OCCT-free; everything is in the XZ half-plane (z axial, r radius).
//
// Generators work in a normalized frame so one algorithm serves OD/ID and turning toward
// or away from the chuck: w is axial with the feed always toward -w, u is radial with the
// tool always on the +u side of the material. Real coordinates: z = sz*w, r = sr*u.
#pragma once

#include <array>
#include <string>
#include <vector>

#include "cam/model.h"

namespace chudware::cam::turn {

struct ZR {
    double z = 0, r = 0;
};
struct WU {
    double w = 0, u = 0;
};

// Profile points [[z, r(, bulge)], ...]. bulge = tan(sweep/4) of the arc from this point to the
// next; positive is counter-clockwise viewed with +Z to the right and +X up. Arcs are flattened
// to chords within `tol`. Returns an empty vector and sets *error on malformed input.
std::vector<ZR> read_profile(const json& points, double tol, std::string* error);

// Turning profiles of a part revolved about Z, from the edges of its Y=0 section (each a
// polyline of (x, z) points; x < 0 is the mirrored half and is ignored). `od` runs from the
// free (max-Z) end - its face included - along the outside to the chuck-side corner, whose
// face is left out; `id` is the bore from the free end (empty for a solid part).
struct TurnedProfiles {
    std::vector<ZR> od, id;
};
TurnedProfiles turned_profiles(const std::vector<std::vector<std::array<double, 2>>>& edges_xz,
                               double tol);

// The insert as the generators see it.
struct Cutter {
    bool internal = false;   // boring/ID: the material is outside the tool
    bool left_hand = false;  // feeds toward +Z (back-turning)
    double nose_r = 0;       // nose radius (Tool::corner_radius)
    double dive_deg = 90;    // steepest descent into the material the trailing edge clears
    double climb_deg = 90;   // steepest rise (from the feed direction) the leading edge clears
    int sz() const { return left_hand ? -1 : 1; }
    int sr() const { return internal ? -1 : 1; }
};
Cutter cutter_for(const Tool&, const Operation&);

inline WU to_norm(const Cutter& c, double z, double r) { return {c.sz() * z, c.sr() * r}; }
inline ZR to_real(const Cutter& c, double w, double u) { return {c.sz() * w, c.sr() * u}; }

// A sampled function of w over cells [w0 + k*h, w0 + (k+1)*h].
struct Envelope {
    double w0 = 0, h = 0.01;
    std::vector<double> v;
    size_t size() const { return v.size(); }
    double lo(size_t k) const { return w0 + k * h; }
    double hi(size_t k) const { return w0 + (k + 1) * h; }
    double mid(size_t k) const { return w0 + (k + 0.5) * h; }
};

// Upper envelope of a normalized polyline, conservative per cell (the cell maximum), over
// [w_lo, w_hi]. Cells past the polyline's w-range continue its end value.
Envelope sample_envelope(const std::vector<WU>& poly, double w_lo, double w_hi, double h);
// Floor for the imaginary tool tip (normalized): the part envelope grown by radial and axial
// stock allowances and by the nose disk, shifted from the nose centre to the tip.
Envelope tip_floor(const Envelope& part, double stl_radial, double stl_axial, double nose_r);
// The floor the insert can actually follow while feeding toward -w: a trailing edge that
// clears `dive_deg` and a leading edge that clears `climb_deg`.
Envelope reach_limited(const Envelope& floor, double dive_deg, double climb_deg);

// Douglas-Peucker simplification of an open polyline, then lifted by `tol` in u so the
// result never dips below the input (used on conservative staircases).
std::vector<WU> simplify_above(const std::vector<WU>&, double tol);
// The staircase of an envelope from cell k_hi down to k_lo (feed order), clamped below at `u_min`.
std::vector<WU> staircase(const Envelope&, size_t k_hi, size_t k_lo, double u_min);

// One element of a finish path in the normalized frame: a line or an arc to `to`.
struct PathNode {
    WU to;
    bool arc = false;
    bool ccw = false;
    WU center;
};
// Offset a normalized polyline (ordered in feed direction) by `offset` toward the tool,
// rolling around convex corners on arcs, then shift by `tip_shift` (the imaginary-tip
// offset from the nose centre, nose radius for CAM compensation, 0 otherwise). Fails with a
// readable reason when a feature is smaller than the offset or the insert cannot follow a
// segment (dive/climb limits).
bool finish_path(const std::vector<WU>& poly, double offset, double tip_shift, const Cutter&,
                 std::vector<PathNode>& out, std::string& error);

// Thread pass plan shared by the generator (long-hand moves) and the post (canned cycles).
struct ThreadPlan {
    bool ok = false;
    std::string error;
    bool internal = false;
    bool left_hand = false;      // cutting toward +Z
    double crest_r = 0;          // OD: major radius; ID: bore (minor) radius, at z_start
    double depth = 0;            // radial thread height
    double pitch = 0, lead = 0;
    int starts = 1;
    double z_start = 0, z_end = 0;   // threaded length, z_start on the approach side
    double approach_z = 0;           // where every pass starts (acceleration run-up)
    double drive_r = 0;              // clearance radius at z_start (the drive line)
    double taper = 0;                // radius change from z_start to z_end
    double first_infeed = 0;
    bool constant_area = true;
    double infeed_angle = 0;         // flank infeed (deg)
    double thread_angle = 60;
    int spring = 1;
    struct Pass {
        double depth = 0;
        double z_shift = 0;          // flank-infeed shift toward the feed direction
        bool spring = false;
    };
    std::vector<Pass> passes;        // for one start
    // radius of the cut at axial position z for a given depth (taper applied)
    double cut_r(double z, double d) const;
    double drive_at(double z) const;
};
ThreadPlan plan_thread(const Operation&, const Stock&);

}  // namespace chudware::cam::turn
