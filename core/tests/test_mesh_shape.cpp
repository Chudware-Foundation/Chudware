// The mesh a study solves has to be the CAD part. These cases measure the mesh against
// dimensions written down here, not against anything the mesher reports about itself, and
// check that every study says so when the two differ.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "sim/fea_adaptive.h"
#include "sim/fea_fatigue.h"
#include "sim/fea_run.h"
#include "sim/mesh_departure.h"
#include "sim/mesher.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAlgoAPI_Common.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakePolygon.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRep_Builder.hxx>
#include <STEPControl_Writer.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <gp_Ax1.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <utility>

using namespace chudware::sim;
using nlohmann::json;

namespace {

struct Part {
    std::string step;
    Part(const TopoDS_Shape& shape, const char* name) {
        const auto path = std::filesystem::temp_directory_path() /
                          (std::string("chudware_shape_") + name + ".step");
        STEPControl_Writer writer;
        REQUIRE(writer.Transfer(shape, STEPControl_AsIs) == IFSelect_RetDone);
        REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
        step = path.string();
    }
    ~Part() {
        std::error_code ignored;
        std::filesystem::remove(step, ignored);
    }
};

TopoDS_Shape prism(std::initializer_list<std::array<double, 2>> outline, double height) {
    BRepBuilderAPI_MakePolygon wire;
    for (const auto& p : outline) wire.Add(gp_Pnt(p[0], p[1], 0.0));
    wire.Close();
    return BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(wire.Wire()).Face(), gp_Vec(0, 0, height))
        .Shape();
}

// 60 x 15 x 8 mm bar with a sharp V notch 4 mm deep at mid length.
TopoDS_Shape notched_bar() {
    return prism({{0, 0}, {60, 0}, {60, 15}, {31.5, 15}, {30, 11}, {28.5, 15}, {0, 15}}, 8);
}

// Distance from a point to the nearest node of the mesh.
double nearest_node(const MeshOut& mesh, double x, double y, double z) {
    double best = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i + 2 < mesh.points.size(); i += 3)
        best = std::min(best, std::hypot(mesh.points[i] - x, mesh.points[i + 1] - y,
                                         mesh.points[i + 2] - z));
    return best;
}

bool says_shape(const json& result) {
    for (const auto& w : result.value("warnings", json::array()))
        if (w.is_string() && w.get<std::string>().find("mesh_shape:") == 0) return true;
    return false;
}

json study_of(const std::string& step) {
    json left = json::array(), right = json::array();
    for (int i = 0; i <= 8; ++i)
        for (int j = 0; j <= 6; ++j) {
            left.push_back({0.0, 15.0 * i / 8, 8.0 * j / 6});
            right.push_back({60.0, 15.0 * i / 8, 8.0 * j / 6});
        }
    return {{"step_path", step},
            {"mesh_order", 1},
            {"material",
             {{"E_mpa", 200000.0}, {"nu", 0.3}, {"yield_mpa", 250.0}, {"ultimate_mpa", 400.0},
              {"density_g_cm3", 7.85}, {"k_w_mk", 50.0}}},
            {"fixtures", {{{"points", left}, {"tol_mm", 0.3}, {"temp_c", 20.0}}}},
            {"loads",
             {{{"faces", {{"points", right}, {"tol_mm", 0.3}}},
               {"type", "force"},
               {"vector", {-1000.0, 0.0, 0.0}}}}}};
}

}  // namespace

TEST_CASE("shape check: the reported departure is the distance measured from the drawing") {
    const Part bar(notched_bar(), "bar");
    for (const double size : {0.0, 7.0, 4.0}) {
        MeshOptions options;
        options.target_size_mm = size;
        const MeshOut mesh = mesh_step(bar.step, options);
        INFO(size << " " << mesh.error);
        REQUIRE(mesh.ok);
        REQUIRE(mesh.departure.measured);
        // The notch root and mouth, where a lattice cuts across.
        double worst = 0.0;
        for (const double z : {0.0, 8.0})
            for (const auto& [x, y] : {std::pair{30.0, 11.0}, {28.5, 15.0}, {31.5, 15.0}})
                worst = std::max(worst, nearest_node(mesh, x, y, z));
        CHECK(mesh.departure.corner_mm == doctest::Approx(worst).epsilon(1e-6));
        CHECK(mesh.departure.reportable() == (mesh.departure.max_mm > mesh.departure.limit_mm));
        if (worst > 0.1 * mesh.char_len_mm) CHECK(mesh.departure.reportable());
    }
}

// A cylinder of radius 10 and height 40 as rings of nodes on the exact circle: `around` sides,
// three rings of radius 0, 5 and 10. Written out here, so nothing in it comes from the mesher.
// `turn` rotates the nodes, in steps between nodes.
MeshOut round_bar(int around, int layers, double turn = 0.0) {
    MeshOut mesh;
    const int ring = 1 + 2 * around;
    for (int k = 0; k <= layers; ++k) {
        const double z = 40.0 * k / layers;
        mesh.points.insert(mesh.points.end(), {0.0, 0.0, z});
        for (const double r : {5.0, 10.0})
            for (int i = 0; i < around; ++i) {
                const double a = 2.0 * M_PI * (i + turn) / around;
                mesh.points.insert(mesh.points.end(), {r * std::cos(a), r * std::sin(a), z});
            }
    }
    const auto prism = [&](int a, int b, int c) {  // three tetrahedra, split by node number
        std::array<int, 3> low{a, b, c};
        std::sort(low.begin(), low.end(), [&](int x, int y) { return x % ring < y % ring; });
        const int A = low[0], B = low[1], C = low[2];
        mesh.tets.insert(mesh.tets.end(), {A, B, C, C + ring, A, B, B + ring, C + ring,
                                           A, A + ring, B + ring, C + ring});
    };
    for (int k = 0; k < layers; ++k)
        for (int i = 0; i < around; ++i) {
            const int j = (i + 1) % around, base = k * ring;
            const int in0 = base + 1 + i, in1 = base + 1 + j;
            prism(base, in0, in1);
            prism(in0, in0 + around, in1 + around);
            prism(in0, in1, in1 + around);
        }
    mesh.nodes_per_elem = 4;
    mesh.char_len_mm = 20.0 * std::sin(M_PI / around);
    return mesh;
}

