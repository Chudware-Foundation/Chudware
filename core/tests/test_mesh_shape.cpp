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

#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakePolygon.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <STEPControl_Writer.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <limits>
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

TEST_CASE("shape check: every study type reports it, and warns when the mesh leaves the part") {
    const Part bar(notched_bar(), "studies");
    json study = study_of(bar.step);
    study["target_size_mm"] = 7.0;
    json thermal = study;
    thermal["loads"] = json::array({{{"faces", study["loads"][0]["faces"]},
                                     {"type", "flux"}, {"magnitude", 1000.0}}});
    json quadratic = study;  // these two refuse linear elements
    quadratic["mesh_order"] = 2;
    json adaptive = study;
    adaptive["adapt"] = {{"max_passes", 1}};
    const std::pair<const char*, json> results[] = {
        {"static", fea_run_static(study)},     {"modal", fea_run_modal(study, 3)},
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
