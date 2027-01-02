// geom/wall_thickness: inscribed-sphere wall thickness on closed box meshes whose answer is
// known exactly. Each case is a way normal rays got printability wrong: edge tapers read
// ~0 at every convex edge, and a thin rib's top face read the rib height.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <random>
#include <utility>

#include "geom/wall_thickness.h"

using chudware::geom::ThicknessMesh;

namespace {

// A closed axis-aligned box: six faces with their own vertices and outward normals (the
// per-face vertex layout of a B-rep tessellation), one tri_group per face.
ThicknessMesh box(float x0, float y0, float z0, float x1, float y1, float z1) {
    ThicknessMesh m;
    const auto quad = [&](const float c[4][3], const float n[3]) {
        const auto base = static_cast<uint32_t>(m.pos.size() / 3);
        for (int k = 0; k < 4; ++k) {
            m.pos.insert(m.pos.end(), c[k], c[k] + 3);
            m.nrm.insert(m.nrm.end(), n, n + 3);
        }
        const uint32_t tri[6] = {0, 1, 2, 0, 2, 3};
        for (const uint32_t t : tri) m.idx.push_back(base + t);
        const auto g = static_cast<uint32_t>(m.tri_group.empty() ? 0 : m.tri_group.back() + 1);
        m.tri_group.push_back(g);
        m.tri_group.push_back(g);
    };
    // Counter-clockwise seen from outside.
    const float bottom[4][3] = {{x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, {x1, y0, z0}};
    const float top[4][3] = {{x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}};
    const float front[4][3] = {{x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}};
    const float back[4][3] = {{x0, y1, z0}, {x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}};
    const float left[4][3] = {{x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}};
    const float right[4][3] = {{x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, {x1, y0, z1}};
    const float nb[3] = {0, 0, -1}, nt[3] = {0, 0, 1}, nf[3] = {0, -1, 0}, nk[3] = {0, 1, 0},
                nl[3] = {-1, 0, 0}, nr[3] = {1, 0, 0};
    quad(bottom, nb);
    quad(top, nt);
    quad(front, nf);
    quad(back, nk);
    quad(left, nl);
    quad(right, nr);
    return m;
}

struct Field {
    ThicknessMesh mesh;
    chudware::geom::ThicknessResult result;
    float lo = 0, hi = 0;
};

// The eval_thickness configuration: refine, then measure every sample against all samples.
Field measure(const ThicknessMesh& base, double spacing, double diag) {
    Field f;
    f.mesh = chudware::geom::refine_mesh(base, spacing);
    chudware::geom::ThicknessOptions opt;
    opt.coverage_radius_mm = std::max(10.0 * spacing, 0.1 * diag);
    opt.coverage_tolerance_mm = 0.1 * spacing;
    f.result = chudware::geom::measure_wall_thickness(f.mesh.pos, f.mesh.nrm, f.mesh.pos,
                                                      f.mesh.nrm, opt);
    const auto& t = f.result.thickness;
    f.lo = *std::min_element(t.begin(), t.end());
    f.hi = *std::max_element(t.begin(), t.end());
    return f;
}

}  // namespace

TEST_CASE("refinement bounds every edge and keeps faces contiguous") {
    const ThicknessMesh m = chudware::geom::refine_mesh(box(0, 0, 0, 40, 30, 2), 0.5);
    for (std::size_t t = 0; t < m.n_tris(); ++t)
        for (int e = 0; e < 3; ++e) {
            const uint32_t a = m.idx[3 * t + e], b = m.idx[3 * t + (e + 1) % 3];
            double d2 = 0;
            for (int k = 0; k < 3; ++k) d2 += std::pow(m.pos[3 * a + k] - m.pos[3 * b + k], 2.0);
            CHECK(std::sqrt(d2) <= 0.5 + 1e-6);
        }
    for (std::size_t t = 1; t < m.n_tris(); ++t) CHECK(m.tri_group[t] >= m.tri_group[t - 1]);
    CHECK(chudware::geom::mesh_area(m) == doctest::Approx(2 * (40 * 30 + 40 * 2 + 30 * 2)));
}

TEST_CASE("a mesh already within the requested spacing keeps its buffers") {
    auto mesh = box(0, 0, 0, 4, 3, 2);
    const auto* points = mesh.pos.data();
    const auto* normals = mesh.nrm.data();
    const auto* triangles = mesh.idx.data();
    double spacing = 0;
    const auto result = chudware::geom::refine_to_budget(std::move(mesh), 6.0, spacing);
    CHECK(result.pos.data() == points);
    CHECK(result.nrm.data() == normals);
    CHECK(result.idx.data() == triangles);
    CHECK(spacing == 6.0);
}

TEST_CASE("automatic spacing keeps the materialized result on long, thin triangles") {
    ThicknessMesh mesh;
    mesh.pos = {0,0,0, 1,0,0, 1,128,0, 0,128,0};
    mesh.nrm = {0,0,1, 0,0,1, 0,0,1, 0,0,1};
    mesh.idx = {0,1,2, 0,2,3};
    mesh.tri_group = {0, 1};
    double spacing = 0;
    const auto refined = chudware::geom::refine_to_budget(mesh, 0, spacing);
    // The original first trial built 551,009 vertices before deciding to retry.
    CHECK(spacing == doctest::Approx(0.11757429052306));
    CHECK(refined.n_verts() == 181361);
    // The number of samples is known by then, so they take no more room than they need.
    CHECK(refined.pos.capacity() < 1.05 * refined.pos.size());
    CHECK(std::is_sorted(refined.tri_group.begin(), refined.tri_group.end()));

    // A span many orders of magnitude longer than the requested interval must
    // stay bounded even when an area-only estimate would allow the subdivision.
    mesh.pos[3] = mesh.pos[6] = 1000000.f;
    mesh.pos[7] = mesh.pos[10] = 1e-8f;
    const auto limited = chudware::geom::refine_to_budget(mesh, 1e-8, spacing);
    CHECK(spacing > 1e-8);
    CHECK(limited.n_verts() <= 1200000);
    CHECK(limited.n_tris() >= mesh.n_tris());
}

// What measure_mesh_thickness stands for: three vertices for every triangle, with its normal, in
// one refined mesh. A corner that repeats the normal its vertex had in the last triangle is left out.
chudware::geom::ThicknessResult expanded(const std::vector<float>& vertices,
                                         const std::vector<uint32_t>& triangles, double spacing,
                                         const Field& at, double& h, std::size_t& samples) {
    ThicknessMesh m;
    std::vector<bool> repeated;
    std::vector<std::vector<float>> last(vertices.size() / 3);
    for (std::size_t t = 0; t + 2 < triangles.size(); t += 3) {
        const float* v[3];
        for (int k = 0; k < 3; ++k) v[k] = &vertices[3 * triangles[t + k]];
        double a[3], b[3];
        for (int k = 0; k < 3; ++k) {
            a[k] = double{v[1][k]} - v[0][k];
            b[k] = double{v[2][k]} - v[0][k];
        }
        const double c[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
        const double length = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
        if (!(length > 0)) continue;
        const std::vector<float> n{float(c[0] / length), float(c[1] / length), float(c[2] / length)};
        for (int k = 0; k < 3; ++k) {
            m.idx.push_back(static_cast<uint32_t>(m.idx.size()));
            m.pos.insert(m.pos.end(), v[k], v[k] + 3);
            m.nrm.insert(m.nrm.end(), n.begin(), n.end());
            repeated.push_back(last[triangles[t + k]] == n);
            last[triangles[t + k]] = n;
        }
        m.tri_group.push_back(0);
    }
    const double area = chudware::geom::mesh_area(m);
    const auto refined = chudware::geom::refine_to_budget(m, spacing, h);
    samples = refined.n_verts();
    std::vector<float> pos, nrm;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (std::size_t i = 0; i < samples; ++i) {
        if (i < repeated.size() && repeated[i]) continue;
        for (int k = 0; k < 3; ++k) {
            pos.push_back(refined.pos[3 * i + k]);
            nrm.push_back(refined.nrm[3 * i + k]);
            lo[k] = std::min(lo[k], pos.back());
            hi[k] = std::max(hi[k], pos.back());
        }
    }
    const double dx = double{hi[0]} - lo[0], dy = double{hi[1]} - lo[1], dz = double{hi[2]} - lo[2];
    const double query_spacing = std::sqrt(area / static_cast<double>(at.mesh.n_verts()));
    chudware::geom::ThicknessOptions options;
    options.coverage_radius_mm = std::max(10.0 * query_spacing, 0.1 * std::sqrt(dx * dx + dy * dy + dz * dz));
    options.coverage_tolerance_mm = 0.1 * std::max(h, query_spacing);
    return chudware::geom::measure_wall_thickness(pos, nrm, at.mesh.pos, at.mesh.nrm, options);
}

TEST_CASE("a raw mesh measures as its triangles with vertices of their own") {
    const auto bits = [](const std::vector<float>& values) {
        std::vector<uint32_t> out(values.size());
        if (!values.empty()) std::memcpy(out.data(), values.data(), 4 * values.size());
        return out;
    };
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> place(0, 30), size(0.5f, 12);
    for (int round = 0; round < 24; ++round) {
        // Boxes that share their corners between faces, some flat, and repeated and turned triangles.
        std::vector<float> vertices;
        std::vector<uint32_t> triangles;
        for (int b = 0; b < 1 + round % 7; ++b) {
            const float x = place(rng), y = place(rng), z = place(rng);
            const auto part = box(x, y, z, x + size(rng), y + size(rng), round % 5 == 4 ? z : z + size(rng));
            std::vector<uint32_t> id(part.n_verts());
            for (std::size_t i = 0; i < id.size(); ++i) {
                std::size_t j = 0;
                while (j < vertices.size() / 3 && !std::equal(&part.pos[3 * i], &part.pos[3 * i] + 3, &vertices[3 * j])) ++j;
                if (j == vertices.size() / 3) vertices.insert(vertices.end(), &part.pos[3 * i], &part.pos[3 * i] + 3);
                id[i] = static_cast<uint32_t>(j);
            }
            for (const uint32_t v : part.idx) triangles.push_back(id[v]);
            for (const int k : {3, 5, 4}) triangles.push_back(id[part.idx[k]]);
        }
        const double spacing = round % 4 == 3 ? 0.0 : 0.4 + 0.3 * (round % 9);
        Field at;
        at.mesh = chudware::geom::refine_mesh(box(1, 1, 1, 25, 25, 20), 5.0);
        double h = 0;
        std::size_t samples = 0;
        const auto want = expanded(vertices, triangles, spacing, at, h, samples);
        const auto got = chudware::geom::measure_mesh_thickness(vertices, triangles, spacing, at.mesh.pos, at.mesh.nrm);
        CHECK(got.spacing == h);
        CHECK(got.n_blockers == samples);
        CHECK(bits(got.field.thickness) == bits(want.thickness));
        CHECK(bits(got.field.opposing_cos) == bits(want.opposing_cos));
        CHECK(bits(got.field.opposite) == bits(want.opposite));
        CHECK(bits(got.field.center) == bits(want.center));
    }
}

TEST_CASE("only the triangles that are too long are replaced, in their place") {
    // A strip of triangles, every seventh of them long.
    ThicknessMesh mesh;
    for (uint32_t t = 0; t < 70; ++t) {
        const float y = 4.0f * t, width = t % 7 == 3 ? 9.0f : 1.0f;
        for (const float x : {0.0f, width, 0.0f}) mesh.pos.insert(mesh.pos.end(), {x, y, 0});
        mesh.pos[mesh.pos.size() - 2] += 1;
        for (int k = 0; k < 3; ++k) {
            mesh.idx.push_back(3 * t + k);
            mesh.nrm.insert(mesh.nrm.end(), {0, 0, 1});
        }
        mesh.tri_group.push_back(100 + t);
    }
    const auto refined = chudware::geom::refine_mesh(mesh, 2.0);
    REQUIRE(refined.n_tris() > mesh.n_tris());
    std::vector<int> pieces(70);
    std::vector<double> area(70);
    for (std::size_t t = 0; t < refined.n_tris(); ++t) {
        if (t) CHECK(refined.tri_group[t] >= refined.tri_group[t - 1]);
        const std::size_t source = refined.tri_group[t] - 100;
        const auto* v = &refined.idx[3 * t];
        const auto p = [&](int k, int axis) { return double{refined.pos[3 * v[k] + axis]}; };
        ++pieces[source];
        area[source] += 0.5 * ((p(1, 0) - p(0, 0)) * (p(2, 1) - p(0, 1)) - (p(1, 1) - p(0, 1)) * (p(2, 0) - p(0, 0)));
        for (int k = 0; k < 3; ++k) CHECK(std::hypot(p(k, 0) - p((k + 1) % 3, 0), p(k, 1) - p((k + 1) % 3, 1)) <= 2.0);
    }
    for (int t = 0; t < 70; ++t) {
        CHECK((pieces[t] > 1) == (t % 7 == 3));
        CHECK(area[t] == doctest::Approx(t % 7 == 3 ? 4.5 : 0.5));
    }
}

TEST_CASE("a plate reads its thickness everywhere, edges and sides included") {
    // Rays read ~0 at every convex edge and the plate's long span on its side faces.
    const Field f = measure(box(0, 0, 0, 40, 30, 2), 0.5, 50.0);
    CHECK(f.lo == doctest::Approx(2.0).epsilon(5e-4));
    CHECK(f.hi == doctest::Approx(2.0).epsilon(5e-4));
    for (const float c : f.result.opposing_cos) CHECK(c < -0.99f);
}

TEST_CASE("a cube has no thin edges") {
    const Field f = measure(box(0, 0, 0, 20, 20, 20), 1.0, 34.6);
    CHECK(f.lo == doctest::Approx(20.0).epsilon(5e-4));
}

TEST_CASE("a thin rib reads its width on the top and end faces, not its height or length") {
    // 0.8 wide, 20 long, 10 tall: the top face's own ball spans the 10 mm height; the side
    // balls that contain it measure the 0.8 mm the printer actually has to lay down.
    const Field f = measure(box(0, 0, 0, 0.8f, 20, 10), 0.25, 22.4);
    CHECK(f.hi == doctest::Approx(0.8).epsilon(1e-3));
    CHECK(f.lo == doctest::Approx(0.8).epsilon(1e-3));
}

TEST_CASE("thin regions group the thin patch and report its extent") {
    const Field f = measure(box(0, 0, 0, 0.8f, 20, 10), 0.25, 22.4);
    const auto areas = chudware::geom::vertex_areas(f.mesh);
    const auto none = chudware::geom::thin_regions(f.mesh, f.result.thickness, areas, 0.5, 0.375);
    CHECK(none.empty());
    const auto all = chudware::geom::thin_regions(f.mesh, f.result.thickness, areas, 1.0, 0.375);
    REQUIRE(all.size() == 1);
    CHECK(all[0].min_thickness == doctest::Approx(0.8).epsilon(1e-3));
    CHECK(all[0].area == doctest::Approx(2 * (0.8 * 20 + 0.8 * 10 + 20 * 10)).epsilon(1e-6));
    CHECK(all[0].groups.size() == 6);
    CHECK(all[0].hi[2] == doctest::Approx(10.0));
}

TEST_CASE("equidistant opposing walls keep their original normal bin priority") {
    // The last two samples have a box closer to the query axis, but the first
    // sample ties the second on distance and belongs to the earlier normal bin.
    const float a = std::sqrt(0.5f);
    const auto result = chudware::geom::measure_wall_thickness(
        {1, 0, -2, -1, 0, -2, 5, 0, -2}, {a, 0, -a, -a, 0, -a, -a, 0, -a},
        {0, 0, 0}, {0, 0, 1}, {});
    REQUIRE(result.opposite.size() == 3);
    CHECK(result.opposite[0] == 1.f);
    CHECK(result.opposite[2] == -2.f);
}

TEST_CASE("many normal directions keep a within-cell tie stable across parallel queries") {
    // Only the first two samples can be inside a ball below z=0. The other
    // directions exercise the combined index, with both skins of a shell.
    std::vector<float> pos{1, 0, -2, -1, 0, -2}, nrm{0, 0, -1, 0, 0, -1};
    for (int i = -4; i <= 4; ++i)
        for (int j = -4; j <= 4; ++j)
            for (float sign : {-1.f, 1.f}) {
                const float d = sign / std::sqrt(float(i * i + j * j + 16));
                pos.insert(pos.end(), {float(i), float(j), 12.f + sign});
                nrm.insert(nrm.end(), {4.f * d, i * d, j * d});
            }
    constexpr int count = 2048;
    std::vector<float> p(3 * count), n(3 * count);
    for (int i = 0; i < count; ++i) n[3 * i + 2] = 1;
    const auto r = chudware::geom::measure_wall_thickness(pos, nrm, p, n, {});
    REQUIRE(r.opposite.size() == p.size());
    for (int i = 0; i < count; ++i) {
        REQUIRE(r.opposite[3 * i] == 1.f);
        REQUIRE(r.thickness[i] == 2.f);
    }
}

TEST_CASE("curved wall pruning keeps a small inward deviation on a translated sphere") {
    using chudware::geom::measure_wall_thickness;
    for (const float shift : {0.f, 50000.f}) {
        std::vector<float> pos, normals;
        for (int i = 0; i < 4096; ++i) {
            const double z = (i + 0.5) / 2048 - 1.0;
            const double r = std::sqrt(1.0 - z * z);
            const float x = static_cast<float>(r * std::cos(i * 2.39996323));
            const float y = static_cast<float>(r * std::sin(i * 2.39996323));
            pos.insert(pos.end(), {shift + 12 * x, 12 * y, static_cast<float>(12 * z)});
            normals.insert(normals.end(), {x, y, static_cast<float>(z)});
        }
        // First contact with the pole gives a ball of radius 12. A sample
        // slightly inside that sphere must shrink it on the next iteration.
        pos.insert(pos.end(), {shift, 0, -12, shift, 0, -11.9375f});
        normals.insert(normals.end(), {0, 0, -1, 0, 0, -1});
        const auto result = measure_wall_thickness(pos, normals, {shift, 0, 12}, {0, 0, 1}, {});
        REQUIRE(result.thickness.size() == 1);
        CHECK(result.thickness.front() == 23.9375f);
        CHECK(result.opposite[2] == -11.9375f);
    }
}

TEST_CASE("incomplete wall normals leave samples unmeasured") {
    using chudware::geom::measure_wall_thickness;
    const std::vector<float> p{0, 0, 0}, n{0, 0, 1};
    CHECK(std::isnan(measure_wall_thickness(p, n, p, {}, {}).thickness.at(0)));
    CHECK(std::isnan(measure_wall_thickness(p, {}, p, n, {}).thickness.at(0)));
    CHECK(std::isnan(measure_wall_thickness(p, {0, 0, 1, 0, 0, 1}, p, n, {}).thickness.at(0)));
}

TEST_CASE("coverage finds the smallest enclosing ball across tree partitions") {
    std::vector<float> p, n, walls, normals;
    for (int i = 0; i < 80; ++i) {
        const float x = i * 0.25f;
        p.insert(p.end(), {x, 0.f, 0.f});
        n.insert(n.end(), {0.f, 0.f, i % 13 ? 1.f : 0.f});
        // Distinct radii keep this brute-force comparison independent of kd-tree
        // traversal order when several neighbours cover the same point.
        walls.insert(walls.end(), {x, 0.f, -1.f - i / 64.f});
        normals.insert(normals.end(), {0.f, 0.f, -1.f});
    }
    chudware::geom::ThicknessOptions opt;
    const auto raw = chudware::geom::measure_wall_thickness(walls, normals, p, n, opt);
    opt.coverage_radius_mm = 1.0;
    opt.coverage_tolerance_mm = 0.25;
    const auto covered = chudware::geom::measure_wall_thickness(walls, normals, p, n, opt);
    // Reference a brute-force pass. Each covered sample takes its covering ball's own value.
    auto expected = raw.thickness;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        double best = std::isfinite(raw.thickness[i]) ? raw.thickness[i] * 0.5
                                                       : std::numeric_limits<double>::infinity();
        for (std::size_t j = 0; j < expected.size(); ++j) {
            const double r = raw.thickness[j] * 0.5;
            if (!(r < best && r <= opt.coverage_radius_mm)) continue;
            double d2 = 0;
            for (int k = 0; k < 3; ++k) {
                const double d = static_cast<double>(raw.center[3 * j + k]) - p[3 * i + k];
                d2 += d * d;
            }
            const double reach = r + opt.coverage_tolerance_mm;
            if (d2 <= reach * reach) {
                best = r;
                expected[i] = raw.thickness[j];
            }
        }
        if (std::isfinite(expected[i])) CHECK(covered.thickness[i] == expected[i]);
        else CHECK_FALSE(std::isfinite(covered.thickness[i]));
    }
    CHECK_FALSE(std::isfinite(raw.thickness[0]));
    CHECK(covered.thickness[0] == raw.thickness[1]);
}

TEST_CASE("thin region links include exact boundaries, seams and transitive neighbours") {
    ThicknessMesh m;
    for (int i = 0; i < 36; ++i) {
        const float x = static_cast<float>(i);
        m.pos.insert(m.pos.end(), {x, 0.f, 0.f, x, 4.f, 0.f});
    }
    m.pos.insert(m.pos.end(), {0.f, 0.f, 0.f});
    std::vector<float> thickness(m.n_verts(), 0.5f);
    thickness[45] = 0.25f;
    const std::vector<double> areas(m.n_verts(), 1.0);
    const auto regions = chudware::geom::thin_regions(m, thickness, areas, 1.0, 1.0);
    REQUIRE(regions.size() == 2);
    CHECK(regions[0].min_vertex == 45);
    CHECK(regions[0].area == 36);
    CHECK(regions[0].centroid[0] == 17.5);
    CHECK(regions[1].min_vertex == 0);
    CHECK(regions[1].area == 37);
    CHECK(regions[1].hi[0] == 35);
}

TEST_CASE("wall coverage uses the original ball even when its own sample is covered") {
    // Three orthogonal opposing pairs give radii 1, 2 and 3. B lies at the
    // center of A's ball. C lies at the center of B's ball but outside A's.
    const std::vector<float> blockers = {2, 0, 0, 1, 4, 0, 1, 2, 6};
    const std::vector<float> normals = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    chudware::geom::ThicknessOptions opt;
    opt.coverage_radius_mm = 4;
    auto query = [&](std::vector<float> pos, std::vector<float> nrm) {
        return chudware::geom::measure_wall_thickness(blockers, normals, pos, nrm, opt);
    };
    const auto abc = query({0, 0, 0, 1, 0, 0, 1, 2, 0}, {-1, 0, 0, 0, -1, 0, 0, 0, -1});
    const auto cba = query({1, 2, 0, 1, 0, 0, 0, 0, 0}, {0, 0, -1, 0, -1, 0, -1, 0, 0});
    CHECK((abc.thickness == std::vector<float>{2, 2, 4}));
    CHECK((cba.thickness == std::vector<float>{4, 2, 2}));
    CHECK((abc.center == std::vector<float>{1, 0, 0, 1, 0, 0, 1, 2, 0}));
    CHECK((abc.opposite == std::vector<float>{2, 0, 0, 2, 0, 0, 1, 4, 0}));
}

TEST_CASE("queries away from the blockers measure the same wall") {
    // The DFAM path: arbitrary samples on the plate measured against its refined surface.
    const ThicknessMesh blockers = chudware::geom::refine_mesh(box(0, 0, 0, 40, 30, 3), 0.5);
    const std::vector<float> pos = {12.3f, 7.7f, 3.0f, 5.1f, 0.0f, 1.2f};
    const std::vector<float> nrm = {0, 0, 1, 0, -1, 0};
    chudware::geom::ThicknessOptions opt;
    opt.coverage_radius_mm = 5.0;
    opt.coverage_tolerance_mm = 0.05;
    const auto r = chudware::geom::measure_wall_thickness(blockers.pos, blockers.nrm, pos, nrm, opt);
    CHECK(r.thickness[0] == doctest::Approx(3.0).epsilon(5e-4));
    // A side-face query reads the long span: coverage runs among queries only.
    CHECK(r.thickness[1] == doctest::Approx(30.0).epsilon(5e-4));
}

TEST_CASE("a blocker set large enough to be indexed in parallel finds the sample straight across") {
    // Two skins of 600 x 600 samples, 2 mm apart, with one bump of 0.5 mm.
    constexpr int kSide = 600;
    std::vector<float> pos, nrm;
    for (int skin = 0; skin < 2; ++skin)
        for (int i = 0; i < kSide; ++i)
            for (int j = 0; j < kSide; ++j) {
                const float dent = skin == 0 && i == 401 && j == 77 ? 0.5f : 0.0f;
                pos.insert(pos.end(), {float(i), float(j), 2.0f * skin + dent});
                nrm.insert(nrm.end(), {0.0f, 0.0f, skin ? 1.0f : -1.0f});
            }
    std::vector<float> query, up;
    for (const auto& [i, j] : {std::pair{0, 0}, {599, 599}, {300, 299}, {17, 583}, {401, 77}}) {
        query.insert(query.end(), {float(i), float(j), 2.0f});
        up.insert(up.end(), {0.0f, 0.0f, 1.0f});
    }
    const auto r = chudware::geom::measure_wall_thickness(pos, nrm, query, up, {});
    CHECK((r.thickness == std::vector<float>{2, 2, 2, 2, 1.5f}));
    for (std::size_t q = 0; q < 5; ++q) {
        CHECK(r.opposite[3 * q] == query[3 * q]);
        CHECK(r.opposite[3 * q + 1] == query[3 * q + 1]);
    }
}

TEST_CASE("the search finds the wall where a ball that shrinks one sample at a time stops") {
    std::mt19937 rng(7);
    const auto random = [&](double lo, double hi) { return lo + (hi - lo) * (rng() / 4294967296.0); };
    std::vector<float> pos, nrm;
    const auto add = [&](double x, double y, double z, double nx, double ny, double nz) {
        const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
        pos.insert(pos.end(), {float(x), float(y), float(z)});
        nrm.insert(nrm.end(), {float(nx / len), float(ny / len), float(nz / len)});
    };
    for (int i = 0; i < 700; ++i) {
        const double x = random(0, 40), y = random(0, 40), t = random(0, 2 * 3.14159265358979), z = random(0, 30);
        // A wavy plate, a wedge that ends in a knife edge, a tube, and a pin in which a whole ring of
        // samples is almost equally near, so that the order of the steps decides.
        const double slope = 0.3 * std::cos(0.3 * x);
        add(x, y, std::sin(0.3 * x), slope, 0, -1);
        add(y, x, std::sin(0.3 * y) + 2, -0.3 * std::cos(0.3 * y), 0, 1);
        add(60 + x, y, 0.1 * x, -0.1, 0, 1);
        add(60 + y, x, -0.1 * y, -0.1, 0, -1);
        add(-20 + 8 * std::cos(t), 8 * std::sin(t), z, std::cos(t), std::sin(t), 0);
        add(-20 + 5 * std::cos(2 * t), 5 * std::sin(2 * t), z, -std::cos(2 * t), -std::sin(2 * t), 0);
        const double turn = (i % 60) * 2 * 3.14159265358979 / 60, radius = 5 * random(1 - 2e-5, 1 + 2e-5);
        add(-40 + radius * std::cos(turn), radius * std::sin(turn), i / 60, std::cos(turn), std::sin(turn), 0);
        // In a ball every sample is equally near.
        const double up = random(-1, 1), out = std::sqrt(1 - up * up);
        add(-60 + 4 * out * std::cos(t), 4 * out * std::sin(t), 4 * up, out * std::cos(t), out * std::sin(t), up);
    }
    const auto found = chudware::geom::measure_wall_thickness(pos, nrm, pos, nrm, {});

    const std::size_t n = pos.size() / 3;
    std::vector<double> lo(3, 1e9), hi(3, -1e9);
    for (std::size_t i = 0; i < 3 * n; ++i) {
        lo[i % 3] = std::min(lo[i % 3], double(pos[i]));
        hi[i % 3] = std::max(hi[i % 3], double(pos[i]));
    }
    const double start = std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                                   (hi[2] - lo[2]) * (hi[2] - lo[2]));
    int different = 0, measured = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const float *p = &pos[3 * i], *m = &nrm[3 * i];
        double u[3] = {m[0], m[1], m[2]};
        const double len = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
        for (double& c : u) c /= len;
        double r = start;
        std::size_t wall = n;
        for (int step = 0; step < 64; ++step) {
            double nearest = r * r * (1 - 1e-4) * (1 - 1e-4);
            std::size_t next = n;
            for (std::size_t k = 0; k < n; ++k) {
                if (u[0] * nrm[3 * k] + u[1] * nrm[3 * k + 1] + u[2] * nrm[3 * k + 2] > -0.5) continue;
                double d2 = 0;
                for (int c = 0; c < 3; ++c) {
                    const double d = pos[3 * k + c] - (p[c] - u[c] * r);
                    d2 += d * d;
                }
                if (d2 < nearest) {
                    nearest = d2;
                    next = k;
                }
            }
            if (next == n) break;
            double dd = 0, nd = 0;
            for (int c = 0; c < 3; ++c) {
                const double d = double(p[c]) - pos[3 * next + c];
                dd += d * d;
                nd += u[c] * d;
            }
            r = dd / (2 * nd);
            wall = next;
        }
        if (wall == n) {
            different += !std::isnan(found.thickness[i]);
            continue;
        }
        ++measured;
        different += !std::equal(&pos[3 * wall], &pos[3 * wall] + 3, &found.opposite[3 * i]);
    }
    CHECK(measured > 3000);
    CHECK(different == 0);
}