TEST_CASE("shape check: a curved part is allowed the sag of its element sides and no more") {
    const Part rod(BRepPrimAPI_MakeCylinder(10, 40).Shape(), "rod");
    const auto cad = polymesh::geom::load_cad(rod.step);
    const auto topology = polymesh::geom::extract_topology(cad, 24);
    for (const auto& [around, layers] : {std::pair{12, 8}, {48, 30}}) {
        MeshOut mesh = round_bar(around, layers);
        const CadDeparture exact = measure_cad_departure(cad, topology, mesh);
        INFO(around << " sides: " << exact.max_mm << " mm from " << exact.what << ", limit "
                    << exact.limit_mm);
        REQUIRE(exact.measured);
        CHECK_FALSE(exact.reportable());
        // The point where OpenCASCADE closes a circle is no corner of the part, so a mesh
        // without a node there is as good.
        for (const double turn : {0.25, 0.5}) {
            const CadDeparture turned =
                measure_cad_departure(cad, topology, round_bar(around, layers, turn));
            INFO("turned " << turn << ": " << turned.max_mm << " mm from " << turned.what);
            CHECK_FALSE(turned.reportable());
        }
        // One rim node of the end face pulled in by a tenth of an element.
        const double pull = 0.1 * mesh.char_len_mm;
        const std::size_t rim = 3 * static_cast<std::size_t>(1 + around + around / 3);
        const double scale = (10.0 - pull) / 10.0;
        mesh.points[rim] *= scale;
        mesh.points[rim + 1] *= scale;
        const CadDeparture dented = measure_cad_departure(cad, topology, mesh);
        CHECK(dented.reportable());
        CHECK(dented.max_mm > 0.3 * pull);
        CHECK(dented.max_mm < 1.1 * pull);
        CHECK(std::abs(dented.point[2]) < mesh.char_len_mm);
        // One node in the middle of the wall pulled in by less than the sag the sides are
        // allowed. The sides still pass, the node itself does not belong there.
        MeshOut wall = round_bar(around, layers);
        const double shallow = 0.03 * wall.char_len_mm;
        const std::size_t node =
            3 * static_cast<std::size_t>((layers / 2) * (1 + 2 * around) + 1 + around + around / 3);
        wall.points[node] *= (10.0 - shallow) / 10.0;
        wall.points[node + 1] *= (10.0 - shallow) / 10.0;
        const CadDeparture dent = measure_cad_departure(cad, topology, wall);
        CHECK(dent.reportable());
        CHECK(dent.what == "face");
        CHECK(dent.max_mm == doctest::Approx(shallow).epsilon(1e-6));
        CHECK(dent.point[2] == doctest::Approx(20.0));
    }
}

TEST_CASE("shape check: a dent in the wall of a small hole is reported") {
    for (const double radius : {1.0, 2.0}) {
        const TopoDS_Shape plate = BRepPrimAPI_MakeBox(gp_Pnt(-50, -25, 0), 100, 50, 5).Shape();
        const TopoDS_Shape pin =
            BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, -1), gp_Dir(0, 0, 1)), radius, 7).Shape();
        const Part part(BRepAlgoAPI_Cut(plate, pin).Shape(), "small_hole");
        MeshOptions options;
        options.order = 2;
        const MeshOut mesh = mesh_step(part.step, options);
        INFO("radius " << radius << " " << mesh.error);
        REQUIRE(mesh.ok);
        REQUIRE(mesh.departure.measured);
        // The hole's own boundary nodes: corners of a face that one element has alone, between
        // the two flat sides of the plate. Each belongs on the wall.
        std::map<std::array<int, 3>, int> uses;
        for (std::size_t e = 0; e + 10 <= mesh.tets.size(); e += 10)
            for (const auto& f : {std::array{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}}) {
                std::array<int, 3> key{mesh.tets[e + f[0]], mesh.tets[e + f[1]], mesh.tets[e + f[2]]};
                std::sort(key.begin(), key.end());
                ++uses[key];
            }
        double worst = 0.0;
        int seen = 0;
        for (const auto& [face, count] : uses)
            for (const int n : face) {
                const double *p = &mesh.points[3 * static_cast<std::size_t>(n)];
                const double r = std::hypot(p[0], p[1]);
                if (count != 1 || r > 3.0 * radius || p[2] < 1e-6 || p[2] > 5.0 - 1e-6) continue;
                worst = std::max(worst, std::abs(r - radius));
                ++seen;
            }
        INFO("deepest dent " << worst << " mm, reported " << mesh.departure.max_mm);
        CHECK(seen > 0);
        CHECK(mesh.departure.max_mm >= worst - 1e-6);
        CHECK(mesh.departure.reportable() == (mesh.departure.max_mm > mesh.departure.limit_mm));
    }
}

TEST_CASE("shape check: no false alarm on a plain box") {
    const Part box(BRepPrimAPI_MakeBox(60, 40, 12).Shape(), "box");
    for (const double fineness : {0.0, 0.5, 0.8}) {
        MeshOptions options;
        options.fineness = fineness;
        const MeshOut mesh = mesh_step(box.step, options);
        INFO(fineness << " " << mesh.error << cad_departure_warning(mesh.departure));
        REQUIRE(mesh.ok);
        REQUIRE(mesh.departure.measured);
        CHECK_FALSE(mesh.departure.reportable());
    }
}

TEST_CASE("sharp edges and corners stay in the mesh between slanted walls") {
    const std::pair<const char*, TopoDS_Shape> shapes[] = {
        {"slanted_wall", prism({{0, 0}, {30, 0}, {26, 18}, {3, 14}}, 9)},
        {"wedge", prism({{0, 0}, {40, 0}, {40, 10}, {0, 2}}, 20)},
        {"notch", notched_bar()},
        {"odd_outline", prism({{0, 9}, {4.5, 1.5}, {17, 0}, {22, 8.5},
                               {31, 12.5}, {23.5, 17}, {18, 14.5},
                               {16.5, 24}, {3.5, 18}}, 8)}};
    for (const auto& [name, shape] : shapes) {
        const Part part(shape, name);
        for (const double fineness : {0.5, 0.75}) {
            for (const int order : {1, 2}) {
                MeshOptions options;
                options.fineness = fineness;
                options.order = order;
                const MeshOut mesh = mesh_step(part.step, options);
                INFO(name << " " << fineness << " order " << order << " " << mesh.error
                          << cad_departure_warning(mesh.departure));
                REQUIRE(mesh.ok);
                REQUIRE(mesh.departure.measured);
                CHECK_FALSE(mesh.departure.reportable());
            }
        }
    }
}

