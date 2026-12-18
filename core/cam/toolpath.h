// core/cam/toolpath.h — toolpath assembly helpers shared by the operation
// generators: a builder that appends classified moves, multi-depth stepping,
// lead-in/out emission, ramp/helix entry, retract/relink between disjoint loops,
// and holding-tab insertion. OCCT-free.
#pragma once

#include <vector>

#include "cam/model.h"

namespace chudware {
namespace cam {

// Incrementally assembles a Toolpath, tracking the current XYZ so callers append in
// machining order. Emits rapids at the clearance plane between disjoint moves.
class PathBuilder {
public:
    PathBuilder(const Heights& h, double feed, double plunge, double rapid_feed);

    void rapid_to_clearance();                 // retract Z to clearance plane
    void rapid_xy(const Vec2&);                // rapid in XY at clearance Z
    void rapid_to(const Vec3&);
    void plunge_to(double z);                  // feed Z down at plunge feed
    void feed_to(const Vec2&, double z);       // linear cut to (xy,z) at cut feed
    void feed_to(const Vec3&);
    void arc_to(const Vec2& end, const Vec2& center, bool ccw, double z);
    void lead(const Path2& pts, double z, double feed);  // lead-in/out at lead feed
    void dwell(double seconds);
    void set_spindle(int rpm);
    double feed() const { return feed_; }
    void set_feed(double f) { if (f > 0) feed_ = f; }
    void set_mark(bool mark) { mark_ = mark; }     // flag following feed moves as marking

    // Cut a closed loop at depth z, optionally with lead-in/out and tabs. Leads sit on
    // the off-material side: `away_left` says that side is left of the travel direction.
    void cut_loop(const Path2& loop, double z, const Lead& in, const Lead& out,
                  bool away_left, int tab_count, double tab_w, double tab_h,
                  double top_z);

    // Cut an open path at depth z (engrave/raster stroke).
    void cut_open(const Path2& path, double z, bool lead_link);

    // Helical ramp entry into a hole/pocket from top_z down to z at the given XY.
    void helix_entry(const Vec2& center, double radius, double top_z, double z,
                     double ramp_feed, double pitch);
    // Zig-zag ramp entry along a short segment.
    void zigzag_entry(const Vec2& a, const Vec2& b, double top_z, double z,
                      double ramp_feed);

    Vec3 pos() const { return cur_; }
    Toolpath take(int tool_number, const Machine& m);  // finalize + stats

private:
    // cut_loop with the loop already starting where the tool should enter it.
    void cut_loop_from_start(const Path2& loop, double z, const Lead& in, const Lead& out,
                             bool away_left, int tab_count, double tab_w, double tab_h,
                             double top_z);

    Toolpath tp_;
    Heights h_;
    double feed_, plunge_, rapid_;
    int rpm_ = 0;
    bool mark_ = false;
    Vec3 cur_{0, 0, 1e9};  // unknown until first move
    bool at_clear_ = false;
};

// Stepped depths from top to bottom, in the operation WCS. An inverted or
// degenerate final height is invalid and must be refused by the generator.
bool valid_depth_levels(double top, double bottom, double stock_to_leave_axial);
std::vector<double> depth_levels(double top, double bottom, double stepdown,
                                 double stock_to_leave_axial);

// ── machining-time model (shared by toolpath stats, post, sim, audit, setup sheet) ──
// Length of one move from `from` (arcs by true sweep, helical arcs including Z).
double move_length(const Move& mv, const Vec3& from);
// Time of one move: rapids at the machine rapid rates, feeds with accel when set.
double move_time_s(const Move& mv, const Vec3& from, const Machine& m);
// Time of one toolpath's moves (no tool change or spindle start).
double path_time_s(const Toolpath& tp, const Machine& m);
// Program time: paths, a tool change per tool switch (the first load included) and,
// when spindle_dwell_s > 0, a spindle spin-up dwell each time the spindle starts or
// changes speed, matching what the post emits.
double program_time_s(const std::vector<Toolpath>& paths, const Machine& m, double spindle_dwell_s);

}  // namespace cam
}  // namespace chudware
