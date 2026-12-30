// Exact 3-axis finishing (OpenCAMLib through cam/ocl_bridge) against the sampled
// height field it replaces, on sphere and torus meshes with known answers; and the
// Boost.Polygon medial axis behind V-carve and adaptive entry.
//
// Every 3D check measures against two references: the analytic tool position on the
// true surface (accuracy) and the true distance from the tool to the triangle mesh it
// was given (gouge). Timings are printed with MESSAGE for the record.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>

#include "cam/geometry.h"
#include "cam/heightfield.h"
#include "cam/medial_axis.h"
#include "cam/ocl_bridge.h"
#include "cam/operations.h"
#include "cam/stock_sim.h"

using namespace chudware::cam;

namespace {

constexpr double kPi = 3.14159265358979323846;

// UV sphere of radius R about the origin; vertices on the sphere, faces inside it.
TriMesh sphere_mesh(double R, int nu = 96, int nv = 48) {
    TriMesh m;
    for (int j = 0; j <= nv; ++j) {
        double v = kPi * j / nv;  // 0 at the north pole
        for (int i = 0; i < nu; ++i) {
            double u = 2 * kPi * i / nu;
            m.verts.push_back({R * std::sin(v) * std::cos(u), R * std::sin(v) * std::sin(u), R * std::cos(v)});
        }
    }
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i) {
            int a = j * nu + i, b = j * nu + (i + 1) % nu;
            int c = (j + 1) * nu + i, d = (j + 1) * nu + (i + 1) % nu;
            m.tris.push_back({a, c, d});
            m.tris.push_back({a, d, b});
        }
    return m;
}

// Torus lying flat: ring radius Rr, tube radius rt, centred at the origin.
TriMesh torus_mesh(double Rr, double rt, int nu = 128, int nv = 48) {
    TriMesh m;
    for (int j = 0; j < nv; ++j) {
        double v = 2 * kPi * j / nv;
        for (int i = 0; i < nu; ++i) {
            double u = 2 * kPi * i / nu;
            double rr = Rr + rt * std::cos(v);
            m.verts.push_back({rr * std::cos(u), rr * std::sin(u), rt * std::sin(v)});
        }
    }
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i) {
            int a = j * nu + i, b = j * nu + (i + 1) % nu;
            int c = ((j + 1) % nv) * nu + i, d = ((j + 1) % nv) * nu + (i + 1) % nu;
            m.tris.push_back({a, b, d});
            m.tris.push_back({a, d, c});
        }
    return m;
}

Vec3 sub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
double dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// Distance from p to triangle abc (closest point by Voronoi region of the triangle).
double point_triangle(const Vec3& p, const Vec3& a, const Vec3& b, const Vec3& c) {
    Vec3 ab = sub(b, a), ac = sub(c, a), ap = sub(p, a);
    double d1 = dot(ab, ap), d2 = dot(ac, ap);
    auto len = [](const Vec3& v) { return std::sqrt(dot(v, v)); };
    auto at = [&](double s, double t) {
        return Vec3{a.x + s * ab.x + t * ac.x, a.y + s * ab.y + t * ac.y, a.z + s * ab.z + t * ac.z};
    };
    if (d1 <= 0 && d2 <= 0) return len(ap);
    Vec3 bp = sub(p, b);
    double d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return len(bp);
    double vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return len(sub(p, at(d1 / (d1 - d3), 0)));
    Vec3 cp = sub(p, c);
    double d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return len(cp);
    double vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return len(sub(p, at(0, d2 / (d2 - d6))));
    double va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
        double w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        Vec3 bc = sub(c, b);
        return len(sub(p, Vec3{b.x + w * bc.x, b.y + w * bc.y, b.z + w * bc.z}));
    }
    double den = 1 / (va + vb + vc);
    return len(sub(p, at(vb * den, vc * den)));
}

double mesh_distance(const TriMesh& m, const Vec3& p) {
    double best = 1e300;
    for (const auto& t : m.tris)
        best = std::min(best, point_triangle(p, m.verts[t[0]], m.verts[t[1]], m.verts[t[2]]));
    return best;
}