TEST_CASE("shape check: every study type reports it, and warns when the mesh leaves the part") {
    const Part bar(notched_bar(), "studies");
    json study = study_of(bar.step);
    study["target_size_mm"] = 7.0;
    json thermal = study;
    thermal["loads"] = json::array({{{"faces", study["loads"][0]["faces"]},
                                     {"type", "flux"}, {"magnitude", 1000.0}}});
    json quadratic = study;  // with a load these three refuse linear elements
    quadratic["mesh_order"] = 2;
    json adaptive = study;
    adaptive["adapt"] = {{"max_passes", 1}};
    const std::pair<const char*, json> results[] = {
        {"static", fea_run_static(study)},     {"modal", fea_run_modal(quadratic, 3)},
        {"buckling", fea_run_buckling(quadratic, 1)}, {"fatigue", fea_run_fatigue(quadratic)},
        {"thermal", fea_run_thermal(thermal)}, {"adaptive", fea_run_adaptive(adaptive)}};
    for (const auto& [name, result] : results) {
        INFO(name << ": " << result.value("error", std::string()));
        REQUIRE(result.value("ok", false));
        const json shape = result.value("mesh_quality", json::object()).value("shape", json::object());
        REQUIRE(shape.contains("matches_cad"));
        CHECK(says_shape(result) == !shape["matches_cad"].get<bool>());
        CHECK(shape["at_mm"].size() == 3);
        if (shape["matches_cad"].get<bool>()) continue;
        // The warning names what this study computes.
        const bool heat = std::string(name) == "thermal";
        const std::string text = result["warnings"].dump(), own = shape.value("warning", std::string());
        for (const std::string& said : {text, own}) {
            CHECK((said.find("temperatures and heat flow there") != std::string::npos) == heat);
            CHECK((said.find("stiffness, frequencies and stress there") != std::string::npos) == !heat);
        }
    }
}

// Turns about x, y and z, one after the other, in degrees.
gp_Trsf tilt(double x, double y, double z) {
    gp_Trsf all;
    for (const auto& [axis, degrees] :
         {std::pair{gp_Dir(1, 0, 0), x}, {gp_Dir(0, 1, 0), y}, {gp_Dir(0, 0, 1), z}}) {
        gp_Trsf one;
        one.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), axis), degrees * M_PI / 180.0);
        all = one * all;
    }
    return all;
}

double volume_of(const MeshOut& mesh) {
    double volume = 0.0;
    for (std::size_t e = 0; e + mesh.nodes_per_elem <= mesh.tets.size(); e += mesh.nodes_per_elem) {
        const auto at = [&](int corner) {
            const double* p = &mesh.points[static_cast<std::size_t>(mesh.tets[e + corner]) * 3];
            return gp_Vec(p[0], p[1], p[2]);
        };
        volume += std::abs((at(1) - at(0)).Crossed(at(2) - at(0)).Dot(at(3) - at(0))) / 6.0;
    }
    return volume;
}

const std::array<std::array<double, 3>, 8> kTilts{{{0.001, 0, 0}, {0.01, 0, 0}, {0.1, 0, 0},
    {20, 0, 0}, {37, 0, 0}, {45, 0, 0}, {37, 25, 0}, {20, 35, 50}}};

TEST_CASE("a tilted part gets the mesh of the straight one") {
    const TopoDS_Shape angle = prism({{0, 0}, {60, 0}, {60, 10}, {10, 10}, {10, 50}, {0, 50}}, 20);
    MeshOptions options;
    options.order = 2;
    // Where the fine elements were asked for has to turn with the part.
    options.local_refine.size_mm = 1.5;
    options.local_refine.band_mm = 3.0;
    options.local_refine.points = {10.0, 10.0, 10.0};
    const MeshOut straight = mesh_step(Part(angle, "angle").step, options);
    REQUIRE_MESSAGE(straight.ok, straight.error);
    CHECK(volume_of(straight) == doctest::Approx(20000.0).epsilon(1e-6));
    for (const auto& [x, y, z] : kTilts) {
        CAPTURE(x);
        CAPTURE(y);
        const gp_Trsf turn = tilt(x, y, z);
        MeshOptions placed = options;
        const gp_Pnt corner = gp_Pnt(10, 10, 10).Transformed(turn);
        placed.local_refine.points = {corner.X(), corner.Y(), corner.Z()};
        const Part part(BRepBuilderAPI_Transform(angle, turn).Shape(), "tilted_angle");
        const MeshOut mesh = mesh_step(part.step, placed);
        REQUIRE_MESSAGE(mesh.ok, mesh.error);
        CHECK(volume_of(mesh) == doctest::Approx(20000.0).epsilon(1e-6));
        CHECK_FALSE(mesh.departure.reportable());
        // About as fine, not node for node: a turn of a thousandth of a degree already joins
        // the nodes in another way, and the finer elements asked for multiply the difference.
        CHECK(mesh.n_nodes == doctest::Approx(straight.n_nodes).epsilon(0.12));
        // It lies where the part lies.
        for (const auto& [px, py, pz] : {std::array{60.0, 0.0, 0.0}, {0.0, 50.0, 20.0}}) {
            const gp_Pnt p = gp_Pnt(px, py, pz).Transformed(turn);
            CHECK(nearest_node(mesh, p.X(), p.Y(), p.Z()) < 1e-6);
        }
    }
}

TEST_CASE("frames as good as each other: noise in the part does not pick another one") {
    // A hexagonal bar has three equal frames.
    std::vector<double> first;
    const auto apart = [&](const MeshOut& mesh, double cosine, double sine) {
        double worst = 0.0;
        for (std::size_t i = 0; i + 2 < first.size(); i += 3)
            worst = std::max(worst, nearest_node(mesh, first[i] * cosine - first[i + 1] * sine,
                                                 first[i] * sine + first[i + 1] * cosine,
                                                 first[i + 2]));
        return worst;
    };
    for (const double noise : {0.0, 0.0, 1e-9, -1e-9}) {
        CAPTURE(noise);
        BRepBuilderAPI_MakePolygon wire;
        for (int i = 0; i < 6; ++i) {
            const double a = M_PI / 3.0 * i + 0.2, r = 10.0 + noise * (i % 3);
            wire.Add(gp_Pnt(r * std::cos(a), r * std::sin(a), 0.0));
        }
        wire.Close();
        const Part hexagon(BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(wire.Wire()).Face(),
                                                 gp_Vec(0, 0, 30)).Shape(), "hexagon");
        const MeshOut mesh = mesh_step(hexagon.step, MeshOptions());
        REQUIRE_MESSAGE(mesh.ok, mesh.error);
        if (first.empty()) first = mesh.points;
        if (noise == 0.0) CHECK(mesh.points == first);
        // Noise shifts single nodes a little. The next frame, 60 degrees on, shifts far more.
        CHECK(apart(mesh, 1.0, 0.0) < 0.5 * apart(mesh, 0.5, std::sqrt(0.75)));
    }
}

