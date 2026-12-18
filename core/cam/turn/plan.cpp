#include "cam/turn/plan.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>

namespace chudware::cam::turn {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kNone = -std::numeric_limits<double>::infinity();

double deg2rad(double d) { return d * kPi / 180.0; }

std::string fmt(const char* f, double a, double b = 0, double c = 0) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), f, a, b, c);
    return buf;
}

}  // namespace

std::vector<ZR> read_profile(const json& points, double tol, std::string* error) {
    std::vector<ZR> out;
    auto fail = [&](const std::string& why) {
        if (error) *error = why;
        return std::vector<ZR>{};
    };
    if (!points.is_array()) return fail("profile must be an array of [z, r] points");
    tol = std::max(1e-4, tol);
    std::vector<std::array<double, 3>> raw;
    for (const auto& p : points) {
        if (!p.is_array() || p.size() < 2 || !p[0].is_number() || !p[1].is_number())
            return fail("profile points must be [z, r] or [z, r, bulge] numbers");
        double z = p[0].get<double>(), r = p[1].get<double>();
        double b = p.size() > 2 && p[2].is_number() ? p[2].get<double>() : 0.0;
        if (!std::isfinite(z) || !std::isfinite(r) || !std::isfinite(b))
            return fail("profile points must be finite");
        if (r < -1e-9) return fail("profile radius must be >= 0 (r is a radius, not a diameter)");
        raw.push_back({z, std::max(0.0, r), b});
    }
    for (size_t i = 0; i < raw.size(); ++i) {
        ZR p{raw[i][0], raw[i][1]};
        if (out.empty() || std::hypot(p.z - out.back().z, p.r - out.back().r) > 1e-9) out.push_back(p);
        const double bulge = raw[i][2];
        if (i + 1 >= raw.size() || std::fabs(bulge) < 1e-12) continue;
        const ZR q{raw[i + 1][0], raw[i + 1][1]};
        const double dz = q.z - p.z, dr = q.r - p.r;
        const double chord = std::hypot(dz, dr);
        if (chord < 1e-9) continue;
        const double sweep = 4.0 * std::atan(bulge);  // signed, + = CCW
        const double half = sweep * 0.5;
        const double radius = std::fabs(chord / (2.0 * std::sin(half)));
        // centre: chord midpoint moved along the chord's left normal by (chord/2)/tan(sweep/2)
        const double off = (chord * 0.5) / std::tan(half);
        const double cz = (p.z + q.z) * 0.5 - dr / chord * off;
        const double cr = (p.r + q.r) * 0.5 + dz / chord * off;
        const double step = 2.0 * std::acos(std::max(-1.0, 1.0 - tol / std::max(radius, tol)));
        const int n = std::max(1, (int)std::ceil(std::fabs(sweep) / std::max(1e-6, step)));
        const double a0 = std::atan2(p.r - cr, p.z - cz);
        for (int k = 1; k < n; ++k) {
            const double a = a0 + sweep * k / n;
            out.push_back({cz + radius * std::cos(a), std::max(0.0, cr + radius * std::sin(a))});
        }
    }
    if (out.size() < 2) return fail("profile needs at least two distinct points");
    return out;
}