// Deepest a ball of radius r centred `r` above each cut point (and the midpoint of each
// cut move) reaches into the mesh: > 0 is a gouge of that depth. Points sit exactly on
// the surface; a straight move between them may cut in by up to the op's chord
// tolerance (Operation::tolerance, 0.01 mm by default), as in any CAM system.
double ball_gouge(const Toolpath& tp, const TriMesh& m, double r, int stride = 1) {
    double worst = -1e300;
    const Vec3* prev = nullptr;
    int k = 0;
    for (const auto& mv : tp.moves) {
        if (mv.kind != MoveKind::Cut) { prev = &mv.to; continue; }
        if (++k % stride == 0) {
            Vec3 c{mv.to.x, mv.to.y, mv.to.z + r};
            double g = r - mesh_distance(m, c);
            worst = std::max(worst, g);
            if (prev) {
                Vec3 mid{(prev->x + mv.to.x) * 0.5, (prev->y + mv.to.y) * 0.5, (prev->z + mv.to.z) * 0.5 + r};
                g = r - mesh_distance(m, mid);
                worst = std::max(worst, g);
            }
        }
        prev = &mv.to;
    }
    return worst;
}

// How far a ball of radius r with its tip at (x, y, z) is from just touching the mesh:
// > 0 cuts into it, < 0 leaves air (or material) between.
double contact_error(const TriMesh& m, double r, double x, double y, double z) {
    return r - mesh_distance(m, {x, y, z + r});
}

// Contact error of every `stride`-th cut point, and of the height field's drop at the
// same XY: {OpenCAMLib max |err|, height field max |err|, height field deepest gouge}.
// Points resting on the floor (nothing under the tool) are skipped.
struct ContactStats { double ocl = 0, hf = 0, hf_gouge = -1e300; int n = 0; };
ContactStats contact_stats(const Toolpath& tp, const TriMesh& m, double r, const HeightField& hf, int stride) {
    ContactStats s;
    int k = 0;
    for (const auto& mv : tp.moves) {
        if (mv.kind != MoveKind::Cut || mv.to.z <= hf.floor() + 1e-6 || ++k % stride) continue;
        ++s.n;
        s.ocl = std::max(s.ocl, std::fabs(contact_error(m, r, mv.to.x, mv.to.y, mv.to.z)));
        double e = contact_error(m, r, mv.to.x, mv.to.y, hf.drop_tool(mv.to.x, mv.to.y, r, r));
        s.hf = std::max(s.hf, std::fabs(e));
        s.hf_gouge = std::max(s.hf_gouge, e);
    }
    return s;
}