// The triangles that belong to one element only: the skin of the mesh.
std::vector<std::array<int, 3>> skin_of(const MeshOut& mesh) {
    std::map<std::array<int, 3>, std::pair<int, std::array<int, 3>>> uses;
    for (std::size_t e = 0; e + mesh.nodes_per_elem <= mesh.tets.size(); e += mesh.nodes_per_elem)
        for (int left_out = 0; left_out < 4; ++left_out) {
            std::array<int, 3> side{};
            for (int k = 0, i = 0; k < 4; ++k)
                if (k != left_out) side[i++] = static_cast<int>(mesh.tets[e + k]);
            auto key = side;
            std::sort(key.begin(), key.end());
            ++uses.try_emplace(key, 0, side).first->second.first;
        }
    std::vector<std::array<int, 3>> skin;
    for (const auto& [key, use] : uses)
        if (use.first == 1) skin.push_back(use.second);
    return skin;
}

gp_Pnt node_of(const MeshOut& mesh, int i) {
    const double* p = &mesh.points[static_cast<std::size_t>(i) * 3];
    return gp_Pnt(p[0], p[1], p[2]);
}

// Length of the straight line from `a` to `b` that is covered by sides of skin triangles.
double covered(const MeshOut& mesh, const std::vector<std::array<int, 3>>& skin, const gp_Pnt& a,
               const gp_Pnt& b) {
    const gp_Vec along(a, b);
    const double length = along.Magnitude();
    const auto on_line = [&](const gp_Pnt& p) {
        return gp_Vec(a, p).Crossed(along).Magnitude() / length < 1e-6 &&
               gp_Vec(a, p).Dot(along) > -1e-6 * length && gp_Vec(b, p).Dot(along) < 1e-6 * length;
    };
    std::set<std::pair<int, int>> sides;
    for (const auto& t : skin)
        for (int k = 0; k < 3; ++k) sides.insert(std::minmax(t[k], t[(k + 1) % 3]));
    double total = 0.0;
    for (const auto& [i, j] : sides)
        if (on_line(node_of(mesh, i)) && on_line(node_of(mesh, j)))
            total += node_of(mesh, i).Distance(node_of(mesh, j));
    return total;
}

TEST_CASE("corners and straight edges are held at coarse, default and fine size") {
    using Outline = std::vector<std::array<double, 2>>;
    struct Prism { const char* name; Outline outline; double height; };
    const auto solid = [](const Prism& p) {
        BRepBuilderAPI_MakePolygon wire;
        for (const auto& [x, y] : p.outline) wire.Add(gp_Pnt(x, y, 0.0));
        wire.Close();
        return BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(wire.Wire()).Face(),
                                     gp_Vec(0, 0, p.height)).Shape();
    };
    const Prism prisms[] = {
        {"l_bracket", {{0, 0}, {60, 0}, {60, 7}, {7, 7}, {7, 43}, {0, 43}}, 20},
        // A thin plate with a slot from one side and a sharp notch in the other.
        {"slotted_plate", {{0, 0}, {12, 0}, {12, 11}, {15, 11}, {15, 0}, {30, 0}, {30, 9},
                           {24, 12.5}, {30, 16}, {30, 25}, {0, 25}}, 2},
        {"wedge", {{0, 0}, {40, 0}, {40, 12}, {0, 1}}, 20}};
    const gp_Trsf none, turned = tilt(20, 35, 50);
    for (const Prism& p : prisms)
        for (const gp_Trsf& turn : {none, turned}) {
            const Part part(BRepBuilderAPI_Transform(solid(p), turn).Shape(), p.name);
            double area = 0.0;
            for (std::size_t i = 0; i < p.outline.size(); ++i) {
                const auto &a = p.outline[i], &b = p.outline[(i + 1) % p.outline.size()];
                area += 0.5 * (a[0] * b[1] - b[0] * a[1]);
            }
            for (const double fineness : {0.0, 0.5, 0.8}) {
                MeshOptions options;
                options.fineness = fineness;
                const MeshOut mesh = mesh_step(part.step, options);
                INFO(p.name << " fineness " << fineness << " " << mesh.error
                            << cad_departure_warning(mesh.departure));
                REQUIRE(mesh.ok);
                CHECK_FALSE(mesh.departure.reportable());
                CHECK(volume_of(mesh) == doctest::Approx(area * p.height).epsilon(1e-6));
                const auto skin = skin_of(mesh);
                double missing = 0.0, off = 0.0;
                const auto edge = [&](gp_Pnt a, gp_Pnt b) {
                    a.Transform(turn);
                    b.Transform(turn);
                    off = std::max(off, nearest_node(mesh, a.X(), a.Y(), a.Z()));
                    missing = std::max(missing, a.Distance(b) - covered(mesh, skin, a, b));
                };
                for (std::size_t i = 0; i < p.outline.size(); ++i) {
                    const auto &a = p.outline[i], &b = p.outline[(i + 1) % p.outline.size()];
                    for (const double z : {0.0, p.height})
                        edge(gp_Pnt(a[0], a[1], z), gp_Pnt(b[0], b[1], z));
                    edge(gp_Pnt(a[0], a[1], 0.0), gp_Pnt(a[0], a[1], p.height));
                }
                CHECK(off < 1e-5);      // mm from the farthest corner to its node
                CHECK(missing < 1e-4);  // mm of the worst edge without element sides on it
            }
        }
}

TEST_CASE("three walls that meet in an inner corner keep it") {
    // A 40 mm cube without one octant.
    const TopoDS_Shape block =
        BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), gp_Pnt(40, 40, 40)).Shape(),
                        BRepPrimAPI_MakeBox(gp_Pnt(23, 21, 19), gp_Pnt(50, 50, 50)).Shape()).Shape();
    const Part part(block, "octant");
    for (const double fineness : {0.0, 0.5, 0.8}) {
        MeshOptions options;
        options.fineness = fineness;
        const MeshOut mesh = mesh_step(part.step, options);
        INFO(fineness << " " << mesh.error << cad_departure_warning(mesh.departure));
        REQUIRE(mesh.ok);
        CHECK_FALSE(mesh.departure.reportable());
        CHECK(nearest_node(mesh, 23, 21, 19) < 1e-5);
        CHECK(volume_of(mesh) == doctest::Approx(64000.0 - 17.0 * 19.0 * 21.0).epsilon(1e-6));
        const auto skin = skin_of(mesh);
        const gp_Pnt inner(23, 21, 19);
        CHECK(covered(mesh, skin, inner, gp_Pnt(40, 21, 19)) == doctest::Approx(17.0));
        CHECK(covered(mesh, skin, inner, gp_Pnt(23, 40, 19)) == doctest::Approx(19.0));
        CHECK(covered(mesh, skin, inner, gp_Pnt(23, 21, 40)) == doctest::Approx(21.0));
    }
}