TurnedProfiles turned_profiles(const std::vector<std::vector<std::array<double, 2>>>& edges_xz,
                               double tol) {
    // 1. keep the x >= 0 half of every edge, as (z, r) pieces
    std::vector<std::vector<ZR>> pieces;
    for (const auto& e : edges_xz) {
        std::vector<ZR> cur;
        for (size_t i = 0; i < e.size(); ++i) {
            const double x = e[i][0], z = e[i][1];
            if (i > 0) {
                const double px = e[i - 1][0], pz = e[i - 1][1];
                if ((px < 0) != (x < 0) && std::fabs(x - px) > 1e-12) {
                    const double t = -px / (x - px);
                    cur.push_back({pz + t * (z - pz), 0.0});
                    if (x < 0) {
                        if (cur.size() > 1) pieces.push_back(cur);
                        cur.clear();
                    }
                }
            }
            if (x >= 0) cur.push_back({z, x});
        }
        if (cur.size() > 1) pieces.push_back(cur);
    }
    auto close_to = [&](const ZR& a, const ZR& b) { return std::hypot(a.z - b.z, a.r - b.r) <= tol; };
    // 2. chain the pieces end to end
    std::vector<std::vector<ZR>> chains;
    std::vector<char> used(pieces.size(), 0);
    for (size_t s0 = 0; s0 < pieces.size(); ++s0) {
        if (used[s0]) continue;
        used[s0] = 1;
        std::vector<ZR> ch = pieces[s0];
        for (bool grew = true; grew;) {
            grew = false;
            for (size_t j = 0; j < pieces.size(); ++j) {
                if (used[j]) continue;
                const auto& p = pieces[j];
                if (close_to(ch.back(), p.front())) ch.insert(ch.end(), p.begin() + 1, p.end());
                else if (close_to(ch.back(), p.back())) ch.insert(ch.end(), p.rbegin() + 1, p.rend());
                else if (close_to(ch.front(), p.back())) ch.insert(ch.begin(), p.begin(), p.end() - 1);
                else if (close_to(ch.front(), p.front())) ch.insert(ch.begin(), p.rbegin(), p.rend() - 1);
                else continue;
                used[j] = 1;
                grew = true;
            }
        }
        chains.push_back(std::move(ch));
    }
    TurnedProfiles out;
    if (chains.empty()) return out;
    // 3. the part's outline is the chain reaching furthest from the axis
    auto max_r = [](const std::vector<ZR>& c) {
        double m = 0;
        for (const ZR& q : c) m = std::max(m, q.r);
        return m;
    };
    std::vector<ZR> ch = *std::max_element(chains.begin(), chains.end(),
        [&](const auto& a, const auto& b) { return max_r(a) < max_r(b); });
    const bool closed = ch.size() > 3 && close_to(ch.front(), ch.back());
    if (closed) ch.pop_back();
    const long n = (long)ch.size();
    double zmax = ch[0].z, zmin = ch[0].z;
    for (const ZR& q : ch) { zmax = std::max(zmax, q.z); zmin = std::min(zmin, q.z); }
    long a = -1;  // free-end face, innermost point
    for (long i = 0; i < n; ++i)
        if (std::fabs(ch[i].z - zmax) <= tol && (a < 0 || ch[i].r < ch[a].r)) a = i;
    auto step = [&](long i, int dir) -> long {
        long j = i + dir;
        if (closed) return (j + n) % n;
        return j < 0 || j >= n ? -1 : j;
    };
    auto walk = [&](int dir) {
        std::vector<ZR> path{ch[a]};
        for (long i = step(a, dir); i >= 0 && i != a; i = step(i, dir)) {
            path.push_back(ch[i]);
            if (std::fabs(ch[i].z - zmin) <= tol) break;  // the chuck-side corner
        }
        return path;
    };
    long next = step(a, 1), prev = step(a, -1);
    int od_dir = 1;
    if (next < 0 || (prev >= 0 && ch[prev].r > ch[next].r)) od_dir = -1;
    out.od = walk(od_dir);
    if (ch[a].r > tol && step(a, -od_dir) >= 0) out.id = walk(-od_dir);
    return out;
}

