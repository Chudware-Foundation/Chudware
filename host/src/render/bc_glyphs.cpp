#include "bc_glyphs.h"

#include <algorithm>
#include <cmath>

namespace render {
namespace {

using P = std::array<float, 3>;
constexpr float kTau = 6.2831853f;

P operator+(const P& a, const P& b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
P operator-(const P& a, const P& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
P operator*(const P& a, float s) { return {a[0] * s, a[1] * s, a[2] * s}; }
float dot(const P& a, const P& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
P cross(const P& a, const P& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
float length(const P& a) { return std::sqrt(dot(a, a)); }
P unit(const P& a) {
    const float l = length(a);
    return l > 1e-20f ? a * (1.0f / l) : P{0, 0, 1};
}

struct Frame {
    P u, v, n;
};
// Two directions across `n`; along the world axes where the face allows it.
Frame frameOf(const P& normal) {
    Frame f;
    f.n = unit(normal);
    f.u = unit(cross(f.n, std::fabs(f.n[0]) > 0.9f ? P{0, 1, 0} : P{1, 0, 0}));
    f.v = cross(f.n, f.u);
    return f;
}

void line(BcGeometry& g, const P& a, const P& b) {
    g.segs.insert(g.segs.end(), {a[0], a[1], a[2], b[0], b[1], b[2]});
}
void triangle(BcGeometry& g, const P& a, const P& b, const P& c) {
    g.tris.insert(g.tris.end(), {a[0], a[1], a[2], b[0], b[1], b[2], c[0], c[1], c[2]});
}
void cone(BcGeometry& g, const P& tip, const P& toBase, float height, float radius, int sides = 12) {
    const Frame f = frameOf(toBase);
    const P base = tip + f.n * height;
    P last = base + f.u * radius;
    for (int i = 1; i <= sides; ++i) {
        const float a = kTau * float(i) / float(sides);
        const P next = base + (f.u * std::cos(a) + f.v * std::sin(a)) * radius;
        triangle(g, tip, last, next);
        triangle(g, base, next, last);
        last = next;
    }
}
void ring(BcGeometry& g, const P& c, const P& u, const P& v, float r, int sides) {
    P last = c + u * r;
    for (int i = 1; i <= sides; ++i) {
        const float a = kTau * float(i) / float(sides);
        const P next = c + (u * std::cos(a) + v * std::sin(a)) * r;
        line(g, last, next);
        last = next;
    }
}
// An octahedron.
void diamond(BcGeometry& g, const P& c, float r) {
    const P x{r, 0, 0}, y{0, r, 0}, z{0, 0, r};
    for (float sx : {1.0f, -1.0f})
        for (float sy : {1.0f, -1.0f})
            for (float sz : {1.0f, -1.0f}) triangle(g, c + x * sx, c + y * sy, c + z * sz);
}

float headOf(float len) { return 0.28f * len; }
// Shaft and solid head; the head's point is at tail + dir * len.
void arrow(BcGeometry& g, const P& tail, const P& dir, float len) {
    const float head = headOf(len);
    const P tip = tail + dir * len;
    line(g, tail, tip - dir * head);
    cone(g, tip, dir * -1.0f, head, 0.46f * head);
}
// The same arrow with a hollow head.
void openArrow(BcGeometry& g, const P& tail, const P& dir, float len) {
    const float head = headOf(len);
    const Frame f = frameOf(dir);
    const P tip = tail + dir * len, base = tip - dir * head;
    line(g, tail, tip);
    for (float s : {1.0f, -1.0f}) {
        line(g, tip, base + f.u * (0.5f * head * s));
        line(g, tip, base + f.v * (0.5f * head * s));
    }
}
void doubleArrow(BcGeometry& g, const P& centre, const P& dir, float half) {
    openArrow(g, centre, dir, half);
    openArrow(g, centre, dir * -1.0f, half);
}
void hatch(BcGeometry& g, const P& c, const P& u, const P& down, float r) {
    line(g, c - u * r, c + u * r);
    for (int i = -2; i <= 2; ++i) {
        const P from = c + u * (0.42f * r * float(i));
        line(g, from, from - u * (0.30f * r) + down * (0.42f * r));
    }
}
// A held direction: a pin that points at the surface from a hatched ground.
void pin(BcGeometry& g, const P& at, const P& out, const P& across, float r) {
    cone(g, at + out * (0.12f * r), out, r, 0.34f * r);
    hatch(g, at + out * (1.12f * r), across, out, 0.6f * r);
}
void wave(BcGeometry& g, const P& from, const P& dir, const P& side, float len, float swing,
          float turns) {
    constexpr int kSteps = 20;
    P last = from;
    for (int i = 1; i <= kSteps; ++i) {
        const float t = float(i) / kSteps;
        const P next = from + dir * (len * t) + side * (swing * std::sin(kTau * turns * t));
        line(g, last, next);
        last = next;
    }
}

}  // namespace

BcFamily bcFamily(BcKind kind) {
    switch (kind) {
    case BcKind::Fixed: case BcKind::Roller: case BcKind::Spring: return BcFamily::Support;
    case BcKind::Force: case BcKind::Pressure: case BcKind::Moment: case BcKind::Shake:
        return BcFamily::Load;
    case BcKind::Temperature: return BcFamily::Temperature;
    case BcKind::HeatFlux: case BcKind::HeatPower: return BcFamily::Heat;
    case BcKind::Convection: return BcFamily::Convection;
    case BcKind::Contact: case BcKind::Bond: case BcKind::Bolt: case BcKind::Mass: case BcKind::Sensor:
        return BcFamily::Joint;
    case BcKind::Inlet: return BcFamily::In;
    case BcKind::Outlet: return BcFamily::Out;
    case BcKind::Wall: return BcFamily::Wall;
    case BcKind::Preserve: return BcFamily::Preserve;
    case BcKind::Exclude: return BcFamily::Exclude;
    }
    return BcFamily::Support;
}

void appendMoment(BcGeometry& g, const std::array<float, 3>& c, const std::array<float, 3>& axis,
                  float r) {
    const Frame f = frameOf(axis);
    constexpr int kSteps = 28;
    constexpr float kSweep = 4.7f;
    P last = c + f.u * r;
    for (int i = 1; i <= kSteps; ++i) {
        const float a = kSweep * float(i) / kSteps;
        const P next = c + (f.u * std::cos(a) + f.v * std::sin(a)) * r;
        line(g, last, next);
        last = next;
    }
    const float head = 0.42f * r;
    const P along = f.v * std::cos(kSweep) - f.u * std::sin(kSweep);
    cone(g, last + along * head, along * -1.0f, head, 0.46f * head);
    line(g, c - f.n * (0.35f * r), c + f.n * (0.35f * r));  // the axis it turns about
}

void appendMass(BcGeometry& g, const std::array<float, 3>& c, float r, const std::array<float, 3>& box) {
    diamond(g, c, 0.62f * r);
    ring(g, c, {1, 0, 0}, {0, 1, 0}, r, 20);
    if (!(std::max({box[0], box[1], box[2]}) > 0.0f)) return;
    for (int k = 0; k < 3; ++k)
        for (int corner = 0; corner < 4; ++corner) {
            P from = c;
            from[(k + 1) % 3] += (corner & 1 ? 0.5f : -0.5f) * box[(k + 1) % 3];
            from[(k + 2) % 3] += (corner & 2 ? 0.5f : -0.5f) * box[(k + 2) % 3];
            P to = from;
            from[k] -= 0.5f * box[k], to[k] += 0.5f * box[k];
            line(g, from, to);
        }
}

void appendSensor(BcGeometry& g, const std::array<float, 3>& c, float r) {
    diamond(g, c, 0.4f * r);
    for (const auto& [u, v] : {std::pair{P{1, 0, 0}, P{0, 1, 0}}, {P{1, 0, 0}, P{0, 0, 1}}, {P{0, 1, 0}, P{0, 0, 1}}}) ring(g, c, u, v, r, 20);
}

void appendBolt(BcGeometry& g, const std::array<float, 3>& head, const std::array<float, 3>& nut,
                float d, bool tapped) {
    const P axis = nut - head;
    const float len = length(axis);
    if (!(len > 0.0f)) return;
    const Frame f = frameOf(axis);
    const float across = 0.92f * d;  // half the width of a hexagon head over its corners
    const auto hex = [&](const P& at, float thick) {
        ring(g, at, f.u, f.v, across, 6);
        ring(g, at + f.n * thick, f.u, f.v, across, 6);
        for (int i = 0; i < 6; ++i) {
            const float a = kTau * float(i) / 6.0f;
            const P corner = at + (f.u * std::cos(a) + f.v * std::sin(a)) * across;
            line(g, corner, corner + f.n * thick);
        }
    };
    hex(head, -0.65f * d);
    if (tapped) ring(g, nut, f.u, f.v, 0.5f * d, 20);
    else hex(nut, 0.8f * d);
    for (int i = 0; i < 4; ++i) {
        const float a = kTau * float(i) / 4.0f;
        const P off = (f.u * std::cos(a) + f.v * std::sin(a)) * (0.5f * d);
        line(g, head + off, nut + off);
    }
}

void appendDashes(BcGeometry& g, const std::array<float, 3>& from, const std::array<float, 3>& to,
                  float dash) {
    const float len = length(to - from);
    if (!(len > 0.0f) || !(dash > 0.0f)) return;
    const int n = std::clamp(int(len / (2.0f * dash) + 0.5f), 1, 200);
    const P step = (to - from) * (1.0f / (2.0f * float(n) - 1.0f));
    for (int i = 0; i < n; ++i)
        line(g, from + step * (2.0f * float(i)), from + step * (2.0f * float(i) + 1.0f));
}

void appendBcSign(BcGeometry& g, const BcSign& s, const FaceSample& at, float r, float len) {
    const P p = at.point;
    const Frame f = frameOf(at.normal);
    // An arrow along the surface normal on the open side of the face: its head touches the surface
    // when it goes in, its tail when it goes out.
    const auto start = [&](bool out) { return out ? p : p + f.n * len; };
    const auto way = [&](bool out) { return out ? f.n : f.n * -1.0f; };
    switch (s.kind) {
    case BcKind::Fixed:
        // Pins from both sides in the plane and one from outside, and a square on the surface.
        for (float side : {1.0f, -1.0f}) {
            pin(g, p, f.u * side, f.v, r);
            pin(g, p, f.v * side, f.u, r);
        }
        pin(g, p, f.n, f.u, r);
        for (int i = 0; i < 4; ++i) {
            const float a = kTau * (float(i) + 0.5f) / 4.0f, b = a + kTau / 4.0f;
            line(g, p + (f.u * std::cos(a) + f.v * std::sin(a)) * (0.55f * r),
                 p + (f.u * std::cos(b) + f.v * std::sin(b)) * (0.55f * r));
        }
        return;
    case BcKind::Roller:
        for (int axis = 0; axis < 3; ++axis) {
            P d{};
            d[size_t(axis)] = 1.0f;
            const float facing = dot(d, f.n);
            if (!s.held[size_t(axis)]) {  // free to move: a hollow arrow both ways, off the surface
                doubleArrow(g, p + f.n * (0.18f * r), d, 1.35f * r);
                continue;
            }
            // Held from outside where the direction leaves the face, else from both sides. A cone on
            // three wheels, since the surface may still slide past it.
            for (float side : {1.0f, -1.0f}) {
                if (std::fabs(facing) > 0.3f && side * facing < 0.0f) continue;
                const P out = d * side;
                const Frame w = frameOf(out);
                cone(g, p + out * (0.12f * r), out, 0.8f * r, 0.34f * r);
                for (int i = -1; i <= 1; ++i)
                    ring(g, p + out * (1.06f * r) + w.u * (0.32f * r * float(i)), w.u, w.n,
                         0.14f * r, 10);
                line(g, p + out * (1.22f * r) - w.u * (0.6f * r),
                     p + out * (1.22f * r) + w.u * (0.6f * r));
            }
        }
        return;
    case BcKind::Spring:
        for (int axis = 0; axis < 3; ++axis) {
            P d{};
            d[size_t(axis)] = 1.0f;
            const float facing = dot(d, f.n);
            if (!s.held[size_t(axis)]) {
                doubleArrow(g, p + f.n * (0.18f * r), d, 1.35f * r);
                continue;
            }
            // A coil spring from a hatched ground to the surface, on the same sides as a roller.
            for (float side : {1.0f, -1.0f}) {
                if (std::fabs(facing) > 0.3f && side * facing < 0.0f) continue;
                const P out = d * side;
                const Frame w = frameOf(out);
                constexpr int kTurns = 8;
                P last = p + out * (0.25f * r);
                line(g, p, last);
                for (int i = 0; i < kTurns; ++i) {
                    const P next = p + out * ((0.25f + 0.85f * (float(i) + 0.5f) / kTurns) * r) +
                                   w.u * ((i % 2 ? -0.26f : 0.26f) * r);
                    line(g, last, next);
                    last = next;
                }
                const P end = p + out * (1.1f * r);
                line(g, last, end);
                line(g, end, end + out * (0.2f * r));
                hatch(g, end + out * (0.2f * r), w.u, out, 0.6f * r);
            }
        }
        return;
    case BcKind::Force: {
        const P d = unit(s.vec);
        const bool into = dot(d, f.n) < -0.5f;
        const P tail = into ? p - d * len : p;
        arrow(g, tail, d, len);
        if (s.alternating) arrow(g, into ? p : tail, d * -1.0f, len);
        return;
    }
    case BcKind::Pressure:
        for (bool out : {s.outward, !s.outward}) {
            if (out != s.outward && !s.alternating) break;
            arrow(g, start(out), way(out), len);
        }
        // A plate across the outer end: spread over the area, not a single pull.
        for (int i = 0; i < 4; ++i) {
            const float a = kTau * (float(i) + 0.5f) / 4.0f, b = a + kTau / 4.0f, w = 0.17f * len;
            line(g, p + f.n * len + (f.u * std::cos(a) + f.v * std::sin(a)) * w,
                 p + f.n * len + (f.u * std::cos(b) + f.v * std::sin(b)) * w);
        }
        return;
    case BcKind::Moment: appendMoment(g, p, s.vec, r); return;
    case BcKind::Shake: doubleArrow(g, p, unit(s.vec), len); return;
    case BcKind::Temperature:
        // A ring flat on the face with an equals sign: held at a value.
        ring(g, p, f.u, f.v, r, 16);
        for (float side : {0.3f, -0.3f})
            line(g, p + f.v * (side * r) - f.u * (0.42f * r), p + f.v * (side * r) + f.u * (0.42f * r));
        return;
    case BcKind::HeatFlux:
    case BcKind::HeatPower: {
        const float head = headOf(len);
        const P from = start(s.outward), d = way(s.outward);
        wave(g, from, d, f.u, len - head, 0.11f * len, 2.0f);
        cone(g, from + d * len, d * -1.0f, head, 0.46f * head);
        // A total amount rather than an amount per area carries a ring round its shaft.
        if (s.kind == BcKind::HeatPower) ring(g, from + d * (0.35f * len), f.u, f.v, 0.22f * len, 12);
        return;
    }
    case BcKind::Convection:
        for (int row = 0; row < 3; ++row)
            wave(g, p + f.n * ((0.25f + 0.55f * float(row)) * r) - f.u * (0.85f * r), f.u, f.v,
                 1.7f * r, 0.22f * r, 1.0f);
        return;
    case BcKind::Contact:  // two points that meet: they push but do not hold
        cone(g, p, f.n, 0.8f * r, 0.4f * r);
        cone(g, p, f.n * -1.0f, 0.8f * r, 0.4f * r);
        return;
    case BcKind::Bond:  // two plates stitched together
        for (float side : {0.3f, -0.3f}) ring(g, p + f.n * (side * r), f.u, f.v, 0.7f * r, 4);
        for (int i = 0; i < 4; ++i) {
            const float a = kTau * float(i) / 4.0f;
            const P off = (f.u * std::cos(a) + f.v * std::sin(a)) * (0.7f * r);
            line(g, p + off - f.n * (0.3f * r), p + off + f.n * (0.3f * r));
        }
        return;
    case BcKind::Mass: appendMass(g, p, r); return;
    case BcKind::Sensor: appendSensor(g, p, r); return;
    case BcKind::Inlet: {
        const P d = length(s.vec) > 0.0f ? unit(s.vec) : f.n * -1.0f;
        arrow(g, p - d * len, d, len);
        return;
    }
    case BcKind::Outlet: openArrow(g, p, f.n, len); return;
    case BcKind::Wall: hatch(g, p, f.u, f.n, r); return;
    case BcKind::Preserve: case BcKind::Exclude: {
        // A solid tile stays; a cross is taken away.
        const P a = f.u * (0.6f * r), b = f.v * (0.6f * r);
        const P corner[] = {p + a + b, p - a + b, p - a - b, p + a - b};
        if (s.kind == BcKind::Exclude) {
            line(g, corner[0], corner[2]);
            line(g, corner[1], corner[3]);
            return;
        }
        for (int i = 0; i < 4; ++i) line(g, corner[i], corner[(i + 1) % 4]);
        const P lift = f.n * (0.05f * r);
        triangle(g, corner[0] + lift, corner[1] + lift, corner[2] + lift);
        triangle(g, corner[0] + lift, corner[2] + lift, corner[3] + lift);
        return;
    }
    case BcKind::Bolt: return;
    }
}

void appendBcFace(BcGeometry& g, const BcSign& sign, const FaceSamples& face, float reach,
                  float strength) {
    const float share = 0.4f + 0.6f * std::clamp(strength, 0.0f, 1.0f);
    // Force arrows on one face all go the same way, whatever the slope of each spot.
    BcSign s = sign;
    if (s.kind == BcKind::Force) {
        const P d = unit(s.vec);
        float into = 0.0f;
        for (const FaceSample& at : face.points) into -= dot(at.normal, d);
        const bool push = into > 0.5f * float(face.points.size());
        const float len = reach * share;
        for (const FaceSample& at : face.points) {
            const P tail = push ? at.point - d * len : at.point;
            arrow(g, tail, d, len);
            if (s.alternating) arrow(g, push ? at.point : tail, d * -1.0f, len);
        }
        return;
    }
    for (const FaceSample& at : face.points) {
        // A sign keeps clear of its neighbours and, in a bore, of the far side.
        float size = std::min(0.30f * reach, 0.25f * at.clearance);
        if (face.spacing > 1e-4f) size = std::min(size, 0.40f * face.spacing);
        appendBcSign(g, s, at, size, std::min(reach * share, 0.40f * at.clearance));
    }
}

}  // namespace render