TEST_CASE("a fillet that fades out and a rounded pipe joint keep the edges of the part") {
    const auto along = [](const TopoDS_Shape& shape, const auto& wanted) {
        for (TopExp_Explorer it(shape, TopAbs_EDGE); it.More(); it.Next())
            if (const BRepAdaptor_Curve c(TopoDS::Edge(it.Current()));
                wanted(c.Value(0.5 * (c.FirstParameter() + c.LastParameter())), c.GetType()))
                return TopoDS::Edge(it.Current());
        return TopoDS_Edge();
    };
    // An angle whose inner corner is rounded with 2 mm at one end and a micron at the other.
    const TopoDS_Shape angle = prism({{0, 0}, {24, 0}, {24, 4}, {8, 4}, {8, 14}, {0, 14}}, 16);
    BRepFilletAPI_MakeFillet fade(angle);
    fade.Add(2.0, 0.001, along(angle, [](const gp_Pnt& p, GeomAbs_CurveType) {
        return p.Distance(gp_Pnt(8, 4, 8)) < 1e-6;
    }));
    // Two pipes that meet at a right angle, with a rounding of 1.5 mm all around the joint.
    const TopoDS_Shape pipes = BRepAlgoAPI_Fuse(
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, -20), gp_Dir(0, 0, 1)), 8, 40).Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, 0), gp_Dir(0, 1, 0)), 5, 24).Shape()).Shape();
    BRepFilletAPI_MakeFillet joint(pipes);
    joint.Add(1.5, along(pipes, [](const gp_Pnt& p, GeomAbs_CurveType type) {
        return type != GeomAbs_Line && type != GeomAbs_Circle && p.Y() > 1.0;
    }));
    const std::pair<const char*, TopoDS_Shape> parts[] = {{"angle", fade.Shape()}, {"pipes", joint.Shape()}};
    for (const auto& [name, shape] : parts) {
        const Part part(shape, name);
        for (const double fineness : {0.0, 0.5}) {
            MeshOptions options;
            options.fineness = fineness;
            const MeshOut mesh = mesh_step(part.step, options);
            INFO(std::string(name) << " " << fineness << " " << mesh.error << cad_departure_warning(mesh.departure));
            REQUIRE(mesh.ok);
            CHECK(mesh.note.find("conforming tet fill") != std::string::npos);
            REQUIRE(mesh.departure.measured);
            CHECK_FALSE(mesh.departure.reportable());
        }
    }
}

TEST_CASE("a round bar that lies against a wall keeps its shape") {
    // The bar is partly sunk in a block and touches the wall along one line. The gap beside that line
    // narrows to nothing, and below it runs a closed channel.
    constexpr double kPi = 3.14159265358979323846;
    const std::pair<double, double> runs[] = {{4.0, 3.0}, {4.0, 1.5}, {2.0, 1.3}}; // radius, element size
    for (const auto& [r, size] : runs) {
        const double wall = 6.0 + 2.0 * r;
        const TopoDS_Shape base = BRepAlgoAPI_Fuse(
            BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), gp_Pnt(20, 10, 6)).Shape(),
            BRepPrimAPI_MakeBox(gp_Pnt(0, -3, 0), gp_Pnt(20, 0, wall)).Shape()).Shape();
        const gp_Ax2 axis(gp_Pnt(0, r, 6.0 + 0.6 * r), gp_Dir(1, 0, 0));
        const TopoDS_Shape shape =
            BRepAlgoAPI_Fuse(base, BRepPrimAPI_MakeCylinder(axis, r, 20).Shape()).Shape();
        const Part part(shape, "bar_on_wall");
        MeshOptions options;
        options.target_size_mm = size;
        const MeshOut mesh = mesh_step(part.step, options);
        INFO(r << " " << size << " " << mesh.error << mesh.note << cad_departure_warning(mesh.departure));
        REQUIRE(mesh.ok);
        CHECK(mesh.note.find("conforming tet fill") != std::string::npos);
        REQUIRE(mesh.departure.measured);
        CHECK_FALSE(mesh.departure.reportable());
        const double sunk = r * r * (std::acos(0.6) - 0.6 * 0.8);
        CHECK(volume_of(mesh) ==
              doctest::Approx(20.0 * (3.0 * wall + 60.0 + kPi * r * r - sunk)).epsilon(0.005));
    }
}

TEST_CASE("a channel that runs out at a shallow angle keeps its thin ends") {
    // The side walls of the channel end in tips of 7 degrees.
    gp_Trsf tilt;
    tilt.SetRotation(gp_Ax1(gp_Pnt(0, 0, 5), gp_Dir(0, 1, 0)), 7.0 * 3.14159265358979323846 / 180.0);
    const TopoDS_Shape channel = BRepBuilderAPI_Transform(
        BRepPrimAPI_MakeBox(gp_Pnt(-30, -5, 3.5), gp_Pnt(30, 5, 6.5)).Shape(), tilt, true).Shape();
    const TopoDS_Shape shape = BRepAlgoAPI_Cut(
        BRepPrimAPI_MakeBox(gp_Pnt(-20, -15, -5), gp_Pnt(20, 15, 5)).Shape(), channel).Shape();
    const Part part(shape, "shallow_ramp");
    for (const double size : {0.0, 5.0, 8.0}) {
        MeshOptions options;
        options.target_size_mm = size;
        const MeshOut mesh = mesh_step(part.step, options);
        INFO(size << " " << mesh.error << mesh.note << cad_departure_warning(mesh.departure));
        REQUIRE(mesh.ok);
        REQUIRE(mesh.departure.measured);
        CHECK_FALSE(mesh.departure.reportable());
        CHECK(volume_of(mesh) == doctest::Approx(11395.494).epsilon(1e-4));
    }
}