Cutter cutter_for(const Tool& tool, const Operation& op) {
    Cutter c;
    c.internal = op.id_op;
    c.left_hand = op.back_turn;
    c.nose_r = std::max(0.0, tool.corner_radius);
    if (tool.type == ToolType::GroovingTool || tool.type == ToolType::PartingTool) {
        c.dive_deg = 90;
        c.climb_deg = 90;
        return c;
    }
    const double included = tool.tip_angle > 0 ? tool.tip_angle : 80.0;  // C-style insert
    const double lead = tool.lead_angle > 0 ? tool.lead_angle : 95.0;
    // The trailing edge sits (180 - lead - included) above the surface just cut; a steeper
    // descent would drag it through finished material.
    c.dive_deg = std::max(0.0, std::min(90.0, 180.0 - lead - included));
    c.climb_deg = std::max(0.0, std::min(180.0, lead));
    return c;
}

Envelope sample_envelope(const std::vector<WU>& poly, double w_lo, double w_hi, double h) {
    Envelope e;
    e.h = h;
    e.w0 = w_lo;
    const size_t n = (size_t)std::max(1.0, std::ceil((w_hi - w_lo) / h - 1e-9));
    e.v.assign(n, kNone);
    auto touch = [&](double wa, double ua, double wb, double ub) {
        if (wa > wb) { std::swap(wa, wb); std::swap(ua, ub); }
        long k0 = (long)std::floor((wa - e.w0) / h);
        long k1 = (long)std::floor((wb - e.w0) / h);
        // a point exactly on a cell edge belongs to both neighbours
        if (k0 > 0 && std::fabs(e.lo((size_t)k0) - wa) < 1e-12) --k0;
        for (long k = std::max(0L, k0); k <= std::min((long)n - 1, k1); ++k) {
            double lo = std::max(wa, e.lo((size_t)k)), hi = std::min(wb, e.hi((size_t)k));
            double val;
            if (wb - wa < 1e-12) {
                val = std::max(ua, ub);
            } else {
                double t0 = (lo - wa) / (wb - wa), t1 = (hi - wa) / (wb - wa);
                val = std::max(ua + (ub - ua) * t0, ua + (ub - ua) * t1);
            }
            e.v[(size_t)k] = std::max(e.v[(size_t)k], val);
        }
    };
    double pw_max = kNone;
    for (size_t i = 0; i + 1 < poly.size(); ++i) {
        touch(poly[i].w, poly[i].u, poly[i + 1].w, poly[i + 1].u);
        pw_max = std::max({pw_max, poly[i].w, poly[i + 1].w});
    }
    // continue the end value past the polyline's w-range (the free end side)
    double last = kNone;
    for (size_t k = 0; k < n; ++k) {
        if (e.v[k] != kNone) last = e.v[k];
        else if (e.lo(k) >= pw_max - 1e-12) e.v[k] = last;
    }
    return e;
}

Envelope tip_floor(const Envelope& part, double stl_radial, double stl_axial, double nose_r) {
    const size_t n = part.size();
    const double h = part.h;
    Envelope a = part;
    const long m = stl_axial > 0 ? (long)std::ceil(stl_axial / h - 1e-9) : 0;
    for (size_t k = 0; k < n; ++k) {
        double best = kNone;
        for (long j = (long)k - m; j <= (long)k + m; ++j) {
            const size_t jj = (size_t)std::max(0L, std::min((long)n - 1, j));
            best = std::max(best, part.v[jj]);
        }
        a.v[k] = best == kNone ? kNone : best + stl_radial;
    }
    if (nose_r <= 0) return a;
    Envelope g = a;
    const double R = nose_r;
    for (size_t k = 0; k < n; ++k) {
        // nose centre for a tip in cell k lies in [lo(k)+R, hi(k)+R]
        const double c_lo = part.lo(k) + R, c_hi = part.hi(k) + R;
        double best = kNone;
        const long j0 = (long)std::floor((c_lo - R - part.w0) / h) - 1;
        const long j1 = (long)std::ceil((c_hi + R - part.w0) / h) + 1;
        for (long j = std::max(0L, j0); j <= j1; ++j) {
            const double jl = part.w0 + j * h, jh = jl + h;
            const double dist = std::max({0.0, jl - c_hi, c_lo - jh});
            if (dist > R) continue;
            const double val = a.v[(size_t)std::min((long)n - 1, j)];
            if (val == kNone) continue;
            best = std::max(best, val + std::sqrt(R * R - dist * dist));
        }
        g.v[k] = best == kNone ? kNone : best - R;
    }
    return g;
}