OpContext ball_ctx(double dia) {
    OpContext c;
    c.machine.kind = MachineKind::Mill3;
    c.material_id = "aluminum";
    c.tool.number = 1;
    c.tool.type = ToolType::EndmillBall;
    c.tool.diameter = dia;
    c.tool.corner_radius = 0;  // as generated tools carry it: a ball is all corner anyway
    c.tool.flutes = 2;
    return c;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

TEST_CASE("ocl: built in on native desktop builds") {
#ifdef __EMSCRIPTEN__
    CHECK_FALSE(OclSurface::available());
#else
    CHECK(OclSurface::available());
#endif
}

TEST_CASE("ocl: parallel3d on a sphere is exact, gouge-free, and beats the height field") {
    if (!OclSurface::available()) return;
    const double R = 20, r = 3, floor_z = -25;
    TriMesh sphere = sphere_mesh(R);
    OpContext ctx = ball_ctx(2 * r);
    Operation op;
    op.type = OpType::Parallel3D;
    op.heights.top = R + 1; op.heights.bottom = floor_z; op.stepover = 1.5;
    op.geometry["mesh"] = to_json(sphere);
    // The part of the sphere a 3-axis ball can reach from above, inside the equator.
    Region reg;
    reg.outer = {{-15, -15}, {15, -15}, {15, 15}, {-15, 15}};
    op.geometry["regions"] = json::array({to_json(reg)});

    auto t0 = std::chrono::steady_clock::now();
    GenResult res = gen_parallel3d(op, ctx);
    double t_ocl = seconds_since(t0);
    REQUIRE(res.ok);

    // Analytic tip of a ball resting on the true sphere: centre on the R+r sphere.
    auto exact = [&](double x, double y) { return std::sqrt((R + r) * (R + r) - x * x - y * y) - r; };
    // The mesh is inscribed in the sphere: its facets sit at most the sagitta inside.
    const double sagitta = R * (1 - std::cos(kPi / 48));
    double ocl_err = 0;
    std::vector<Vec2> xy;
    for (const auto& m : res.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        ocl_err = std::max(ocl_err, std::fabs(m.to.z - exact(m.to.x, m.to.y)));
        xy.push_back({m.to.x, m.to.y});
    }
    REQUIRE(xy.size() > 100);
    CHECK(ocl_err <= sagitta + 0.011);

    // The old substrate at the same points, at the resolution parallel3d used to pick.
    t0 = std::chrono::steady_clock::now();
    HeightField hf = HeightField::from_mesh(sphere, 0.1, r, floor_z);
    double hf_err = 0;
    for (const Vec2& p : xy) hf_err = std::max(hf_err, std::fabs(hf.drop_tool(p.x, p.y, r, r) - exact(p.x, p.y)));
    double t_hf = seconds_since(t0);
    MESSAGE("sphere parallel3d: " << xy.size() << " cut points; vs the true sphere OpenCAMLib max |dz| "
            << ocl_err << " mm in " << t_ocl << " s, height field 0.1 mm max |dz| " << hf_err
            << " mm in " << t_hf << " s (build + drops)");
    CHECK(ocl_err < hf_err);
    // Against the mesh it was given: OpenCAMLib's tool touches it exactly at every point.
    ContactStats cs = contact_stats(res.path, sphere, r, hf, 3);
    MESSAGE("sphere contact with the mesh over " << cs.n << " points: OpenCAMLib max |err| " << cs.ocl
            << " mm; height field max |err| " << cs.hf << " mm, deepest gouge " << cs.hf_gouge << " mm");
    CHECK(cs.ocl <= 1e-5);
    CHECK(cs.ocl < cs.hf);

    // No point and no move midpoint puts the ball into the mesh.
    CHECK(ball_gouge(res.path, sphere, r, 7) <= op.tolerance + 1e-3);
}

TEST_CASE("ocl: parallel3d on a torus is exact and gouge-free") {
    if (!OclSurface::available()) return;
    const double Rr = 15, rt = 5, r = 2, floor_z = -6;
    TriMesh torus = torus_mesh(Rr, rt);
    OpContext ctx = ball_ctx(2 * r);
    Operation op;
    op.type = OpType::Parallel3D;
    op.heights.top = rt + 1; op.heights.bottom = floor_z; op.stepover = 1.0;
    op.geometry["mesh"] = to_json(torus);
    auto t0 = std::chrono::steady_clock::now();
    GenResult res = gen_parallel3d(op, ctx);
    double t_ocl = seconds_since(t0);
    REQUIRE(res.ok);
    // Ball centre on the offset torus (tube rt + r) where it rests on the top half.
    auto exact = [&](double x, double y) {
        double d = std::hypot(x, y) - Rr;
        double q = (rt + r) * (rt + r) - d * d;
        return q > 0 ? std::sqrt(q) - r : -1e300;
    };
    const double sag_tube = rt * (1 - std::cos(kPi / 48)), sag_ring = (Rr + rt) * (1 - std::cos(kPi / 128));
    double ocl_err = 0, hf_err = 0;
    int on = 0;
    HeightField hf = HeightField::from_mesh(torus, 0.1, r, floor_z);
    for (const auto& m : res.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        double d = std::hypot(m.to.x, m.to.y) - Rr;
        if (std::fabs(d) > rt * 0.9) continue;  // over the tube's top, away from its flanks
        ++on;
        ocl_err = std::max(ocl_err, std::fabs(m.to.z - exact(m.to.x, m.to.y)));
        hf_err = std::max(hf_err, std::fabs(hf.drop_tool(m.to.x, m.to.y, r, r) - exact(m.to.x, m.to.y)));
    }
    REQUIRE(on > 100);
    MESSAGE("torus parallel3d: vs the true torus OpenCAMLib max |dz| " << ocl_err << " mm in " << t_ocl
            << " s; height field 0.1 mm max |dz| " << hf_err << " mm");
    CHECK(ocl_err <= sag_tube + sag_ring + 0.011);
    CHECK(ocl_err < hf_err);
    ContactStats cs = contact_stats(res.path, torus, r, hf, 5);
    MESSAGE("torus contact with the mesh over " << cs.n << " points: OpenCAMLib max |err| " << cs.ocl
            << " mm; height field max |err| " << cs.hf << " mm, deepest gouge " << cs.hf_gouge << " mm");
    CHECK(cs.ocl <= 1e-5);
    CHECK(cs.ocl < cs.hf);
    CHECK(ball_gouge(res.path, torus, r, 11) <= op.tolerance + 1e-3);
}

TEST_CASE("ocl: contour3d waterline loops are exact where a mesh section gouges") {
    if (!OclSurface::available()) return;
    const double R = 20, r = 3;
    TriMesh sphere = sphere_mesh(R);
    OpContext ctx = ball_ctx(2 * r);
    Operation op;
    op.type = OpType::Contour3D;
    op.heights.top = 15; op.heights.bottom = -12; op.stepdown = 9;  // 6, -3, -12
    op.lead_in.type = LeadType::None; op.lead_out.type = LeadType::None;
    op.geometry["mesh"] = to_json(sphere);
    auto t0 = std::chrono::steady_clock::now();
    GenResult res = gen_contour3d(op, ctx);
    double t_ocl = seconds_since(t0);
    REQUIRE(res.ok);
    // The ball centre at z+r sits r outside the sphere's widest section it reaches.
    auto exact_radius = [&](double z) {
        double zc = z + r;
        return zc >= 0 ? std::sqrt((R + r) * (R + r) - zc * zc) : R + r;
    };
    double err = 0;
    int pts = 0;
    for (const auto& m : res.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        ++pts;
        err = std::max(err, std::fabs(std::hypot(m.to.x, m.to.y) - exact_radius(m.to.z)));
    }
    REQUIRE(pts > 100);
    MESSAGE("sphere contour3d: " << pts << " cut points, max radial error " << err << " mm in " << t_ocl << " s");
    CHECK(err <= R * (1 - std::cos(kPi / 48)) + 0.02);
    CHECK(ball_gouge(res.path, sphere, r, 5) <= op.tolerance + 1e-3);

    // The mesh-section path the build without OpenCAMLib uses: below the equator its
    // loop at the tip Z is narrower than the sphere higher up the ball, so it gouges.
    auto sec = waterline_sections(sphere, {-12.0}, 0.01);
    REQUIRE(!sec[0].empty());
    Region reg;
    reg.outer = geo::ensure_ccw(sec[0][0]);
    auto offs = geo::offset_region(reg, r);
    REQUIRE(!offs.empty());
    double section_gouge = 0;
    for (const Vec2& p : offs[0].outer)
        section_gouge = std::max(section_gouge, r - mesh_distance(sphere, {p.x, p.y, -12.0 + r}));
    MESSAGE("mesh-section loop at z=-12 gouges " << section_gouge << " mm");
    CHECK(section_gouge > 0.5);
}

TEST_CASE("ocl: a ball mill touches the part at every point of a waterline") {
    if (!OclSurface::available()) return;
    // Random piles of overlapping spheroids. The mill is a ball with a shank going up from it,
    // so it touches the part where the ray up from the ball's centre passes `r` from the mesh.
    std::mt19937 rng(5);
    auto pick = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    int points = 0;
    double worst = 0;
    for (int n = 0; n < 60; ++n) {
        TriMesh m;
        for (int k = 0, parts = 1 + n % 5; k < parts; ++k) {
            const TriMesh one = sphere_mesh(pick(1, 9), 6 + n % 13, 4 + n % 7);
            const Vec3 at{pick(-15, 15), pick(-15, 15), 0};
            const double sx = pick(0.4, 2), sz = pick(0.3, 2);
            const int base = static_cast<int>(m.verts.size());
            for (const Vec3& v : one.verts) m.verts.push_back({v.x * sx + at.x, v.y + at.y, v.z * sz});
            for (const auto& t : one.tris) m.tris.push_back({t[0] + base, t[1] + base, t[2] + base});
        }
        const Tool tool = ball_ctx(pick(1, 6)).tool;
        const double z = pick(-8, 8), r = tool.diameter * 0.5;
        for (const Path2& loop : OclSurface::make(m, tool)->waterline(z, pick(0.2, 1)))
            for (size_t i = 0; i < loop.size(); i += 1 + loop.size() / 12) {
                const Vec3 centre{loop[i].x, loop[i].y, z + r};
                double nearest = 1e300;
                for (const auto& t : m.tris) {
                    const Vec3 &a = m.verts[t[0]], &b = m.verts[t[1]], &c = m.verts[t[2]];
                    auto from = [&](double up) {
                        return point_triangle({centre.x, centre.y, centre.z + up}, a, b, c);
                    };
                    double lo = 0, hi = std::max(0.0, std::max({a.z, b.z, c.z}) - centre.z);
                    while (hi - lo > 1e-9) {
                        const double p = lo + (hi - lo) * 0.382, q = lo + (hi - lo) * 0.618;
                        (from(p) < from(q) ? hi : lo) = from(p) < from(q) ? q : p;
                    }
                    nearest = std::min(nearest, from(lo));
                }
                ++points;
                worst = std::max(worst, std::fabs(nearest - r));
            }
    }
    CHECK(points > 500);
    CHECK(worst < 1e-6);
}

TEST_CASE("ocl: a waterline keeps clear of what is higher than the flutes") {
    if (!OclSurface::available()) return;
    // A post of radius 5 under a head of radius 12 whose rim starts 10 mm up.
    TriMesh m;
    const int n = 72;
    const std::vector<Vec2> profile{{0, 0}, {5, 0}, {5, 10}, {12, 10}, {12, 20}, {0, 20}};  // radius, height
    for (const Vec2& p : profile)
        for (int i = 0; i < n; ++i)
            m.verts.push_back({p.x * std::cos(2 * kPi * i / n), p.x * std::sin(2 * kPi * i / n), p.y});
    for (int j = 0; j + 1 < static_cast<int>(profile.size()); ++j)
        for (int i = 0; i < n; ++i) {
            const int a = j * n + i, b = j * n + (i + 1) % n;
            m.tris.push_back({a, b, b + n});
            m.tris.push_back({a, b + n, a + n});
        }
    Tool tool;
    tool.diameter = 6;
    tool.flute_length = 6;
    tool.tip_angle = 90;
    tool.corner_radius = 1;
    for (ToolType type : {ToolType::EndmillFlat, ToolType::EndmillBull, ToolType::EndmillBall, ToolType::VBit})
        for (double stock : {0.0, 0.5}) {
            tool.type = type;
            CAPTURE(static_cast<int>(type));
            CAPTURE(stock);
            const auto surf = OclSurface::make(m, tool, stock);
            REQUIRE(surf);
            const auto loops = surf->waterline(2, 0.3);
            REQUIRE(loops.size() == 1);
            for (const Vec2& p : loops[0]) {
                const double rho = std::hypot(p.x, p.y);
                CHECK(rho >= 12 * std::cos(kPi / n) + 3 + stock - 1e-6);
                CHECK(rho <= 12 + 3 + stock + 1e-6);
            }
        }
}

TEST_CASE("ocl: waterline loops start at the same point and come in the same order every time") {
    if (!OclSurface::available()) return;
    TriMesh posts;
    for (Vec2 at : {Vec2{30, 0}, Vec2{0, 30}, Vec2{-30, 0}, Vec2{0, -30}, Vec2{0, 0}}) {
        const TriMesh one = sphere_mesh(8, 24, 12);
        const int first = static_cast<int>(posts.verts.size());
        for (const Vec3& v : one.verts) posts.verts.push_back({v.x + at.x, v.y + at.y, v.z});
        for (const auto& t : one.tris) posts.tris.push_back({t[0] + first, t[1] + first, t[2] + first});
    }
    auto surf = OclSurface::make(posts, ball_ctx(6).tool);
    REQUIRE(surf);
    const auto before = [](const Vec2& a, const Vec2& b) { return a.x != b.x ? a.x < b.x : a.y < b.y; };
    const std::vector<Path2> loops = surf->waterline(0.0, 0.5);
    REQUIRE(loops.size() == 5);
    for (size_t i = 0; i < loops.size(); ++i) {
        CHECK(!std::any_of(loops[i].begin(), loops[i].end(),
                           [&](const Vec2& p) { return before(p, loops[i][0]); }));
        if (i) CHECK(before(loops[i - 1][0], loops[i][0]));
    }
}

TEST_CASE("ocl: radial, spiral and scallop finishes stay on a sphere") {
    if (!OclSurface::available()) return;
    const double R = 20, r = 2;
    TriMesh sphere = sphere_mesh(R);
    OpContext ctx = ball_ctx(2 * r);
    for (OpType t : {OpType::Radial3D, OpType::SpiralFinish3D, OpType::Scallop3D}) {
        Operation op;
        op.type = t;
        op.heights.top = R + 1; op.heights.bottom = -25; op.stepover = 2.0;
        op.geometry["mesh"] = to_json(sphere);
        Region reg;
        reg.outer = {{-12, -12}, {12, -12}, {12, 12}, {-12, 12}};
        op.geometry["regions"] = json::array({to_json(reg)});
        auto t0 = std::chrono::steady_clock::now();
        GenResult res = generate(op, ctx);
        double secs = seconds_since(t0);
        REQUIRE(res.ok);
        CHECK(res.path.cut_length > 0);
        double gouge = ball_gouge(res.path, sphere, r, 13);
        MESSAGE(std::string(to_string(t)) << " on the sphere: " << res.path.moves.size() << " moves in " << secs
                << " s, deepest gouge " << gouge << " mm");
        CHECK(gouge <= op.tolerance + 1e-3);
    }
}

TEST_CASE("ocl: stock_to_leave keeps the allowance off the surface") {
    if (!OclSurface::available()) return;
    const double R = 20, r = 3, s = 0.5;
    TriMesh sphere = sphere_mesh(R);
    Tool tool = ball_ctx(2 * r).tool;
    auto plain = OclSurface::make(sphere, tool);
    auto left = OclSurface::make(sphere, tool, s);
    REQUIRE(plain);
    REQUIRE(left);
    std::vector<Vec2> xy{{0, 0}, {5, 3}, {-9, 7}, {12, -4}};
    auto z0 = plain->drop(xy, -30), z1 = left->drop(xy, -30);
    for (size_t i = 0; i < xy.size(); ++i) {
        double rho = std::hypot(xy[i].x, xy[i].y);
        // Centre on the R+r+s sphere, tip r below it.
        CHECK(z1[i] == doctest::Approx(std::sqrt((R + r + s) * (R + r + s) - rho * rho) - r).epsilon(0.002));
        CHECK(z1[i] > z0[i]);
    }
}

TEST_CASE("ocl: a V-bit never drops into a facet steeper than its cone (upstream issue 187)") {
    if (!OclSurface::available()) return;
    // One large plane rising at 70 degrees along +X.
    const double k = std::tan(70 * kPi / 180);
    TriMesh plane;
    plane.verts = {{-20, -20, -20 * k}, {20, -20, 20 * k}, {20, 20, 20 * k}, {-20, 20, -20 * k}};
    plane.tris = {{0, 1, 2}, {0, 2, 3}};
    Tool vbit;
    vbit.type = ToolType::VBit;
    vbit.diameter = 6;
    vbit.tip_angle = 90;  // half-angle 45: the rim is 3 mm above the tip
    auto surf = OclSurface::make(plane, vbit);
    REQUIRE(surf);
    std::vector<Vec2> xy{{0, 0}, {-2, 1}, {3, -4}};
    auto z = surf->drop(xy, -1000);
    for (size_t i = 0; i < xy.size(); ++i) {
        double rim = k * (xy[i].x + 3) - 3;  // the uphill rim point touches
        double tip = k * xy[i].x;            // where a tip contact would put it
        CHECK(z[i] == doctest::Approx(rim).epsilon(1e-9));
        CHECK(z[i] > tip + 1);
    }
}

TEST_CASE("ocl: a V-bit and a tapered ball rest on a sloped edge without cutting into it") {
    if (!OclSurface::available()) return;
    // A roof with steep sides whose ridge climbs along +X, so the tools touch only the ridge.
    for (double m : {0.2, 0.5, 0.9}) {
        CAPTURE(m);
        auto ridge = [&](double x) { return m * x; };
        TriMesh roof;
        roof.verts = {{-40, 0, ridge(-40)}, {40, 0, ridge(40)}, {-40, 1, -200}, {40, 1, -200}, {-40, -1, -200}, {40, -1, -200}};
        roof.tris = {{0, 1, 3}, {0, 3, 2}, {0, 4, 5}, {0, 5, 1}};
        Tool vbit;
        vbit.type = ToolType::VBit;
        vbit.diameter = 10;
        vbit.tip_angle = 90;
        Tool ball;
        ball.type = ToolType::EndmillBall;
        ball.diameter = 2;
        ball.taper_angle = 20;
        ball.shank_diameter = 12;
        const double half = ball.taper_angle * kPi / 180;
        auto vbit_height = [](double r) { return r; };
        auto ball_height = [&](double r) {  // a ball of radius 1 running into its cone
            return r <= std::cos(half) ? 1 - std::sqrt(1 - r * r)
                                       : 1 - std::sin(half) + (r - std::cos(half)) / std::tan(half);
        };
        for (const Vec2& at : {Vec2{0, 0.5}, Vec2{3, -2}, Vec2{-4, 3.5}}) {
            // The tip height at which the tool just touches the ridge.
            double v = -1e300, b = -1e300;
            for (int i = -60000; i <= 60000; ++i) {
                const double dx = i * 1e-4, r = std::hypot(dx, at.y);
                if (r <= 5) v = std::max(v, ridge(at.x + dx) - vbit_height(r));
                if (r <= 6) b = std::max(b, ridge(at.x + dx) - ball_height(r));
            }
            CHECK(OclSurface::make(roof, vbit)->drop({at}, -1000)[0] == doctest::Approx(v).epsilon(1e-6));
            CHECK(OclSurface::make(roof, ball)->drop({at}, -1000)[0] == doctest::Approx(b).epsilon(1e-6));
        }
    }
}

TEST_CASE("medial axis: a rectangle's spine and the largest inscribed circle") {
    Region rect;
    rect.outer = {{-10, -2}, {10, -2}, {10, 2}, {-10, 2}};
    auto axis = medial_axis(rect, 0.1);
    REQUIRE(!axis.empty());
    double rmax = 0;
    for (const auto& b : axis)
        for (size_t i = 0; i < b.points.size(); ++i) {
            const Vec2& p = b.points[i];
            // Each radius is the distance to the nearest side.
            double d = std::min({p.x + 10, 10 - p.x, p.y + 2, 2 - p.y});
            CHECK(b.radius[i] == doctest::Approx(d).epsilon(1e-6));
            rmax = std::max(rmax, b.radius[i]);
        }
    CHECK(rmax == doctest::Approx(2.0));
    // The four corner bisectors and the spine chain into few polylines.
    CHECK(chain_branches(axis).size() <= 3);

    Region ell;  // L-shape with a 10x10 square foot: the roomiest circle sits in the foot
    ell.outer = {{0, 0}, {30, 0}, {30, 10}, {10, 10}, {10, 30}, {0, 30}};
    Vec2 c;
    double rad = 0;
    REQUIRE(max_inscribed_circle(ell, c, rad));
    // Touching both outer walls and the inner corner (10,10): c = 10*sqrt2 / (1 + sqrt2).
    CHECK(rad == doctest::Approx(10 * std::sqrt(2.0) / (1 + std::sqrt(2.0))).epsilon(1e-6));
    CHECK(c.x == doctest::Approx(rad).epsilon(1e-6));
    CHECK(c.y == doctest::Approx(rad).epsilon(1e-6));
    CHECK(geo::point_in_region(c, ell));
}

TEST_CASE("engrave vcarve: depth follows the local width, sharp at the corners") {
    OpContext ctx;
    ctx.machine.kind = MachineKind::Mill3;
    ctx.material_id = "aluminum";
    ctx.tool.type = ToolType::VBit;
    ctx.tool.diameter = 10;
    ctx.tool.tip_angle = 90;  // depth = distance to the wall
    Operation op;
    op.type = OpType::Engrave;
    op.heights.top = 0; op.heights.bottom = -10;
    op.extra["vcarve"] = true;
    Region rect;
    rect.outer = {{-10, -2}, {10, -2}, {10, 2}, {-10, 2}};
    op.geometry["regions"] = json::array({to_json(rect)});
    GenResult r = generate(op, ctx);
    REQUIRE(r.ok);
    double minz = 0;
    for (const auto& m : r.path.moves) {
        if (m.kind != MoveKind::Cut) continue;
        double wall = std::min({m.to.x + 10, 10 - m.to.x, m.to.y + 2, 2 - m.to.y});
        CHECK(m.to.z == doctest::Approx(-wall).epsilon(1e-6));
        minz = std::min(minz, m.to.z);
    }
    CHECK(minz == doctest::Approx(-2.0));
    CHECK(r.warnings.empty());

    // A floor shallower than the stroke needs: capped there, with the pocket2d hint.
    op.heights.bottom = -1;
    GenResult capped = generate(op, ctx);
    REQUIRE(capped.ok);
    CHECK(!capped.warnings.empty());
    double cz = 0;
    for (const auto& m : capped.path.moves) if (m.kind == MoveKind::Cut) cz = std::min(cz, m.to.z);
    CHECK(cz == doctest::Approx(-1.0));

    // A flat endmill cannot V-carve.
    ctx.tool.type = ToolType::EndmillFlat;
    CHECK_FALSE(generate(op, ctx).ok);
}

TEST_CASE("adaptive2d: the helix goes down in the roomiest part of the pocket") {
    OpContext ctx;
    ctx.machine.kind = MachineKind::Mill3;
    ctx.material_id = "aluminum";
    ctx.tool.type = ToolType::EndmillFlat;
    ctx.tool.diameter = 4;
    ctx.tool.number = 1;
    Operation op;
    op.type = OpType::Adaptive2D;
    op.heights.top = 0; op.heights.bottom = -3;
    // An L whose area centroid falls in the narrow arm's corner.
    Region ell;
    ell.outer = {{0, 0}, {40, 0}, {40, 6}, {6, 6}, {6, 40}, {0, 40}};
    op.geometry["regions"] = json::array({to_json(ell)});
    GenResult r = generate(op, ctx);
    REQUIRE(r.ok);
    Vec2 c;
    double room = 0;
    REQUIRE(max_inscribed_circle(ell, c, room));
    // Every move above the floor (the helix) stays inside the pocket with the tool's
    // radius to spare.
    for (const auto& m : r.path.moves) {
        if (m.kind != MoveKind::Cut || m.to.z <= op.heights.bottom + 1e-6) continue;
        double wall = 1e300;
        for (size_t i = 0; i < ell.outer.size(); ++i) {
            const Vec2& a = ell.outer[i];
            const Vec2& b = ell.outer[(i + 1) % ell.outer.size()];
            double vx = b.x - a.x, vy = b.y - a.y;
            double t = std::clamp(((m.to.x - a.x) * vx + (m.to.y - a.y) * vy) / (vx * vx + vy * vy), 0.0, 1.0);
            wall = std::min(wall, std::hypot(m.to.x - (a.x + t * vx), m.to.y - (a.y + t * vy)));
        }
        CHECK(wall >= ctx.tool.diameter * 0.5 - 1e-6);
        // ...and circles the centre of the largest inscribed circle.
        CHECK(std::hypot(m.to.x - c.x, m.to.y - c.y) <= room - ctx.tool.diameter * 0.5 + 1e-6);
    }
}

TEST_CASE("ocl: cam_simulate finds no gouge in an exact sphere finish") {
    if (!OclSurface::available()) return;
    const double R = 20, r = 3;
    TriMesh sphere = sphere_mesh(R, 64, 32);
    OpContext ctx = ball_ctx(2 * r);
    Operation op;
    op.type = OpType::Parallel3D;
    op.id = "finish";
    op.heights.top = R + 1; op.heights.bottom = -2; op.stepover = 1.0;
    op.geometry["mesh"] = to_json(sphere);
    GenResult res = gen_parallel3d(op, ctx);
    REQUIRE(res.ok);
    Setup su;
    su.machine.kind = MachineKind::Mill3;
    su.stock.type = StockType::Box;
    su.stock.min = {-26, -26, -2};
    su.stock.max = {26, 26, R + 1};
    ToolLibrary lib;
    lib.tools = {ctx.tool};
    SimOptions so;
    so.resolution = 0.25;
    SimResult sim = simulate_setup(su, lib, {res.path}, sphere, so);
    REQUIRE(sim.ok);
    CHECK(sim.gouge_evaluated);
    CHECK(sim.gouges == 0);
    MESSAGE("cam_simulate: " << sim.gouge_cells_compared << " cells compared, max gouge "
            << sim.max_gouge_mm << " mm, removed " << sim.removed_volume_mm3 << " mm3");
}