TEST_CASE("a post that breaks a little through a rounded wall keeps its rim") {
    // The post comes 0.1 mm out of the round and leaves a ledge 1.5 mm long there. Inside, its
    // rim runs just in front of the wall.
    const auto rod = [](double r, double x0, double length) {
        return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x0, 0, 0), gp_Dir(1, 0, 0)), r, length).Shape();
    };
    const auto box = [](double x0, double y0, double z0, double x1, double y1, double z1) {
        return BRepPrimAPI_MakeBox(gp_Pnt(x0, y0, z0), gp_Pnt(x1, y1, z1)).Shape();
    };
    TopoDS_Shape shape = BRepAlgoAPI_Fuse(rod(5, 0, 30), box(0, 0, -5, 30, 15, 5)).Shape();
    shape = BRepAlgoAPI_Fuse(shape, box(0, -5, -15, 30, 0, 0)).Shape();
    shape = BRepAlgoAPI_Cut(shape, rod(3.2, -1, 32)).Shape();
    shape = BRepAlgoAPI_Cut(shape, box(-1, 0, -20, 31, 20, 3.2)).Shape();
    shape = BRepAlgoAPI_Cut(shape, box(-1, -3.2, -20, 31, 0, 0)).Shape();
    const double y = -std::sqrt(25.0 - 3.8 * 3.8) - 0.1 + 2.75;
    shape = BRepAlgoAPI_Fuse(shape, BRepPrimAPI_MakeCylinder(
        gp_Ax2(gp_Pnt(15, y, -0.2), gp_Dir(0, 0, 1)), 2.75, 4.0).Shape()).Shape();
    const Part part(shape, "post_through_wall");
    for (const double size : {1.9, 2.7}) {
        MeshOptions options;
        options.target_size_mm = size;
        const MeshOut mesh = mesh_step(part.step, options);
        INFO(size << " " << mesh.error << mesh.note << cad_departure_warning(mesh.departure));
        REQUIRE(mesh.ok);
        REQUIRE(mesh.departure.measured);
        CHECK_FALSE(mesh.departure.reportable());
    }
}

TEST_CASE("two blocks with edges a rounding error apart mesh as one line") {
    const auto prism = [](std::initializer_list<gp_Pnt> corners, double depth) {
        BRepBuilderAPI_MakePolygon outline;
        for (const gp_Pnt& corner : corners)
            outline.Add(corner);
        outline.Close();
        return BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(outline.Wire()).Face(), gp_Vec(depth, 0, 0)).Shape();
    };
    // The top edges of the two run side by side for 12 mm, 0.0003 mm apart.
    const TopoDS_Shape low = prism({{-8, 0, 0}, {-8, 20, 0}, {-8, 20, 10}, {-8, 0, 10}}, 8);
    const TopoDS_Shape high = prism({{0, 0, 0}, {0, 20, 0}, {0, 20, 15}, {0, 12, 15},
                                     {0, 12, 10.0003}, {0, 0, 10.0003}}, 8);
    const Part part(BRepAlgoAPI_Fuse(low, high).Shape(), "hair_thin_tail");
    MeshOptions options;
    options.target_size_mm = 2.5;
    const MeshOut mesh = mesh_step(part.step, options);
    INFO(mesh.error << mesh.note << cad_departure_warning(mesh.departure));
    REQUIRE(mesh.ok);
    REQUIRE(mesh.departure.measured);
    CHECK_FALSE(mesh.departure.reportable());
    CHECK(mesh.edge_min_mm > 0.4); // 0.02 mm along the line before
}

// A block with a bore `wall` below its top.
TopoDS_Shape bore_under_top(double wall) {
    return BRepAlgoAPI_Cut(
        BRepPrimAPI_MakeBox(16, 16, 10).Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(-1, 8, 7.0 - wall), gp_Dir(1, 0, 0)), 3, 18).Shape())
        .Shape();
}

TEST_CASE("faces that nearly touch need no tiny elements") {
    const auto bore = [](double y, double r) {
        return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(-1, y, 5), gp_Dir(1, 0, 0)), r, 18).Shape();
    };
    const TopoDS_Shape two = BRepAlgoAPI_Cut(
        BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(16, 20, 10).Shape(), bore(7.4995, 2.5)).Shape(),
        bore(13.0005, 3)).Shape();
    // A round bar between two blocks, 0.001 mm above the plate they stand on.
    const auto block = [](double x, double z, double wide, double high) {
        return BRepPrimAPI_MakeBox(gp_Pnt(x, 0, z), wide, 16, high).Shape();
    };
    const TopoDS_Shape frame = BRepAlgoAPI_Fuse(
        BRepAlgoAPI_Fuse(block(0, 0, 24, 4), block(0, 4, 4, 8)).Shape(), block(20, 4, 4, 8)).Shape();
    const TopoDS_Shape bar = BRepAlgoAPI_Fuse(
        frame, BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(3, 8, 7.001), gp_Dir(1, 0, 0)), 3, 18).Shape()).Shape();
    struct Case { const char* name; TopoDS_Shape shape; };
    for (const Case& c : {Case{"bore_under_top", bore_under_top(0.001)}, Case{"two_bores", two},
                          Case{"bar_over_plate", bar}}) {
        const Part part(c.shape, c.name);
        for (const double size : {1.5, 3.0}) {
            MeshOptions options;
            options.order = 2;
            options.target_size_mm = size;
            const MeshOut mesh = mesh_step(part.step, options);
            INFO(c.name << " " << size << " " << mesh.error << " " << mesh.note);
            REQUIRE(mesh.ok);
            CHECK(mesh.n_elems < 9000);
            REQUIRE(mesh.departure.measured);
            CHECK_FALSE(mesh.departure.reportable());
        }
    }
}

TEST_CASE("a wall thinner than the bulge of its elements bends with the bore beside it") {
    const Part part(bore_under_top(0.1), "thin_wall");
    for (const double size : {1.5, 2.0, 3.0}) {
        MeshOptions options;
        options.order = 2;
        options.target_size_mm = size;
        const MeshOut mesh = mesh_step(part.step, options);
        INFO(size << " " << mesh.error << " " << mesh.note);
        REQUIRE(mesh.ok);
        // 25 to 37 elements in the wall stayed straight when their inner edges did, now up to 8.
        CHECK(mesh.quadratic_fallback_elems <= 10);
    }
}

TEST_CASE("a step far lower than an element is in the mesh") {
    // Two joined blocks whose sides are 0.03 mm out of line, as in a part made from two sketches.
    const TopoDS_Shape block = BRepAlgoAPI_Fuse(
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), gp_Pnt(20, 20, 10)).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(-0.03, -0.03, 10), gp_Pnt(20.03, 20.03, 20)).Shape()).Shape();
    const Part part(block, "low_step");
    for (const double size : {6.0, 4.0, 2.0}) {
        MeshOptions options;
        options.target_size_mm = size;
        const MeshOut mesh = mesh_step(part.step, options);
        INFO(size << " " << mesh.error << cad_departure_warning(mesh.departure));
        REQUIRE(mesh.ok);
        REQUIRE(mesh.departure.measured);
        CHECK_FALSE(mesh.departure.reportable());
        CHECK(volume_of(mesh) == doctest::Approx(4000.0 + 20.06 * 20.06 * 10.0).epsilon(0.005));
        CHECK(nearest_node(mesh, 0, 0, 0) < 1e-5);
        CHECK(nearest_node(mesh, 20.03, 20.03, 20) < 1e-5);
        if (size < 5.0) {  // at 6 mm the step is less than a hundredth of an element
            CHECK(mesh.departure.max_mm < 1e-3);
            CHECK(nearest_node(mesh, 0, 0, 10) < 1e-5);
            CHECK(nearest_node(mesh, -0.03, -0.03, 10) < 1e-5);
        }
    }
}