Envelope reach_limited(const Envelope& floor, double dive_deg, double climb_deg) {
    Envelope r = floor;
    const size_t n = r.size();
    if (dive_deg < 89.9) {
        const double drop = r.h * std::tan(deg2rad(std::max(0.0, dive_deg)));
        for (size_t k = n - 1; k-- > 0;)
            if (r.v[k + 1] != kNone) r.v[k] = std::max(r.v[k], r.v[k + 1] - drop);
    }
    if (climb_deg < 89.9) {
        const double rise = r.h * std::tan(deg2rad(std::max(0.0, climb_deg)));
        for (size_t k = 1; k < n; ++k)
            if (r.v[k - 1] != kNone) r.v[k] = std::max(r.v[k], r.v[k - 1] - rise);
    }
    return r;
}

std::vector<WU> simplify_above(const std::vector<WU>& p, double tol) {
    if (p.size() < 3) {
        std::vector<WU> out = p;
        for (WU& q : out) q.u += tol;
        return out;
    }
    std::vector<char> keep(p.size(), 0);
    keep.front() = keep.back() = 1;
    std::vector<std::pair<size_t, size_t>> stack{{0, p.size() - 1}};
    while (!stack.empty()) {
        auto [a, b] = stack.back();
        stack.pop_back();
        const double dw = p[b].w - p[a].w, du = p[b].u - p[a].u, len = std::hypot(dw, du);
        double worst = -1;
        size_t at = a;
        for (size_t i = a + 1; i < b; ++i) {
            const double d = len < 1e-12 ? std::hypot(p[i].w - p[a].w, p[i].u - p[a].u)
                                         : std::fabs((p[i].w - p[a].w) * du - (p[i].u - p[a].u) * dw) / len;
            if (d > worst) { worst = d; at = i; }
        }
        if (worst > tol) {
            keep[at] = 1;
            stack.push_back({a, at});
            stack.push_back({at, b});
        }
    }
    std::vector<WU> out;
    for (size_t i = 0; i < p.size(); ++i)
        if (keep[i]) out.push_back({p[i].w, p[i].u + tol});
    return out;
}

std::vector<WU> staircase(const Envelope& e, size_t k_hi, size_t k_lo, double u_min) {
    std::vector<WU> out;
    for (size_t k = k_hi + 1; k-- > k_lo;) {
        const double u = std::max(u_min, e.v[k]);
        if (!out.empty() && std::fabs(out.back().u - u) < 1e-12) {
            out.back().w = e.lo(k);
            continue;
        }
        out.push_back({e.hi(k), u});
        out.push_back({e.lo(k), u});
    }
    return out;
}

