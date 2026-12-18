// core/cam/kinematics.h — rotary-axis kinematics for 4- and 5-axis machines.
//
// A toolpath carries, per move, the tool-tip point and the tool axis (unit vector
// from the tip toward the spindle) in part/program coordinates. This module turns
// that pose into machine joints — linear X/Y/Z plus one or two rotary angles — for
// the three common machine layouts, and back:
//
//   table_table  both rotaries tilt/turn the part (trunnion A/C, B/C, ...)
//   head_table   the spindle head carries the primary axis, the table the secondary
//   head_head    both rotaries tilt the spindle head (fork/nutating heads)
//
// A machine with one rotary (a 4th axis) leaves `secondary.letter` empty.
// The solver is general: rotary axes may point in any direction and need not
// intersect. Angles are degrees, right-handed about each axis direction.
// OCCT-free.
#pragma once

#include <string>
#include <vector>

#include "cam/model.h"

namespace chudware {
namespace cam {

struct Joints {
    Vec3 xyz{0, 0, 0};  // linear axes (program frame; machine frame when not TCP)
    double a1 = 0;      // primary rotary (deg)
    double a2 = 0;      // secondary rotary (deg); unused on a 4-axis machine
};

struct IkResult {
    bool ok = true;
    std::string error;
    Joints joints;
    bool singular = false;  // one rotary was free (tool along an axis); previous kept
};

// The kinematics a machine actually uses: its explicit `kinematics`, or for a Mill4
// without one, a single table rotary about X/Y/Z named by `rotary_axis` through
// program zero. Mill3/Router/Lathe/heads -> type None.
Kinematics effective_kinematics(const Machine&);
bool has_rotary(const Kinematics&);
inline bool is_five_axis(const Kinematics& k) {
    return k.type != KinematicsType::None && !k.secondary.letter.empty();
}

// Tool axis -> rotary angles (and the linear axes). `tip` and `axis` are in the
// program frame. With `tcp` the linear axes are the tip itself (the controller's
// tool-centre-point mode moves them); otherwise they are the machine positions that
// put the tip there given the rotary pivots and, for head axes, `tool_length`
// (gauge point to tip: head machines without TCP are programmed at the gauge
// point). `prev` picks the solution branch nearest the previous pose and unwinds
// continuous axes; with no `prev` the smallest tilt wins.
IkResult inverse_kinematics(const Kinematics&, const Vec3& tip, const Vec3& axis,
                            const Joints* prev, bool tcp, double tool_length = 0);

// The reverse map: joints -> tool tip and tool axis in the program frame.
void forward_kinematics(const Kinematics&, const Joints&, bool tcp, double tool_length,
                        Vec3& tip, Vec3& axis);

// True when the tool axis is (within ~0.01 deg) the program +Z.
bool axis_is_vertical(const Vec3& axis);
Vec3 normalized(const Vec3&);

// An orthonormal frame: a work plane for 3+2 machining, a hole for 5-axis
// drilling. `x` is made perpendicular to `z`; when the given x is parallel to z,
// the part X (or Y) projected onto the plane is used.
struct Frame {
    Vec3 o{0, 0, 0}, x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
    Vec3 to_local(const Vec3& p) const;
    Vec3 to_world(const Vec3& p) const;
    Vec3 dir_to_local(const Vec3& d) const;
    Vec3 dir_to_world(const Vec3& d) const;
};
Frame make_frame(const Vec3& origin, const Vec3& z_dir, const Vec3& x_hint);
inline Frame frame_from_wcs(const WCS& w) { return make_frame(w.origin, w.z_dir, w.x_dir); }

// Chords (end points) of an arc from `from` to `to` about `center` in the plane
// normal to `normal` (counter-clockwise seen from its tip when `ccw`), each within
// `tol` of the arc; a helical rise along the normal is spread evenly.
std::vector<Vec3> arc_chords(const Vec3& from, const Vec3& to, const Vec3& center, bool ccw,
                             const Vec3& normal, double tol);

// ZXZ Euler angles (deg) of a frame, the G68.2 I/J/K convention: the frame is
// Rz(i)·Rx(j)·Rz(k) applied to the program axes.
void euler_zxz(const Frame&, double& i, double& j, double& k);
Frame frame_from_euler_zxz(const Vec3& origin, double i, double j, double k);

}  // namespace cam
}  // namespace chudware