TEST_CASE("low steps on a face keep their shape") {
    const TopoDS_Shape plate = BRepPrimAPI_MakeBox(gp_Pnt(0, -10, 0), gp_Pnt(24, 10, 6)).Shape();
    const TopoDS_Shape raised = BRepAlgoAPI_Fuse(
        plate, BRepPrimAPI_MakeBox(gp_Pnt(6, -4, 6), gp_Pnt(18, 4, 6.05)).Shape()).Shape();
    const TopoDS_Shape sunk = BRepAlgoAPI_Cut(
        plate, BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(12, 0, 5.95), gp_Dir(0, 0, 1)), 5, 1).Shape()).Shape();
    const Part parts[] = {Part(raised, "low_pad"), Part(sunk, "shallow_recess")};
    for (const Part &part : parts)
        for (const int order : {1, 2}) {
            MeshOptions options;
            options.order = order;
            options.target_size_mm = 2.5;
            const MeshOut mesh = mesh_step(part.step, options);
            INFO(part.step << " " << order << " " << mesh.error << cad_departure_warning(mesh.departure));
            REQUIRE(mesh.ok);
            REQUIRE(mesh.departure.measured);
            CHECK_FALSE(mesh.departure.reportable());
            CHECK(mesh.tets.size() / static_cast<std::size_t>(mesh.nodes_per_elem) < 20000);
        }
}

TEST_CASE("merging the flat elements beside a low pad keeps its edge") {
    // The facets beside a step of 0.02 mm are so slender that the bend of the skin does not show
    // the edge, and one of its nodes was moved onto the face below.
    const TopoDS_Shape raised = BRepAlgoAPI_Fuse(
        BRepPrimAPI_MakeBox(gp_Pnt(0, -10, 0), gp_Pnt(24, 10, 6)).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(6, -4, 6), gp_Pnt(18, 4, 6.02)).Shape()).Shape();
    const Part part(raised, "lowest_pad");
    MeshOptions options;
    options.order = 2;
    options.target_size_mm = 1.5;
    const MeshOut mesh = mesh_step(part.step, options);
    INFO(mesh.error << cad_departure_warning(mesh.departure));
    REQUIRE(mesh.ok);
    REQUIRE(mesh.departure.measured);
    CHECK(mesh.departure.edge_mm < 1e-3);
}

TEST_CASE("the warning about a step names its height and the size that keeps it") {
    CadDeparture off;
    off.measured = true;
    off.max_mm = 0.1;
    off.limit_mm = 0.04;
    off.what = "edge";
    off.step_mm = 0.1;
    off.step_kept_below_mm = 1.999;
    const std::string said = cad_departure_warning(off);
    INFO(said);
    CHECK(said.find("a step of the part 0.1 mm high") != std::string::npos);
    CHECK(said.find("An element size below 1.9 mm keeps this step.") != std::string::npos);
    CHECK(cad_departure_json(off)["step_mm"] == 0.1);
}

TEST_CASE("the note names a place where it is on the part, also when the part is turned") {
    // A fillet that fades out: the mesher names the place where its faces run together.
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), gp_Pnt(20, 16, 10)).Shape();
    BRepFilletAPI_MakeFillet fillet(box);
    fillet.Add(3.0, 0.01, TopoDS::Edge(TopExp_Explorer(box, TopAbs_EDGE).Current()));
    gp_Trsf turn;
    turn.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(1, 0, 0)), 25.0 * std::acos(-1.0) / 180.0);
    const auto place_of = [](const TopoDS_Shape& shape, const char* name) {
        const Part part(shape, name);
        MeshOptions options;
        options.target_size_mm = 3.0;
        const MeshOut mesh = mesh_step(part.step, options);
        INFO(mesh.error << mesh.note);
        REQUIRE(mesh.ok);
        const std::size_t at = mesh.note.find("the first near (");
        REQUIRE(at != std::string::npos);
        double x = 0.0, y = 0.0, z = 0.0;
        char unit[4] = "";
        REQUIRE(std::sscanf(mesh.note.c_str() + at, "the first near (%lf, %lf, %lf) %2s", &x, &y, &z,
                            unit) == 4);
        CHECK(std::string(unit) == "mm");
        return gp_Pnt(x, y, z);
    };
    const gp_Pnt straight = place_of(fillet.Shape(), "fading_fillet");
    const gp_Pnt turned =
        place_of(BRepBuilderAPI_Transform(fillet.Shape(), turn).Shape(), "fading_fillet_turned");
    CHECK(turned.Distance(straight.Transformed(turn)) < 0.05);
}

TEST_CASE("the rim of a bore is held, so a pressure on the bore pushes with all its force") {
    // A quarter of a tube: bore radius 20, outside 40, height 30 mm.
    const TopoDS_Shape tube = BRepAlgoAPI_Cut(BRepPrimAPI_MakeCylinder(40, 30).Shape(),
                                              BRepPrimAPI_MakeCylinder(20, 30).Shape()).Shape();
    const TopoDS_Shape quarter =
        BRepAlgoAPI_Common(tube, BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), gp_Pnt(50, 50, 30)).Shape())
            .Shape();
    for (const bool whole : {false, true}) {
        const Part part(whole ? tube : quarter, whole ? "tube" : "quarter_tube");
        const double around = whole ? 2.0 * M_PI : 0.5 * M_PI;
        for (const double size : {0.0, 3.0}) {
            MeshOptions options;
            options.target_size_mm = size;
            const MeshOut mesh = mesh_step(part.step, options);
            INFO(whole << " " << size << " " << mesh.error << cad_departure_warning(mesh.departure));
            REQUIRE(mesh.ok);
            CHECK_FALSE(mesh.departure.reportable());
            const auto bore = [&](const gp_Pnt& p) { return std::abs(std::hypot(p.X(), p.Y()) - 20.0) < 1e-5; };
            double area = 0.0, rim[2] = {0.0, 0.0};
            for (const auto& t : skin_of(mesh)) {
                const gp_Pnt a = node_of(mesh, t[0]), b = node_of(mesh, t[1]), c = node_of(mesh, t[2]);
                if (!bore(a) || !bore(b) || !bore(c)) continue;
                area += 0.5 * gp_Vec(a, b).Crossed(gp_Vec(a, c)).Magnitude();
                for (const auto& [p, q] : {std::pair{a, b}, {b, c}, {c, a}})
                    for (int end = 0; end < 2; ++end)
                        if (std::abs(p.Z() - 30.0 * end) < 1e-6 && std::abs(q.Z() - 30.0 * end) < 1e-6)
                            rim[end] += p.Distance(q);
            }
            // Straight sides are shorter than the arc: by 1 % at 28 degrees a side.
            CHECK(area > 0.99 * around * 20.0 * 30.0);
            CHECK(area < 1.0001 * around * 20.0 * 30.0);
            for (const double length : rim) {
                CHECK(length > 0.99 * around * 20.0);
                CHECK(length < 1.0001 * around * 20.0);
            }
        }
    }
}