bool finish_path(const std::vector<WU>& in, double offset, double tip_shift, const Cutter& cut,
                 std::vector<PathNode>& out, std::string& error) {
    out.clear();
    std::vector<WU> p;
    for (const WU& q : in)
        if (p.empty() || std::hypot(q.w - p.back().w, q.u - p.back().u) > 1e-9) p.push_back(q);
    if (p.size() < 2) { error = "profile needs at least two distinct points"; return false; }
    const size_t ns = p.size() - 1;
    std::vector<WU> d(ns), nrm(ns), s(ns), e(ns);
    for (size_t i = 0; i < ns; ++i) {
        const double dw = p[i + 1].w - p[i].w, du = p[i + 1].u - p[i].u, len = std::hypot(dw, du);
        d[i] = {dw / len, du / len};
        // The insert follows the profile in the feed direction; it can dive at most dive_deg
        // and climb at most climb_deg (from the feed direction toward the tool side).
        const double theta = std::atan2(d[i].u, -d[i].w) * 180.0 / kPi;
        if (theta < -cut.dive_deg - 0.5 || theta > cut.climb_deg + 0.5) {
            const double za = cut.sz() * p[i].w, zb = cut.sz() * p[i + 1].w;
            error = fmt("the insert cannot follow the profile between Z%.3f and Z%.3f "
                        "(the segment runs at %.1f deg", za, zb, theta) +
                    fmt("; this insert dives at most %.1f deg and climbs at most %.1f deg). Split "
                        "the profile and cut that part with back_turn, a groove operation or a "
                        "sharper (smaller included angle) insert", cut.dive_deg, cut.climb_deg);
            return false;
        }
        nrm[i] = {d[i].u, -d[i].w};  // tool side (right of the travel direction)
        s[i] = {p[i].w + offset * nrm[i].w, p[i].u + offset * nrm[i].u};
        e[i] = {p[i + 1].w + offset * nrm[i].w, p[i + 1].u + offset * nrm[i].u};
    }
    std::vector<bool> convex(ns, false);
    if (offset > 1e-12) {
        for (size_t i = 1; i < ns; ++i) {
            const double cross = d[i - 1].w * d[i].u - d[i - 1].u * d[i].w;
            if (cross > 1e-9) {
                convex[i] = true;  // the nose rolls around the corner
            } else if (cross < -1e-9) {
                // concave: trim both offset segments at their intersection
                const double den = d[i - 1].w * d[i].u - d[i - 1].u * d[i].w;
                const double t = ((s[i].w - s[i - 1].w) * d[i].u - (s[i].u - s[i - 1].u) * d[i].w) / den;
                WU x{s[i - 1].w + t * d[i - 1].w, s[i - 1].u + t * d[i - 1].u};
                e[i - 1] = x;
                s[i] = x;
            }
        }
        for (size_t i = 0; i < ns; ++i) {
            if ((e[i].w - s[i].w) * d[i].w + (e[i].u - s[i].u) * d[i].u < -1e-9) {
                error = fmt("the profile near Z%.3f has a feature smaller than the nose radius "
                            "plus stock to leave (%.3f mm); the finish pass cannot follow it",
                            cut.sz() * p[i].w, offset);
                return false;
            }
        }
    }
    auto shifted = [&](WU q) { return WU{q.w - tip_shift, q.u - tip_shift}; };
    out.push_back({shifted(s[0]), false, false, {}});
    for (size_t i = 0; i < ns; ++i) {
        if (i > 0 && convex[i]) out.push_back({shifted(s[i]), true, true, shifted(p[i])});
        out.push_back({shifted(e[i]), false, false, {}});
    }
    return true;
}

double ThreadPlan::cut_r(double z, double d) const {
    const double span = z_end - z_start;
    const double t = std::fabs(span) > 1e-12 ? (z - z_start) / span : 0.0;
    const double crest = crest_r + taper * t;
    return internal ? crest + d : crest - d;
}

double ThreadPlan::drive_at(double z) const {
    const double clear = std::fabs(drive_r - crest_r);
    return internal ? cut_r(z, 0) - clear : cut_r(z, 0) + clear;
}

