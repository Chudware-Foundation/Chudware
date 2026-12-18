// core/cam/kinematics.cpp — inverse/forward kinematics for rotary machines.
//
// Every layout reduces to two primitive solves on unit vectors:
//   solve_component: the angles that turn u about s so its component along p is k
//                    (rotation about p preserves that component, so this fixes the
//                    inner angle), and
//   angle_about:     the angle about p that carries one vector onto another.
// Each candidate is checked by forward kinematics, so a wrong branch is never used.
#include "cam/kinematics.h"

#include <algorithm>
#include <cmath>

namespace chudware {
namespace cam {

namespace {

constexpr double kDeg = 180.0 / M_PI;

double dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(const Vec3& a, const Vec3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
Vec3 add(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 scale(const Vec3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }

// Rodrigues rotation of v about unit axis k by `deg` degrees.
Vec3 rot(const Vec3& v, const Vec3& k, double deg) {
    const double t = deg / kDeg, c = std::cos(t), s = std::sin(t);
    const Vec3 kxv = cross(k, v);
    const double kv = dot(k, v);
    return {v.x * c + kxv.x * s + k.x * kv * (1 - c), v.y * c + kxv.y * s + k.y * kv * (1 - c),
            v.z * c + kxv.z * s + k.z * kv * (1 - c)};
}
// Rotate point p about the line through `pt` along unit `dir`.
Vec3 rot_line(const Vec3& p, const Vec3& pt, const Vec3& dir, double deg) {
    return add(rot(sub(p, pt), dir, deg), pt);
}

const Vec3 kZ{0, 0, 1};

// Angle (deg) about unit p that turns `from` onto `to` (their components across p).
// Returns false when either has no component across p.
bool angle_about(const Vec3& from, const Vec3& to, const Vec3& p, double& deg) {
    const Vec3 f = sub(from, scale(p, dot(from, p)));
    const Vec3 t = sub(to, scale(p, dot(to, p)));
    if (dot(f, f) < 1e-18 || dot(t, t) < 1e-18) return false;
    deg = std::atan2(dot(p, cross(f, t)), dot(f, t)) * kDeg;
    return true;
}

// Angles (deg) θ with (rot(u, s, θ))·p == k. `free` = every θ works.
std::vector<double> solve_component(const Vec3& u, const Vec3& s, const Vec3& p, double k,
                                    bool& free, bool& reachable) {
    free = false;
    reachable = true;
    const Vec3 par = scale(s, dot(u, s));
    const Vec3 perp = sub(u, par);
    const double A = dot(perp, p);
    const double B = dot(cross(s, u), p);
    const double C = k - dot(par, p);
    const double R = std::hypot(A, B);
    if (R < 1e-9) {
        if (std::fabs(C) < 1e-7) free = true;
        else reachable = false;
        return {};
    }
    double q = C / R;
    if (std::fabs(q) > 1 + 1e-7) { reachable = false; return {}; }
    q = std::max(-1.0, std::min(1.0, q));
    const double phi = std::atan2(B, A), d = std::acos(q);
    if (d < 1e-9) return {phi * kDeg};
    return {(phi + d) * kDeg, (phi - d) * kDeg};
}

double wrap180(double a) {
    a = std::fmod(a, 360.0);
    if (a > 180) a -= 360;
    if (a <= -180) a += 360;
    return a;
}

// The angle equivalent to `a` (mod 360) nearest `ref` within the axis limits.
bool place_angle(const RotaryAxis& ax, double a, double ref, double& out) {
    const double base = ref + wrap180(a - ref);
    if (ax.continuous) { out = base; return true; }
    bool found = false;
    for (int k = -2; k <= 2; ++k) {
        const double c = base + 360.0 * k;
        if (c < ax.min_deg - 1e-9 || c > ax.max_deg + 1e-9) continue;
        if (!found || std::fabs(c - ref) < std::fabs(out - ref)) { out = c; found = true; }
    }
    return found;
}

Vec3 axis_from_angles(const Kinematics& k, double a1, double a2) {
    const bool two = !k.secondary.letter.empty();
    const Vec3& p = k.primary.direction;
    const Vec3& s = k.secondary.direction;
    switch (k.type) {
        case KinematicsType::TableTable:
            return two ? rot(rot(kZ, p, -a1), s, -a2) : rot(kZ, p, -a1);
        case KinematicsType::HeadHead:
            return two ? rot(rot(kZ, s, a2), p, a1) : rot(kZ, p, a1);
        case KinematicsType::HeadTable:
            return two ? rot(rot(kZ, p, a1), s, -a2) : rot(kZ, p, a1);
        case KinematicsType::None: break;
    }
    return kZ;
}

// Tip relative to the head's controlled (gauge) point after the head rotations.
Vec3 head_tip(const RotaryAxis& outer, double a_outer, const RotaryAxis* inner, double a_inner,
              double tool_length) {
    Vec3 t{0, 0, -tool_length};
    if (inner) t = rot_line(t, inner->point, inner->direction, a_inner);
    return rot_line(t, outer.point, outer.direction, a_outer);
}

}  // namespace

Vec3 normalized(const Vec3& v) {
    const double n = std::sqrt(dot(v, v));
    return n > 1e-12 ? scale(v, 1.0 / n) : kZ;
}

bool axis_is_vertical(const Vec3& a) {
    return std::hypot(a.x, a.y) < 2e-4 * std::fabs(a.z) && a.z > 0;
}

Vec3 Frame::to_local(const Vec3& p) const { return dir_to_local(sub(p, o)); }
Vec3 Frame::to_world(const Vec3& p) const { return add(o, dir_to_world(p)); }
Vec3 Frame::dir_to_local(const Vec3& d) const { return {dot(d, x), dot(d, y), dot(d, z)}; }
Vec3 Frame::dir_to_world(const Vec3& d) const {
    return add(add(scale(x, d.x), scale(y, d.y)), scale(z, d.z));
}

Frame make_frame(const Vec3& origin, const Vec3& z_dir, const Vec3& x_hint) {
    Frame f;
    f.o = origin;
    f.z = normalized(z_dir);
    for (const Vec3& h : {x_hint, Vec3{1, 0, 0}, Vec3{0, 1, 0}}) {
        const Vec3 x = sub(h, scale(f.z, dot(h, f.z)));
        if (dot(x, x) > 1e-12) { f.x = normalized(x); break; }
    }
    f.y = cross(f.z, f.x);
    return f;
}

void euler_zxz(const Frame& f, double& i, double& j, double& k) {
    // R = [x y z] columns; R = Rz(i) Rx(j) Rz(k)
    j = std::acos(std::max(-1.0, std::min(1.0, f.z.z))) * kDeg;
    if (std::hypot(f.z.x, f.z.y) < 1e-12) {
        i = 0;
        k = std::atan2(f.x.y, f.x.x) * kDeg;
        if (f.z.z < 0) k = -k;
        return;
    }
    i = std::atan2(f.z.x, -f.z.y) * kDeg;
    k = std::atan2(f.x.z, f.y.z) * kDeg;
}

std::vector<Vec3> arc_chords(const Vec3& from, const Vec3& to, const Vec3& center, bool ccw,
                             const Vec3& normal, double tol) {
    const Vec3 n = normalized(normal);
    const Vec3 r0 = sub(from, center), r1 = sub(to, center);
    const double h0 = dot(r0, n), h1 = dot(r1, n);
    const Vec3 p0 = sub(r0, scale(n, h0)), p1 = sub(r1, scale(n, h1));
    const double rad = std::sqrt(dot(p0, p0));
    if (rad < 1e-9) return {to};
    const Vec3 u = scale(p0, 1 / rad), v = cross(n, u);
    double sweep = std::atan2(dot(p1, v), dot(p1, u));
    if (ccw) { if (sweep <= 1e-9) sweep += 2 * M_PI; }
    else { if (sweep >= -1e-9) sweep -= 2 * M_PI; }
    const double step = 2 * std::acos(std::max(0.0, 1 - std::max(tol, 1e-4) / rad));
    const int segs = std::max(1, (int)std::ceil(std::fabs(sweep) / std::max(step, 1e-3)));
    std::vector<Vec3> pts;
    for (int i = 1; i <= segs; ++i) {
        const double t = sweep * i / segs, f = (double)i / segs;
        if (i == segs) { pts.push_back(to); break; }
        pts.push_back(add(center, add(add(scale(u, rad * std::cos(t)), scale(v, rad * std::sin(t))),
                                      scale(n, h0 + (h1 - h0) * f))));
    }
    return pts;
}

Frame frame_from_euler_zxz(const Vec3& origin, double i, double j, double k) {
    // columns of Rz(i)·Rx(j)·Rz(k)
    Frame f;
    f.o = origin;
    f.x = rot(rot(rot({1, 0, 0}, kZ, k), {1, 0, 0}, j), kZ, i);
    f.y = rot(rot(rot({0, 1, 0}, kZ, k), {1, 0, 0}, j), kZ, i);
    f.z = rot(rot(kZ, {1, 0, 0}, j), kZ, i);
    return f;
}

Kinematics effective_kinematics(const Machine& m) {
    Kinematics k = m.kinematics;
    if (k.type == KinematicsType::None && m.kind == MachineKind::Mill4) {
        k.type = KinematicsType::TableTable;
        k.primary.letter = m.rotary_axis.empty() ? "A" : m.rotary_axis;
        const char c = k.primary.letter[0];
        k.primary.direction = c == 'B' ? Vec3{0, 1, 0} : c == 'C' ? Vec3{0, 0, 1} : Vec3{1, 0, 0};
        k.primary.continuous = true;
        k.secondary = RotaryAxis{};
    }
    if (k.type == KinematicsType::None) return k;
    k.primary.direction = normalized(k.primary.direction);
    k.secondary.direction = normalized(k.secondary.direction);
    return k;
}

bool has_rotary(const Kinematics& k) {
    return k.type != KinematicsType::None && !k.primary.letter.empty();
}

void forward_kinematics(const Kinematics& k, const Joints& j, bool tcp, double tool_length,
                        Vec3& tip, Vec3& axis) {
    axis = axis_from_angles(k, j.a1, j.a2);
    if (tcp || !has_rotary(k)) { tip = j.xyz; return; }
    const bool two = !k.secondary.letter.empty();
    const RotaryAxis& p = k.primary;
    const RotaryAxis& s = k.secondary;
    switch (k.type) {
        case KinematicsType::TableTable:
            tip = rot_line(j.xyz, p.point, p.direction, -j.a1);
            if (two) tip = rot_line(tip, s.point, s.direction, -j.a2);
            return;
        case KinematicsType::HeadHead:
            tip = add(j.xyz, head_tip(p, j.a1, two ? &s : nullptr, j.a2, tool_length));
            return;
        case KinematicsType::HeadTable: {
            const Vec3 moved = add(j.xyz, head_tip(p, j.a1, nullptr, 0, tool_length));
            tip = two ? rot_line(moved, s.point, s.direction, -j.a2) : moved;
            return;
        }
        case KinematicsType::None: break;
    }
    tip = j.xyz;
}

IkResult inverse_kinematics(const Kinematics& k, const Vec3& tip, const Vec3& axisIn,
                            const Joints* prev, bool tcp, double tool_length) {
    IkResult r;
    if (!has_rotary(k)) {
        r.joints.xyz = tip;
        if (!axis_is_vertical(normalized(axisIn))) {
            r.ok = false;
            r.error = "the machine has no rotary axes to tilt the tool";
        }
        return r;
    }
    const Vec3 v = normalized(axisIn);
    const bool two = !k.secondary.letter.empty();
    const Vec3& p = k.primary.direction;
    const Vec3& s = k.secondary.direction;
    const double ref1 = prev ? prev->a1 : 0, ref2 = prev ? prev->a2 : 0;

    // Raw candidate (a1, a2) pairs in degrees; a free angle takes its reference value.
    std::vector<std::pair<double, double>> raw;
    bool free = false, reachable = true;
    if (!two) {
        // one rotary: it alone must carry the axis (table: v -> Z, head: Z -> v)
        const bool head = k.type == KinematicsType::HeadHead || k.type == KinematicsType::HeadTable;
        const Vec3 from = head ? kZ : v, to = head ? v : kZ;
        double a = ref1;
        if (std::fabs(dot(from, p) - dot(to, p)) > 1e-6) reachable = false;
        else if (!angle_about(from, to, p, a)) { a = ref1; free = true; }
        if (reachable) raw.push_back({a, 0});
    } else if (k.type == KinematicsType::TableTable) {
        auto a2s = solve_component(v, s, p, dot(kZ, p), free, reachable);
        if (free) a2s = {ref2};
        for (double a2 : a2s) {
            double a1 = ref1;
            if (!angle_about(rot(v, s, a2), kZ, p, a1)) { a1 = ref1; free = true; }
            raw.push_back({a1, a2});
        }
    } else if (k.type == KinematicsType::HeadHead) {
        auto a2s = solve_component(kZ, s, p, dot(v, p), free, reachable);
        if (free) a2s = {ref2};
        for (double a2 : a2s) {
            double a1 = ref1;
            if (!angle_about(rot(kZ, s, a2), v, p, a1)) { a1 = ref1; free = true; }
            raw.push_back({a1, a2});
        }
    } else {  // HeadTable: primary tilts the head, secondary turns the table
        auto a1s = solve_component(kZ, p, s, dot(v, s), free, reachable);
        if (free) a1s = {ref1};
        for (double a1 : a1s) {
            double a2 = ref2;
            if (!angle_about(v, rot(kZ, p, a1), s, a2)) { a2 = ref2; free = true; }
            raw.push_back({a1, a2});
        }
    }
    if (!reachable || raw.empty()) {
        r.ok = false;
        r.error = "tool axis (" + std::to_string(v.x) + ", " + std::to_string(v.y) + ", " +
                  std::to_string(v.z) + ") cannot be reached by the machine's rotary axes";
        return r;
    }
    r.singular = free;

    bool found = false;
    double best = 0;
    std::string limit_error;
    for (const auto& c : raw) {
        double a1 = 0, a2 = 0;
        if (!place_angle(k.primary, c.first, ref1, a1)) {
            limit_error = k.primary.letter + " " + std::to_string(wrap180(c.first)) +
                          " deg is outside its travel";
            continue;
        }
        if (two && !place_angle(k.secondary, c.second, ref2, a2)) {
            limit_error = k.secondary.letter + " " + std::to_string(wrap180(c.second)) +
                          " deg is outside its travel";
            continue;
        }
        if (dot(axis_from_angles(k, a1, a2), v) < 1 - 1e-8) continue;  // wrong branch
        // nearest the previous pose; with none, the smallest tilt
        const double cost = prev ? std::fabs(a1 - ref1) + std::fabs(a2 - ref2)
                                 : std::fabs(a1) + 1e-3 * std::fabs(a2);
        if (!found || cost < best - 1e-9) {
            best = cost;
            r.joints.a1 = a1;
            r.joints.a2 = a2;
            found = true;
        }
    }
    if (!found) {
        r.ok = false;
        r.error = limit_error.empty() ? "no rotary solution reproduces the tool axis"
                                      : "rotary limit: " + limit_error;
        return r;
    }

    if (tcp) { r.joints.xyz = tip; return r; }
    const RotaryAxis& pa = k.primary;
    const RotaryAxis& sa = k.secondary;
    const double a1 = r.joints.a1, a2 = r.joints.a2;
    switch (k.type) {
        case KinematicsType::TableTable: {
            Vec3 x = two ? rot_line(tip, sa.point, sa.direction, a2) : tip;
            r.joints.xyz = rot_line(x, pa.point, pa.direction, a1);
            break;
        }
        case KinematicsType::HeadHead:
            r.joints.xyz = sub(tip, head_tip(pa, a1, two ? &sa : nullptr, a2, tool_length));
            break;
        case KinematicsType::HeadTable: {
            const Vec3 moved = two ? rot_line(tip, sa.point, sa.direction, a2) : tip;
            r.joints.xyz = sub(moved, head_tip(pa, a1, nullptr, 0, tool_length));
            break;
        }
        case KinematicsType::None: r.joints.xyz = tip; break;
    }
    return r;
}

}  // namespace cam
}  // namespace chudware