TEST_CASE("a tilted bar reads the stress and stretch of theory") {
    // 20 x 10 x 100 mm in plain tension: 4000 N give 20 MPa and 0.01 mm.
    const TopoDS_Shape bar = prism({{0, 0}, {20, 0}, {20, 10}, {0, 10}}, 100);
    for (const auto& [x, y, z] : kTilts) {
        CAPTURE(x);
        CAPTURE(y);
        const gp_Trsf turn = tilt(x, y, z);
        const Part part(BRepBuilderAPI_Transform(bar, turn).Shape(), "tilted_bar");
        const auto end = [&](double height) {
            json points = json::array();
            for (int i = 0; i <= 20; ++i)
                for (int j = 0; j <= 10; ++j) {
                    const gp_Pnt p = gp_Pnt(i, j, height).Transformed(turn);
                    points.push_back({p.X(), p.Y(), p.Z()});
                }
            const gp_Dir n = gp_Dir(0, 0, height > 0 ? 1 : -1).Transformed(turn);
            return json{{"points", points}, {"tol_mm", 2.0},
                        {"face_normal", {n.X(), n.Y(), n.Z()}}, {"perp_tol_mm", 0.05}};
        };
        const gp_Vec pull = gp_Vec(0, 0, 4000).Transformed(turn);
        const json result = fea_run_static(
            {{"step_path", part.step},
             {"mesh_order", 2},
             {"material", {{"E_mpa", 200000.0}, {"nu", 0.3}, {"yield_mpa", 250.0}}},
             {"fixtures", {end(0.0)}},
             {"loads", {{{"faces", end(100.0)}, {"type", "force"},
                         {"vector", {pull.X(), pull.Y(), pull.Z()}}}}}});
        REQUIRE_MESSAGE(result.value("ok", false), result.value("error", ""));
        CHECK_FALSE(says_shape(result));
        CHECK(result["summary"]["max_disp_mm"].get<double>() == doctest::Approx(0.01).epsilon(0.02));
        CHECK(result["summary"]["max_von_mises_mpa"].get<double>() ==
              doctest::Approx(20.0).epsilon(0.05));
    }
}

TopoDS_Shape both(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    TopoDS_Compound pair;
    BRep_Builder builder;
    builder.MakeCompound(pair);
    builder.Add(pair, a);
    builder.Add(pair, b);
    return pair;
}

TEST_CASE("bodies that touch along a line only are meshed each on its own") {
    const TopoDS_Shape plate = BRepAlgoAPI_Cut(
        BRepPrimAPI_MakeBox(gp_Pnt(-20, -20, -5), gp_Pnt(20, 20, 5)).Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, -9), gp_Dir(0, 0, 1)), 8, 18).Shape()).Shape();
    const TopoDS_Shape block = BRepPrimAPI_MakeBox(20, 20, 10).Shape();
    struct Pair { const char* name; TopoDS_Shape shape; int bodies; };
    const Pair pairs[] = {
        // A pin of radius 7 that rests in a bore of radius 8.
        {"pin", both(plate, BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, -1, -12), gp_Dir(0, 0, 1)),
                                                     7, 24).Shape()), 2},
        {"edge", both(block, BRepPrimAPI_MakeBox(gp_Pnt(20, 0, 10), 20, 20, 10).Shape()), 2},
        // The same two blocks with a face in common are one part.
        {"face", both(block, BRepPrimAPI_MakeBox(gp_Pnt(10, 0, 10), 20, 20, 10).Shape()), 1},
    };
    for (const Pair& pair : pairs) {
        const Part part(pair.shape, pair.name);
        MeshOptions options;
        options.target_size_mm = 4.0;
        const MeshOut mesh = mesh_step(part.step, options);
        INFO(pair.name << " " << mesh.error << " " << mesh.note);
        REQUIRE(mesh.ok);
        CHECK(static_cast<int>(mesh.bodies.size()) == pair.bodies);
        CHECK(mesh.fused_groups == 2 - pair.bodies);
        REQUIRE(mesh.departure.measured);
        CHECK_FALSE(mesh.departure.reportable());
    }
}

TEST_CASE("smaller elements at a contact keep the round rims beside it") {
    // A dome of radius 100 that rests on a block, both 20 mm wide.
    const TopoDS_Shape dome = BRepAlgoAPI_Common(
        BRepPrimAPI_MakeSphere(gp_Pnt(0, 0, 110), 100).Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, 9), gp_Dir(0, 0, 1)), 10, 11).Shape()).Shape();
    const Part part(both(dome, BRepPrimAPI_MakeCylinder(10, 9.9).Shape()), "dome");
    for (const double size : {1.0, 1.4}) {
        MeshOptions options;
        options.order = 2;
        options.local_refine.size_mm = size;
        options.local_refine.band_mm = 2.0 * size;
        options.local_refine.max_depth_mm = 3.0 * size;
        for (double x = -4.5; x <= 4.5; x += 0.9)
            for (double y = -4.5; y <= 4.5; y += 0.9)
                for (const double z : {9.9, 110.0 - std::sqrt(1e4 - x * x - y * y)})
                    options.local_refine.points.insert(options.local_refine.points.end(), {x, y, z});
        const MeshOut mesh = mesh_step(part.step, options);
        INFO(size << " " << mesh.error << " " << mesh.note);
        REQUIRE(mesh.ok);
        CHECK(mesh.local_refine_achieved_mm <= 1.02 * size);
        REQUIRE(mesh.departure.measured);
        CHECK_FALSE(mesh.departure.reportable());
        // Every node near the block's upper rim is on it, not inside it.
        int rim = 0;
        for (std::size_t i = 0; i + 2 < mesh.points.size(); i += 3)
            if (const double r = std::hypot(mesh.points[i], mesh.points[i + 1]);
                std::abs(mesh.points[i + 2] - 9.9) < 1e-6 && r > 9.9) {
                ++rim;
                CHECK(std::abs(r - 10.0) < 1e-4);
            }
        CHECK(rim > 20);
    }
}