ThreadPlan plan_thread(const Operation& op, const Stock& stock) {
    ThreadPlan t;
    t.internal = op.id_op;
    t.left_hand = op.back_turn;
    auto fail = [&](const std::string& why) {
        t.ok = false;
        t.error = why;
        return t;
    };
    t.pitch = op.thread_pitch;
    if (!(t.pitch > 0)) return fail("turn_thread: thread_pitch must be > 0");
    t.starts = std::max(1, op.thread_starts);
    t.lead = t.pitch * t.starts;
    t.thread_angle = op.thread_angle > 0 ? op.thread_angle : 60.0;
    // ISO/UN 60 deg form: H1 = 0.6134 P external, 0.5413 P internal
    t.depth = op.thread_depth > 0 ? op.thread_depth : (t.internal ? 0.5413 : 0.6134) * t.pitch;

    double z_lo = std::min(op.heights.top, op.heights.bottom);
    double z_hi = std::max(op.heights.top, op.heights.bottom);
    double crest = 0;
    std::string perr;
    if (op.geometry.contains("profile") && !op.geometry["profile"].empty()) {
        auto prof = read_profile(op.geometry["profile"], std::max(1e-3, op.tolerance), &perr);
        if (prof.empty()) return fail("turn_thread: " + perr);
        z_lo = z_hi = prof.front().z;
        crest = t.internal ? 1e300 : 0.0;
        for (const ZR& q : prof) {
            z_lo = std::min(z_lo, q.z);
            z_hi = std::max(z_hi, q.z);
            crest = t.internal ? std::min(crest, q.r) : std::max(crest, q.r);
        }
        // a tapered thread: the profile's radii at its two ends set the taper
        const ZR& a = prof.front().z >= prof.back().z ? prof.front() : prof.back();
        const ZR& b = prof.front().z >= prof.back().z ? prof.back() : prof.front();
        if (op.thread_taper == 0 && std::fabs(a.r - b.r) > 1e-9 && prof.size() == 2) {
            crest = t.left_hand ? b.r : a.r;
            t.taper = t.left_hand ? a.r - b.r : b.r - a.r;
        }
    } else if (!t.internal) {
        crest = stock.radius > 0 ? stock.radius : stock.max.x;
    }
    if (!(crest > 0) || crest > 1e299)
        return fail(t.internal ? "turn_thread: an internal thread needs geometry.profile at the bore (minor) radius"
                               : "turn_thread: needs geometry.profile at the major radius (or a cylinder stock)");
    if (z_hi - z_lo < 1e-6) return fail("turn_thread: the threaded length is zero (profile or heights span)");
    t.crest_r = crest;
    if (op.thread_taper != 0) t.taper = op.thread_taper;
    if (!t.internal && t.depth >= std::min(crest, crest + t.taper))
        return fail("turn_thread: thread depth exceeds the radius");
    t.z_start = t.left_hand ? z_lo : z_hi;
    t.z_end = t.left_hand ? z_hi : z_lo;
    const double clr = op.turn_clearance > 0 ? op.turn_clearance : 1.0;
    const double away = t.left_hand ? -1.0 : 1.0;  // direction from the thread toward the approach
    t.approach_z = t.z_start + away * std::max(clr, 2.0 * t.lead);
    t.drive_r = t.internal ? crest - clr : crest + clr;
    if (t.internal && t.drive_r < 0) t.drive_r = 0;

    t.first_infeed = op.infeed > 0 ? op.infeed : t.depth / 3.0;
    t.constant_area = op.infeed_mode != "constant_depth";
    t.infeed_angle = std::max(0.0, std::min(45.0, op.infeed_angle));
    t.spring = op.finish_passes > 0 ? op.finish_passes : 1;
    int n = op.thread_passes;
    if (n <= 0) {
        n = t.constant_area ? (int)std::ceil(std::pow(t.depth / t.first_infeed, 2) - 1e-9)
                            : (int)std::ceil(t.depth / t.first_infeed - 1e-9);
        n = std::max(1, std::min(n, 200));
    }
    const double tan_a = std::tan(deg2rad(t.infeed_angle));
    for (int i = 1; i <= n; ++i) {
        double dep = i == n ? t.depth
                            : std::min(t.depth, t.constant_area ? t.first_infeed * std::sqrt((double)i)
                                                                : t.first_infeed * i);
        t.passes.push_back({dep, dep * tan_a, false});
    }
    for (int i = 0; i < t.spring; ++i) t.passes.push_back({t.depth, t.depth * tan_a, true});
    t.ok = true;
    return t;
}

}  // namespace chudware::cam::turn
