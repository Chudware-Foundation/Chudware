// Unit tests for the high-cycle fatigue study (chudware::sim::fea_run_fatigue).
//
// OCCT/oracle-free: an inline-meshed unit cube (6 tets) fixed at z=0 and pulled in
// +z gives a finite stress field; we assert the fatigue solver runs and returns the
// documented summary shape — Sut/Sy/Se echoes, lmin/lmax, crit_sigma_a/m, and a
// theories{} block with goodman/gerber/soderberg/asme/morrow each carrying sa_eq_mpa.
// The host (not the engine) finishes FoS / life / reliability from these scalars.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/fea_fatigue.h"
#include "sim/fea_run.h"
#include "sim/sim_cache.h"
#include "sim/sim_cancel.h"

using nlohmann::json;
using chudware::sim::fea_run_fatigue;

using chudware::sim::fea_run_static;
namespace {


struct Tet10Box {
    std::vector<double> points;
    std::vector<int> tets;
    int n_corner = 0;
};

Tet10Box make_tet10_box(int nx, int ny, int nz,
                        double Lx, double Ly, double Lz) {
    Tet10Box mesh;
    const int NX = nx + 1, NY = ny + 1, NZ = nz + 1;
    auto node_id = [&](int i, int j, int k) {
        return (k * NY + j) * NX + i;
    };
    mesh.n_corner = NX * NY * NZ;
    mesh.points.resize(static_cast<size_t>(mesh.n_corner) * 3);
    for (int k = 0; k < NZ; ++k)
        for (int j = 0; j < NY; ++j)
            for (int i = 0; i < NX; ++i) {
                const int id = node_id(i, j, k);
                mesh.points[id * 3 + 0] = Lx * i / nx;
                mesh.points[id * 3 + 1] = Ly * j / ny;
                mesh.points[id * 3 + 2] = Lz * k / nz;
            }

    static const int kCellTets[6][4] = {
        {0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6},
        {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
    std::vector<int> tet4;
    for (int k = 0; k < nz; ++k)
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) {
                const int corners[8] = {
                    node_id(i, j, k), node_id(i + 1, j, k),
                    node_id(i + 1, j + 1, k), node_id(i, j + 1, k),
                    node_id(i, j, k + 1), node_id(i + 1, j, k + 1),
                    node_id(i + 1, j + 1, k + 1),
                    node_id(i, j + 1, k + 1)};
                for (const auto& tet : kCellTets)
                    for (int local : tet) tet4.push_back(corners[local]);
            }

    std::map<std::pair<int, int>, int> edge_mid;
    auto mid_node = [&](int a, int b) {
        const auto edge = std::minmax(a, b);
        const auto found = edge_mid.find(edge);
        if (found != edge_mid.end()) return found->second;
        const int id = static_cast<int>(mesh.points.size() / 3);
        for (int c = 0; c < 3; ++c)
            mesh.points.push_back(
                0.5 * (mesh.points[a * 3 + c] + mesh.points[b * 3 + c]));
        edge_mid.emplace(edge, id);
        return id;
    };
    static const int kEdges[6][2] = {
        {0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    for (size_t e = 0; e < tet4.size() / 4; ++e) {
        const int* tet = &tet4[e * 4];
        for (int local = 0; local < 4; ++local)
            mesh.tets.push_back(tet[local]);
        for (const auto& edge : kEdges)
            mesh.tets.push_back(mid_node(tet[edge[0]], tet[edge[1]]));
    }
    return mesh;
}
// 1x1x1 cube of 6 quadratic tets, fixed face z=0,
// a +z force on the top face. Inline mesh => no STEP path => no overlay packaging.
// Every node of the cube's face at height z, mid-side nodes included.
json cube_face(double z) {
    json points = json::array();
    for (double x : {0.0, 0.5, 1.0})
        for (double y : {0.0, 0.5, 1.0}) points.push_back({x, y, z});
    return {{"points", points}, {"tol_mm", 0.01}};
}
json cube_study(const json& fatigue) {
    json study;
    // Inline mesh: fea_run_static's resolve_mesh expects FLAT points (n*3) and FLAT
    // tets (m*4), not nested per-node/per-elem arrays.
    const Tet10Box cube = make_tet10_box(1, 1, 1, 1.0, 1.0, 1.0);
    study["points"] = cube.points;
    study["tets"] = cube.tets;
    study["nodes_per_elem"] = 10;
    study["material"] = {
        {"E_mpa", 200000.0}, {"nu", 0.29}, {"yield_mpa", 370.0},
        {"ultimate_mpa", 440.0}, {"endurance_mpa", 220.0}};
    // Fix the bottom face (z=0); pull the top face (z=1) in +z.
    study["fixtures"] = json::array({cube_face(0.0)});
    study["loads"] = {{{"type", "force"},
                       {"vector", {0.0, 0.0, 500.0}},
                       {"faces", cube_face(1.0)}}};
    if (!fatigue.is_null()) study["fatigue"] = fatigue;
    return study;
}

const char* kTheories[] = {"goodman", "gerber", "soderberg", "asme", "morrow"};

void check_summary_shape(const json& res) {
    REQUIRE(res.value("ok", false));
    REQUIRE(res.contains("summary"));
    const json& s = res["summary"];
    for (const char* k : {"se_corrected_mpa", "se_base_mpa", "sut_mpa", "sy_mpa",
                          "lmin", "lmax", "crit_sigma_a", "crit_sigma_m", "theories"}) {
        CHECK_MESSAGE(s.contains(k), "missing summary key: ", k);
    }
    REQUIRE(s.contains("theories"));
    const json& t = s["theories"];
    for (const char* name : kTheories) {
        CHECK_MESSAGE(t.contains(name), "missing theory: ", name);
        REQUIRE(t.contains(name));
        CHECK_MESSAGE(t[name].contains("sa_eq_mpa"), "theory missing sa_eq_mpa: ", name);
        CHECK_MESSAGE(t[name].contains("status"),
                      "theory missing capability status: ", name);
    }
    CHECK(res.contains("n_nodes"));
    CHECK(res.contains("n_elems"));
    CHECK(res.contains("n_dof"));
    CHECK(res.contains("solver_notes"));
}

// The largest static von Mises in the field = crit_sigma_a for a fully-reversed cycle.
double crit_sa(const json& res) {
    return res["summary"]["crit_sigma_a"].get<double>();
}

// The weight of something bolted on, acting past the face it is bolted to: the end moves by
// F L^3/3EI + (F e + M) L^2/2EI. The same couple given as "moment" must add the same share.
TEST_CASE("fea_run_static: a force at a point off the face carries its lever arm") {
    const double L = 100.0, b = 10.0, E = 200000.0, force = -50.0, arm = 80.0;
    const Tet10Box mesh = make_tet10_box(20, 2, 2, L, b, b);
    json fixed = json::array(), end = json::array();
    // The middle nodes too: held at the corners of its elements only, the end would give by a tenth.
    for (std::size_t n = 0; n < mesh.points.size() / 3; ++n) {
        const json p = {mesh.points[n * 3], mesh.points[n * 3 + 1], mesh.points[n * 3 + 2]};
        if (std::abs(mesh.points[n * 3]) < 1e-9) fixed.push_back(p);
        if (std::abs(mesh.points[n * 3] - L) < 1e-9) end.push_back(p);
    }
    const auto deflection = [&](const json& extra) {
        json load = {{"type", "force"}, {"vector", {0.0, 0.0, force}},
                     {"faces", {{"points", end}, {"tol_mm", 0.5}}}};
        load.update(extra);
        const json out = fea_run_static(
            {{"points", mesh.points}, {"tets", mesh.tets}, {"nodes_per_elem", 10},
             {"material", {{"E_mpa", E}, {"nu", 0.3}, {"yield_mpa", 250.0}}},
             {"fixtures", {{{"points", fixed}, {"tol_mm", 0.5}}}},
             {"loads", {load}}});
        REQUIRE_MESSAGE(out.value("ok", false), out.dump().substr(0, 400));
        return out["summary"]["max_disp_mm"].get<double>();
    };
    const double EI = E * b * b * b * b / 12.0;
    const double bend = -force * L * L * L / (3.0 * EI);
    const double couple = -force * arm * L * L / (2.0 * EI);
    const json centre = {L, b / 2, b / 2}, past = {L + arm, b / 2, b / 2};
    CHECK(deflection({{"at", centre}}) == doctest::Approx(bend).epsilon(0.03));
    CHECK(deflection({{"at", past}}) == doctest::Approx(bend + couple).epsilon(0.03));
    // r x F = (arm,0,0) x (0,0,force) = (0, -arm*force, 0)
    CHECK(deflection({{"moment", {0.0, -arm * force, 0.0}}}) ==
          doctest::Approx(bend + couple).epsilon(0.03));
}

// Regression for the production tet10 load glue. The load faceset intentionally
// samples only corner nodes; fea_run_static must complete the pick with mid-side
// nodes before depositing tri6 work-equivalent weights.
TEST_CASE("fea_run_static applies tet10 end load through work-equivalent mid-side nodes (Z1)") {
    const double Lx = 100.0, Ly = 10.0, Lz = 10.0;
    const double E = 200000.0, nu = 0.3;
    const double force = 10000.0;
    const double sigma_nom = force / (Ly * Lz);
    const double disp_nom = force * Lx / (Ly * Lz * E);
    const double tol = 0.5;

    struct AxialResult {
        double mid_vm;
        double loaded_end_peak_vm;
        double max_disp;
    };
    auto solve = [&](int nx, int ny, int nz) -> AxialResult {
        const Tet10Box mesh = make_tet10_box(nx, ny, nz, Lx, Ly, Lz);
        const int n_nodes = static_cast<int>(mesh.points.size() / 3);
        json fixture_points = json::array();
        json load_corner_points = json::array();
        for (int nid = 0; nid < n_nodes; ++nid) {
            const double x = mesh.points[nid * 3 + 0];
            const json point = {mesh.points[nid * 3 + 0],
                                mesh.points[nid * 3 + 1],
                                mesh.points[nid * 3 + 2]};
            if (std::abs(x) < 1e-9) fixture_points.push_back(point);
            if (nid < mesh.n_corner && std::abs(x - Lx) < 1e-9)
                load_corner_points.push_back(point);
        }
        REQUIRE_FALSE(fixture_points.empty());
        REQUIRE_FALSE(load_corner_points.empty());

        json study;
        study["points"] = mesh.points;
        study["tets"] = mesh.tets;
        study["nodes_per_elem"] = 10;
        study["material"] =
            {{"E_mpa", E}, {"nu", nu}, {"yield_mpa", 250.0}};
        study["fixtures"] =
            {{{"points", fixture_points}, {"tol_mm", tol}}};
        study["loads"] =
            {{{"type", "force"},
              {"vector", {force, 0.0, 0.0}},
              {"faces",
               {{"points", load_corner_points}, {"tol_mm", tol}}}}};

        const json result = fea_run_static(study);
        REQUIRE_MESSAGE(result.value("ok", false), result.dump());
        const std::vector<double> vm =
            result.at("von_mises").get<std::vector<double>>();
        REQUIRE(vm.size() == static_cast<size_t>(n_nodes));

        bool used_production_consistent_path = false;
        for (const auto& note : result.at("solver_notes"))
            if (note.is_string() &&
                note.get<std::string>().find(
                    "Force spread work-consistently") != std::string::npos)
                used_production_consistent_path = true;
        CHECK(used_production_consistent_path);

        double mid_sum = 0.0;
        int mid_count = 0;
        double loaded_end_peak = 0.0;
        for (int nid = 0; nid < n_nodes; ++nid) {
            const double x = mesh.points[nid * 3 + 0];
            if (std::abs(x - Lx / 2.0) < Lx / 8.0) {
                mid_sum += vm[static_cast<size_t>(nid)];
                ++mid_count;
            }
            if (x > Lx * 7.0 / 8.0)
                loaded_end_peak =
                    std::max(loaded_end_peak, vm[static_cast<size_t>(nid)]);
        }
        REQUIRE(mid_count > 0);
        return {mid_sum / mid_count, loaded_end_peak,
                result.at("summary").at("max_disp_mm").get<double>()};
    };

    const AxialResult coarse = solve(10, 2, 2);
    const AxialResult fine = solve(20, 4, 4);
    CHECK(coarse.mid_vm == doctest::Approx(sigma_nom).epsilon(0.12));
    CHECK(fine.mid_vm == doctest::Approx(sigma_nom).epsilon(0.12));
    CHECK(coarse.loaded_end_peak_vm < 2.0 * sigma_nom);
    CHECK(fine.loaded_end_peak_vm < 2.0 * sigma_nom);
    CHECK(std::abs(fine.loaded_end_peak_vm -
                   coarse.loaded_end_peak_vm) /
              sigma_nom <
          0.50);
    CHECK(coarse.max_disp == doctest::Approx(disp_nom).epsilon(0.15));
    CHECK(fine.max_disp == doctest::Approx(disp_nom).epsilon(0.15));
}

// Regression for the pressure SIGN convention (V&V finding, 2026-09-05). `pressure` is
// documented "MPa, inward": a POSITIVE magnitude pushes INTO the loaded face, i.e. along
// -n_outward. The solver used to deposit +p*integral(N_i n_outward)dA, so +p pulled the
// loaded surface OUTWARD: a bore under +p was externally pressurised and the Lame hoop
// stress came back at -29.6 MPa against the closed form's +33.33. Asserted on a flat
// face, where n_outward is known: +p on the +Z face of a cube must impose a resultant of
// p*A in -Z and push the loaded nodes DOWN. A force of that magnitude distributed
// over this flat face must also reproduce the displacement at every node.
TEST_CASE("pressure load acts along the INWARD face normal (sign convention)") {
    const double p = 10.0;    // MPa on the +Z face of the unit cube
    const double area = 1.0;  // mm2 -> p*area = 10 N total, inward = -Z
    json study;
    study["points"] = {0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0,
                       0, 0, 1, 1, 0, 1, 1, 1, 1, 0, 1, 1};
    study["tets"] = {0, 1, 2, 6, 0, 2, 3, 6, 0, 3, 7, 6,
                     0, 7, 4, 6, 0, 4, 5, 6, 0, 5, 1, 6};
    study["material"] = {{"E_mpa", 200000.0}, {"nu", 0.29}, {"yield_mpa", 370.0}};
    study["fixtures"] = {{{"points", {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}}},
                          {"tol_mm", 0.01}}};
    study["loads"] = {{{"type", "pressure"},
                       {"magnitude", p},
                       {"faces", {{"points", {{0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}}},
                                  {"tol_mm", 0.01}}}}};

    const json pressed = fea_run_static(study);
    REQUIRE_MESSAGE(pressed.value("ok", false), pressed.dump());

    // (1) The applied resultant is p*A along the INWARD normal of the loaded face.
    const auto applied =
        pressed.at("reactions").at("applied_force_n").get<std::vector<double>>();
    REQUIRE(applied.size() == 3);
    CHECK(applied[0] == doctest::Approx(0.0).epsilon(1e-9).scale(p * area));
    CHECK(applied[1] == doctest::Approx(0.0).epsilon(1e-9).scale(p * area));
    CHECK(applied[2] == doctest::Approx(-p * area).epsilon(1e-6));

    // (2) +p COMPRESSES the part: every loaded (z=1) node moves in -Z.
    const auto u = pressed.at("displacement").get<std::vector<double>>();
    REQUIRE(u.size() == 24);
    for (int nid : {4, 5, 6, 7})
        CHECK(u[static_cast<size_t>(nid) * 3 + 2] < -1e-12);

    // The diagonal is shared by two triangles. Its ends carry twice the
    // load of the other corners even though all four nodes lie on one face.
    auto& load = study["loads"][0];
    load.erase("magnitude");
    load["type"] = "force";
    load["vector"] = {0.0, 0.0, -p * area};
    const json forced = fea_run_static(study);
    REQUIRE_MESSAGE(forced.value("ok", false), forced.dump());
    const auto v = forced.at("displacement").get<std::vector<double>>();
    REQUIRE(v.size() == u.size());
    for (size_t i = 0; i < u.size(); ++i)
        CHECK(std::abs(v[i] - u[i]) < 1e-12);
}

TEST_CASE("a force on a face acts through the middle of the CAD face, not of its mesh") {
    json study = cube_study(nullptr);
    json& load = study["loads"][0];
    load["vector"] = {40., 0., 0.};
    const auto solve = [&] {
        const json out = fea_run_static(study);
        REQUIRE_MESSAGE(out.value("ok", false), out.dump());
        return out.at("displacement").get<std::vector<double>>();
    };
    const auto spread = solve();
    load["faces"]["cad_area_mm2"] = 1.0;
    load["faces"]["cad_centroid_mm"] = {0.5, 0.42, 1.0};
    const auto moved = solve();
    load["faces"].erase("cad_centroid_mm");
    load["at"] = {0.5, 0.42, 1.0};
    const auto at = solve();
    double turned = 0.0;
    for (size_t i = 0; i < at.size(); ++i) {
        CHECK(moved[i] == doctest::Approx(at[i]).epsilon(1e-9));
        turned = std::max(turned, std::abs(moved[i] - spread[i]));
    }
    CHECK(turned > 0.0);
}

TEST_CASE("static pressure reports the actual loaded patch independently of equilibrium") {
    json study = cube_study(nullptr);
    auto top = study["loads"][0]["faces"];
    top["selector"] = "top";
    top["cad_area_mm2"] = 1.0;
    study["loads"][0]["vector"] = {0., 0., -1.};
    study["loads"].push_back({{"type", "pressure"}, {"magnitude", 10.}, {"faces", top}});
    auto& faces = study["loads"][1]["faces"];

    SUBCASE("one of two triangles is missed but the solver still balances") {
        // The corner (0, 1) and the middles of its two edges.
        for (int i : {5, 2, 1}) faces["points"].erase(i);
        const auto out = fea_run_static(study);
        REQUIRE_MESSAGE(out.value("ok", false), out.dump());
        const auto& checks = out.at("mesh_quality").at("pressure_area");
        REQUIRE(checks.size() == 1);
        const auto& patch = checks.at(0);
        CHECK(patch.at("load") == 1);
        CHECK(patch.at("mesh_area_mm2").get<double>() == doctest::Approx(0.5));
        CHECK(patch.at("cad_area_mm2") == 1.);
        CHECK(patch.at("coverage").get<double>() == doctest::Approx(0.5));
        CHECK(patch.at("applied_force_n").at(2).get<double>() == doctest::Approx(-5.));
        CHECK(out.at("reactions").at("applied_force_n").at(2).get<double>() ==
              doctest::Approx(-6.));
        CHECK(out.at("reactions").at("reaction_force_n").at(2).get<double>() ==
              doctest::Approx(6.));
        CHECK(out.at("reactions").at("equilibrium_error_pct").get<double>() < 1e-6);
        REQUIRE(out.contains("warnings"));
        CHECK(out.at("warnings").dump().find("Pressure on load 2 (top) acts on 50.0% of the CAD face area") != std::string::npos);
    }
    SUBCASE("two perpendicular faces contribute to different force components") {
        json right{{"points", {{1, 0, 0}, {1, 1, 0}, {1, 0, 1}, {1, 1, 1}}},
                   {"tol_mm", 0.01}, {"cad_area_mm2", 1.}};
        faces = {{"facesets", json::array({top, right})}};
        const auto out = fea_run_static(study);
        REQUIRE_MESSAGE(out.value("ok", false), out.dump());
        const auto& patch = out.at("mesh_quality").at("pressure_area").at(0);
        CHECK(patch.at("mesh_area_mm2").get<double>() == doctest::Approx(2.));
        CHECK(patch.at("coverage").get<double>() == doctest::Approx(1.));
        const auto& f = patch.at("applied_force_n");
        CHECK(f.at(0).get<double>() == doctest::Approx(-10.));
        CHECK(std::abs(f.at(1).get<double>()) < 1e-12);
        CHECK(f.at(2).get<double>() == doctest::Approx(-10.));
        CHECK(out.value("warnings", json::array()).dump().find("pressure_area") ==
              std::string::npos);
    }
    SUBCASE("excess area warns and separate pressures retain their signs") {
        faces["cad_area_mm2"] = 0.5;
        study["loads"].push_back({{"type", "pressure"}, {"magnitude", -4.}, {"faces", top}});
        const auto out = fea_run_static(study);
        REQUIRE_MESSAGE(out.value("ok", false), out.dump());
        const auto& checks = out.at("mesh_quality").at("pressure_area");
        REQUIRE(checks.size() == 2);
        CHECK(checks.at(0).at("coverage").get<double>() == doctest::Approx(2.));
        CHECK(checks.at(1).at("coverage").get<double>() == doctest::Approx(1.));
        CHECK(checks.at(0).at("applied_force_n").at(2).get<double>() == doctest::Approx(-10.));
        CHECK(checks.at(1).at("applied_force_n").at(2).get<double>() == doctest::Approx(4.));
        CHECK(out.at("warnings").dump().find("200.0%") != std::string::npos);
    }
    SUBCASE("without CAD evidence the solver cannot claim full coverage") {
        faces.erase("cad_area_mm2");
        const auto out = fea_run_static(study);
        REQUIRE_MESSAGE(out.value("ok", false), out.dump());
        const auto& patch = out.at("mesh_quality").at("pressure_area").at(0);
        CHECK(patch.at("mesh_area_mm2").get<double>() == doctest::Approx(1.));
        CHECK_FALSE(patch.contains("coverage"));
        CHECK_FALSE(patch.contains("cad_area_mm2"));
    }
}

TEST_CASE("a modal study with a load needs supports and quadratic elements") {
    json study = {{"points", {0, 0, 0, 10, 0, 0, 0, 10, 0, 0, 0, 10}},
                  {"tets", {0, 1, 2, 3}},
                  {"material", {{"E_mpa", 200000.0}, {"nu", 0.3}, {"density_g_cm3", 7.85}}},
                  {"fixtures", {{{"points", {{0, 0, 0}, {10, 0, 0}, {0, 10, 0}}}, {"tol_mm", 0.1}}}}};
    const json plain = chudware::sim::fea_run_modal(study, 1);
    REQUIRE_MESSAGE(plain.value("ok", false), plain.dump());
    CHECK_FALSE(plain.contains("steady_load"));
    study["loads"] = {{{"type", "force"}, {"vector", {0, 0, -100}},
                       {"faces", {{"points", {{0, 0, 10}}}, {"tol_mm", 0.1}}}}};
    const json loaded = chudware::sim::fea_run_modal(study, 1);
    CHECK(loaded.value("error", "").find("quadratic elements") != std::string::npos);
    json free = study;
    free["fixtures"] = json::array();
    CHECK(chudware::sim::fea_run_modal(free, 1).value("error", "").find("needs fixtures") != std::string::npos);
    study["loads"] = json::array();
    CHECK(chudware::sim::fea_run_modal(study, 1)["freqs_hz"] == plain["freqs_hz"]);
    study["rotation"] = {{"axis", {0, 0, 1}}, {"rpm", 100}};
    CHECK(chudware::sim::fea_run_modal(study, 1).value("error", "").find("quadratic elements") != std::string::npos);
}

TEST_CASE("public FEA run wrappers return JSON failures for malformed mesh setup") {
    json malformed_mesh = {
        {"points", {0.0, 0.0, 0.0, 1.0, 0.0, 0.0,
                    0.0, 1.0, 0.0, 0.0, 0.0, "not-a-number"}},
        {"tets", {0, 1, 2, 3}}};

    json static_study = malformed_mesh;
    static_study["material"] =
        {{"E_mpa", 200000.0}, {"nu", 0.3}, {"yield_mpa", 250.0}};
    static_study["fixtures"] =
        {{{"points", {{0.0, 0.0, 0.0}}}, {"tol_mm", 0.1}}};
    static_study["loads"] =
        {{{"type", "force"},
          {"vector", {1.0, 0.0, 0.0}},
          {"faces",
           {{"points", {{1.0, 0.0, 0.0}}}, {"tol_mm", 0.1}}}}};
    const json static_result = fea_run_static(static_study);
    CHECK_FALSE(static_result.value("ok", true));
    CHECK(static_result.value("error", std::string()).find(
              "invalid study JSON") != std::string::npos);

    json modal_study = malformed_mesh;
    modal_study["material"] = {{"E_mpa", 200000.0},
                                {"nu", 0.3},
                                {"density_g_cm3", 7.85}};
    const json modal_result = chudware::sim::fea_run_modal(modal_study, 1);
    CHECK_FALSE(modal_result.value("ok", true));
    CHECK(modal_result.value("error", std::string()).find(
              "invalid study JSON") != std::string::npos);

    json thermal_study = malformed_mesh;
    thermal_study["material"] = {{"k_w_mk", 45.0}};
    const json thermal_result =
        chudware::sim::fea_run_thermal(thermal_study);
    CHECK_FALSE(thermal_result.value("ok", true));
    CHECK(thermal_result.value("error", std::string()).find(
              "invalid study JSON") != std::string::npos);

    json wrong_mesh_option = static_study;
    wrong_mesh_option.erase("points");
    wrong_mesh_option.erase("tets");
    wrong_mesh_option["step_path"] = "/does/not/need/to/exist.step";
    wrong_mesh_option["fineness"] = "fine";
    const json option_result = fea_run_static(wrong_mesh_option);
    CHECK_FALSE(option_result.value("ok", true));
    CHECK(option_result.value("error", std::string()).find(
              "invalid study JSON") != std::string::npos);
}

TEST_CASE("fully reversed: sa_eq == sa for every theory (sm == 0)") {
    // lmin=-1, lmax=1: sa = sigma, sm = 0 => no mean-stress penalty anywhere.
    json res = fea_run_fatigue(cube_study(json{{"se_corrected_mpa", 200.0},
                                               {"ultimate_mpa", 440.0},
                                               {"yield_mpa", 370.0},
                                               {"lmin", -1.0},
                                               {"lmax", 1.0}}));
    check_summary_shape(res);
    CHECK(res["summary"]["lmin"].get<double>() == doctest::Approx(-1.0));
    CHECK(res["summary"]["lmax"].get<double>() == doctest::Approx(1.0));
    CHECK(res["summary"]["crit_sigma_m"].get<double>() == doctest::Approx(0.0));
    CHECK(res["summary"]["se_corrected_mpa"].get<double>() == doctest::Approx(200.0));
    CHECK(res["summary"]["sut_mpa"].get<double>() == doctest::Approx(440.0));
    CHECK(res["summary"]["sy_mpa"].get<double>() == doctest::Approx(370.0));

    const double sa = crit_sa(res);
    CHECK(sa > 0.0);
    // With sm == 0, every theory's sa_eq collapses to sa.
    const json& t = res["summary"]["theories"];
    for (const char* name : kTheories) {
        CHECK_MESSAGE(t[name]["sa_eq_mpa"].get<double>() == doctest::Approx(sa).epsilon(1e-4),
                      "sa_eq != sa for theory: ", name);
    }
}

TEST_CASE("zero-based: positive mean -> mean-stress penalty; gerber < goodman") {
    // lmin=0, lmax=1: sa = sigma/2, sm = sigma/2 (positive mean everywhere). The cube
    // load drives a very high peak stress (crit sa~5e4 MPa), so use strengths large
    // enough that sm_eff/Sut stays well below 1 and the mean-stress denominators are
    // valid (otherwise every theory saturates at the 1e9 "fails" sentinel and the
    // gerber<goodman ordering is lost).
    json res = fea_run_fatigue(cube_study(json{{"se_corrected_mpa", 40000.0},
                                               {"ultimate_mpa", 100000.0},
                                               {"yield_mpa", 80000.0},
                                               {"lmin", 0.0},
                                               {"lmax", 1.0}}));
    check_summary_shape(res);
    CHECK(res["summary"]["crit_sigma_m"].get<double>() > 0.0);
    CHECK(res["summary"]["crit_sigma_a"].get<double>() > 0.0);
    // The peak lies at the clamped edge, where the stress acts in several directions: the mean pulls
    // with less than its von Mises stress, which equals the amplitude for a zero-based cycle.
    CHECK(res["summary"]["crit_sigma_m"].get<double>() < res["summary"]["crit_sigma_a"].get<double>());

    const json& t = res["summary"]["theories"];
    const double sa = res["summary"]["crit_sigma_a"].get<double>();
    const double goodman = t["goodman"]["sa_eq_mpa"].get<double>();
    const double gerber = t["gerber"]["sa_eq_mpa"].get<double>();
    // Positive mean stress raises the equivalent reversed stress above the raw sa.
    for (const char* name : kTheories) {
        CHECK_MESSAGE(t[name]["sa_eq_mpa"].get<double>() >= sa,
                      "sa_eq < sa under positive mean for theory: ", name);
    }
    // Mean-stress penalty: goodman strictly above sa.
    CHECK(goodman > sa);
    // Gerber is less conservative than Goodman (parabola sits above the line).
    CHECK(gerber < goodman);
}

TEST_CASE("the same cycle scores the same whichever way the load is written") {
    // A 1 mm^2 bar at 200 MPa, nu = 0, so the stress is uniform and every theory has a
    // closed form: sa = sm = 100 MPa over 0..200 MPa.
    const auto run = [](double force, double lmin, double lmax) {
        json study = cube_study(json{{"se_corrected_mpa", 300.0},
                                     {"ultimate_mpa", 800.0},
                                     {"yield_mpa", 600.0},
                                     {"lmin", lmin},
                                     {"lmax", lmax}});
        study["material"]["nu"] = 0.0;
        study["loads"] = {{{"type", "pressure"},
                           {"magnitude", -force},
                           {"faces", cube_face(1.0)}}};
        const json out = fea_run_fatigue(study);
        REQUIRE_MESSAGE(out.value("ok", false), out.dump());
        return out;
    };
    const double sa = 100.0, sm = 100.0, sut = 800.0, sy = 600.0;
    const std::map<std::string, double> exact = {
        {"goodman", sa / (1.0 - sm / sut)},
        {"gerber", sa / (1.0 - sm * sm / (sut * sut))},
        {"soderberg", sa / (1.0 - sm / sy)},
        {"asme", sa / std::sqrt(1.0 - sm * sm / (sy * sy))},
        {"morrow", sa / (1.0 - sm / (sut + 345.0))}};
    for (const json& out : {run(200.0, 0.0, 1.0), run(-200.0, -1.0, 0.0)}) {
        CHECK(out["summary"]["cycle_ends"] == "scaled");
        CHECK(out["summary"]["crit_sigma_m"].get<double>() == doctest::Approx(sm).epsilon(1e-6));
        for (const auto& [name, value] : exact)
            CHECK_MESSAGE(out["summary"]["theories"][name]["sa_eq_mpa"].get<double>() ==
                              doctest::Approx(value).epsilon(1e-6), name);
    }
    // Pressed from 0 to 200 MPa, the mean opens no crack: the same amplitude, without the penalty.
    for (const json& out : {run(-200.0, 0.0, 1.0), run(200.0, -1.0, 0.0)}) {
        CHECK(out["summary"]["crit_sigma_a"].get<double>() == doctest::Approx(sa).epsilon(1e-6));
        CHECK(std::abs(out["summary"]["crit_sigma_m"].get<double>()) < 1e-4);
        CHECK(out["summary"]["max_cycle_stress_mpa"].get<double>() == doctest::Approx(200.0).epsilon(1e-6));
        for (const char* name : kTheories)
            CHECK_MESSAGE(out["summary"]["theories"][name]["sa_eq_mpa"].get<double>() ==
                              doctest::Approx(sa).epsilon(1e-5), name);
    }
}

TEST_CASE("a mean stress counts as far as it pulls") {
    // Pulled along x and pressed along y. The mean pulls with half the pull on x, less than half the
    // von Mises stress. With the load turned round, the pull is the one along y.
    const auto face = [](int axis, double at) {
        json points = json::array();
        for (double a : {0.0, 0.5, 1.0})
            for (double b : {0.0, 0.5, 1.0}) {
                std::array<double, 3> p{};
                p[axis] = at;
                p[(axis + 1) % 3] = a;
                p[(axis + 2) % 3] = b;
                points.push_back(p);
            }
        return json{{"points", points}, {"tol_mm", 0.01}};
    };
    const double pull = 120.0, press = 80.0, sut = 800.0;
    const double mises = std::sqrt(pull * pull + pull * press + press * press);
    for (const double sign : {1.0, -1.0}) {
        json study = cube_study(json{{"se_corrected_mpa", 300.0}, {"ultimate_mpa", sut}, {"yield_mpa", 600.0},
                                     {"lmin", 0.0}, {"lmax", 1.0}});
        study["fixtures"] = json::array();
        for (int axis = 0; axis < 3; ++axis) {
            json roller = face(axis, 0.0);
            roller["dofs"] = json::array({axis});
            study["fixtures"].push_back(roller);
        }
        study["loads"] = {{{"type", "pressure"}, {"magnitude", -sign * pull}, {"faces", face(0, 1.0)}},
                          {{"type", "pressure"}, {"magnitude", sign * press}, {"faces", face(1, 1.0)}}};
        const json out = fea_run_fatigue(study);
        REQUIRE_MESSAGE(out.value("ok", false), out.dump());
        const double mean = 0.5 * (sign > 0.0 ? pull : press);
        CHECK(out["summary"]["crit_sigma_a"].get<double>() == doctest::Approx(0.5 * mises).epsilon(1e-5));
        CHECK(out["summary"]["crit_sigma_m"].get<double>() == doctest::Approx(mean).epsilon(1e-5));
        CHECK(out["summary"]["theories"]["goodman"]["sa_eq_mpa"].get<double>() ==
              doctest::Approx(0.5 * mises / (1.0 - mean / sut)).epsilon(1e-5));
    }
}

TEST_CASE("parts that touch: both ends of the load cycle are solved") {
    // Two posts of 1 mm^2 and 10 mm in line, 0.001 mm apart. The lower one stands on the ground, the
    // upper one hangs from the ceiling, and 200 N act on the end of the upper one.
    //   down: the gap closes and both carry: 110 MPa of tension above, 90 MPa of compression below
    //   up:   the upper post alone: 200 MPa of compression
    const double gap = 0.001;
    const Tet10Box post = make_tet10_box(1, 1, 5, 1.0, 1.0, 10.0);
    const auto study = [&](double force, double lmin, double lmax, bool hangs = true) {
        json s = cube_study(json{{"se_corrected_mpa", 300.0}, {"ultimate_mpa", 800.0}, {"yield_mpa", 600.0},
                                 {"lmin", lmin}, {"lmax", lmax}});
        std::vector<double> points = post.points;
        std::vector<int> tets = post.tets;
        const int n = int(post.points.size() / 3);
        for (int i = 0; i < n; ++i)
            points.insert(points.end(), {post.points[3 * i], post.points[3 * i + 1], post.points[3 * i + 2] + 10.0 + gap});
        for (int t : post.tets) tets.push_back(t + n);
        const auto picked = [&](int axis, double at, int from) {
            json chosen = json::array();
            for (int i = from; i < from + n; ++i)
                if (std::abs(points[3 * i + axis] - at) < 1e-9)
                    chosen.push_back({points[3 * i], points[3 * i + 1], points[3 * i + 2]});
            return json{{"points", chosen}, {"tol_mm", 1e-4}};
        };
        s["fixtures"] = json::array({picked(2, 0.0, 0)});
        if (hangs) s["fixtures"].push_back(picked(2, 20.0 + gap, n));
        for (int axis = 0; !hangs && axis < 2; ++axis) {  // free to move along z only
            json roller = picked(axis, 0.0, n);
            roller["dofs"] = json::array({axis});
            s["fixtures"].push_back(roller);
        }
        s["loads"] = {{{"type", "force"}, {"vector", {0.0, 0.0, -force}}, {"faces", picked(2, 10.0 + gap, n)}}};
        s["material"]["nu"] = 0.0;
        s["contact"] = {{"enabled", true}, {"max_gap_mm", 0.01}};
        s["points"] = points;
        s["tets"] = tets;
        return s;
    };
    const auto run = [&](double force, double lmin, double lmax) {
        const json out = fea_run_fatigue(study(force, lmin, lmax));
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", std::string()));
        CHECK(out["summary"]["cycle_ends"] == "solved");
        return out["summary"];
    };
    const auto goodman = [](const json& s) { return s["theories"]["goodman"]["sa_eq_mpa"].get<double>(); };
    // From 110 MPa of tension to 200 MPa of compression. Turning the first solve round gave 110.
    for (const double force : {200.0, -200.0}) {
        const json s = run(force, -1.0, 1.0);
        CHECK(s["crit_sigma_a"].get<double>() == doctest::Approx(155.0).epsilon(0.01));
        CHECK(std::abs(s["crit_sigma_m"].get<double>()) < 0.5);
        CHECK(goodman(s) == doctest::Approx(155.0).epsilon(0.01));
        CHECK(s["max_cycle_stress_mpa"].get<double>() == doctest::Approx(200.0).epsilon(0.01));
    }
    // Load and no load: nothing presses at the unloaded end.
    CHECK(goodman(run(200.0, 0.0, 1.0)) == doctest::Approx(55.0 / (1.0 - 55.0 / 800.0)).epsilon(0.01));
    CHECK(goodman(run(-200.0, 0.0, 1.0)) == doctest::Approx(100.0).epsilon(0.01));
    // Half the load closes the gap too: 60 MPa of tension, not half of 110.
    const json half = run(200.0, 0.5, 1.0);
    CHECK(half["crit_sigma_a"].get<double>() == doctest::Approx(25.0).epsilon(0.01));
    CHECK(half["crit_sigma_m"].get<double>() == doctest::Approx(85.0).epsilon(0.01));

    // Only resting on the lower post, the upper one flies off when the load turns round.
    const json rests = fea_run_fatigue(study(200.0, 0.0, 1.0, false));
    CHECK_MESSAGE(rests.value("ok", false), rests.value("error", std::string()));
    const json off = fea_run_fatigue(study(200.0, -1.0, 1.0, false));
    CHECK_FALSE(off.value("ok", true));
    CHECK_MESSAGE(off.value("error", std::string()).find("at -1 times the loads") != std::string::npos,
                  off.value("error", std::string()));
}

// An arm 120 mm long, 20 wide and 10 high, held at one end, with the load at the other. Stops of 10 mm stand
// under it, each `from` the held end and `gap` below.
struct StoppedArm {
    struct Stop { double from, gap; };
    std::vector<double> points;
    std::vector<int> tets;
    std::vector<Stop> stops;

    explicit StoppedArm(std::vector<Stop> under, int fine = 1) : stops(std::move(under)) {
        const Tet10Box arm = make_tet10_box(12 * fine, 4 * fine, 2 * fine, 120.0, 20.0, 10.0),
                        stop = make_tet10_box(2 * fine, 4 * fine, 2 * fine, 10.0, 20.0, 20.0);
        points = arm.points;
        tets = arm.tets;
        for (const Stop& s : stops) {
            const int n = int(points.size() / 3);
            for (std::size_t i = 0; i < stop.points.size(); i += 3)
                points.insert(points.end(), {stop.points[i] + s.from, stop.points[i + 1], stop.points[i + 2] - 20.0 - s.gap});
            for (int t : stop.tets) tets.push_back(t + n);
        }
    }
    json nodes_at(int axis, double at) const {
        json chosen = json::array();
        for (std::size_t i = 0; i < points.size(); i += 3)
            if (std::abs(points[i + axis] - at) < 1e-9) chosen.push_back({points[i], points[i + 1], points[i + 2]});
        return json{{"points", chosen}, {"tol_mm", 1e-4}};
    }
    json study(double force, double lmin) const {
        json s = cube_study(json{{"se_corrected_mpa", 300.0}, {"ultimate_mpa", 800.0}, {"yield_mpa", 600.0},
                                 {"lmin", lmin}, {"lmax", 1.0}});
        s["fixtures"] = json::array({nodes_at(0, 0.0)});
        for (const Stop& stop : stops) s["fixtures"].push_back(nodes_at(2, -20.0 - stop.gap));
        s["loads"] = {{{"type", "force"}, {"vector", {0.0, 0.0, -force}}, {"faces", nodes_at(0, 120.0)}}};
        s["material"]["nu"] = 0.0;
        s["contact"] = {{"enabled", true}, {"max_gap_mm", 2.0}};
        s["points"] = points;
        s["tets"] = tets;
        return s;
    }
};

TEST_CASE("an arm that meets a stop is stressed most just then") {
    // With the stop under its middle it touches, by beam theory, at P1 = 48 E I g / (5 L^3) = 185 N with 66.7 MPa
    // at its root. From then on the stop turns the load round: the root loses a quarter of what it gained before.
    const double L = 120.0, b = 20.0, h = 10.0, gap = 0.1, E = 200000.0;
    const double touch = 48.0 * E * (b * h * h * h / 12.0) * gap / (5.0 * L * L * L);
    const double root = 6.0 * touch * L / (b * h * h);
    const StoppedArm arm({{50.0, gap}});
    const auto run = [&](double force, double lmin) {
        const json out = fea_run_fatigue(arm.study(force, lmin));
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", std::string()));
        CHECK(out.value("warnings", json::array()).dump().find("two_stress_cycles") == std::string::npos);
        return out["summary"];
    };
    for (const double times : {1.3, 1.6}) {
        CAPTURE(times);
        const json s = run(times * touch, 0.0);
        CHECK(s["max_cycle_stress_mpa"].get<double>() == doctest::Approx(root).epsilon(0.02));
        CHECK(s["crit_sigma_a"].get<double>() == doctest::Approx(0.5 * root).epsilon(0.02));
        CHECK(s["crit_sigma_m"].get<double>() == doctest::Approx(0.5 * root).epsilon(0.02));
        CHECK(s["crit_loads"][0].get<double>() == 0.0);
        CHECK(s["crit_loads"][1].get<double>() == doctest::Approx(1.0 / times).epsilon(0.02));
        // At full load there is less.
        const json end = chudware::sim::fea_run_static(arm.study(times * touch, 0.0));
        REQUIRE_MESSAGE(end.value("ok", false), end.value("error", std::string()));
        CHECK(end["summary"]["max_von_mises_raw_mpa"].get<double>() < (times > 1.5 ? 0.88 : 0.95) * root);
    }
    // Turned round it lifts off, and the root swings from the full load to the touch.
    const json s = run(1.6 * touch, -1.0);
    CHECK(s["crit_sigma_a"].get<double>() == doctest::Approx(0.5 * 2.6 * root).epsilon(0.02));
    CHECK(s["max_cycle_stress_mpa"].get<double>() == doctest::Approx(1.6 * root).epsilon(0.02));
    // Pushed far onto the stop, the middle of the arm counts, and it is stressed most at the end.
    const json pressed = run(3.0 * touch, 0.0);
    CHECK(pressed["crit_loads"] == json::array({0.0, 1.0}));
    CHECK(pressed["crit_sigma_a"].get<double>() == doctest::Approx(0.5 * 1.5 * root).epsilon(0.03));
}

TEST_CASE("an arm over two stops: the worst load is the one that a sweep finds") {
    const StoppedArm arm({{30.0, 0.03}, {95.0, 0.56}});
    const double force = 1300.0;
    double highest = 0.0, at = 0.0;
    for (int k = 1; k <= 25; ++k) {
        json one = arm.study(force * k / 25.0, 0.0);
        one["inside_cycle"] = true;
        const json out = chudware::sim::fea_run_static(one);
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", std::string()));
        const double stress = out["summary"]["max_von_mises_raw_mpa"].get<double>();
        if (stress > highest) { highest = stress; at = k / 25.0; }
    }
    const json life = fea_run_fatigue(arm.study(force, 0.0));
    REQUIRE_MESSAGE(life.value("ok", false), life.value("error", std::string()));
    CHECK(at < 0.8);
    CHECK(life["summary"]["crit_loads"][1].get<double>() == doctest::Approx(at).epsilon(0.05));
    CHECK(life["summary"]["max_cycle_stress_mpa"].get<double>() > 0.995 * highest);
    CHECK(life["summary"]["max_cycle_stress_mpa"].get<double>() < 1.03 * highest);
    CHECK(life["summary"]["cycle_loads"].size() <= 6);
}

TEST_CASE("a static study says when the stress was higher before the full load") {
    const double touch = 185.185, root = 66.667;  // as for the arm that meets a stop
    const auto run = [](const StoppedArm& arm, double force) {
        const json out = chudware::sim::fea_run_static(arm.study(force, 0.0));
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", std::string()));
        const bool told = out.value("warnings", json::array()).dump().find("stress_higher_before") != std::string::npos;
        CHECK(told == out["summary"].contains("higher_before"));
        return out["summary"];
    };
    const StoppedArm arm({{50.0, 0.1}});
    const json s = run(arm, 1.6 * touch);
    REQUIRE(s.contains("higher_before"));
    CHECK(s["higher_before"]["load"].get<double>() == doctest::Approx(1.0 / 1.6).epsilon(0.02));
    CHECK(s["higher_before"]["max_von_mises_mpa"].get<double>() == doctest::Approx(root).epsilon(0.02));
    CHECK(s["higher_before"]["min_fos"].get<double>() == doctest::Approx(370.0 / root).epsilon(0.02));
    CHECK(s["max_von_mises_mpa"].get<double>() == doctest::Approx(0.85 * root).epsilon(0.02));
    // Before it touches, and far past that, the end counts.
    CHECK_FALSE(run(arm, 0.9 * touch).contains("higher_before"));
    CHECK_FALSE(run(arm, 3.0 * touch).contains("higher_before"));
    // The sharp edge of a stop near the tip reads more at the full load than the root did before. That follows the
    // mesh, so the root counts: 182.9 N bend the arm down by the 0.2 mm at 90 mm, with 65.8 MPa at the root.
    const json edge = run(StoppedArm({{80.0, 0.2}}, 2), 3.5 * 182.9);
    CHECK(edge["max_von_mises_mpa"].get<double>() > 1.04 * 65.8);
    REQUIRE(edge.contains("higher_before"));
    CHECK(edge["higher_before"]["max_von_mises_mpa"].get<double>() == doctest::Approx(65.8).epsilon(0.03));
    // Over two stops the stress rises, falls and rises again. The highest of 40 loads one by one was 36.6 MPa at
    // 15 % and 55.1 MPa at 17 %.
    const json twice = run(StoppedArm({{20.0, 0.01548}, {95.0, 0.15890}}), 735.0);
    REQUIRE(twice.contains("higher_before"));
    CHECK(twice["higher_before"]["max_von_mises_mpa"].get<double>() == doctest::Approx(36.6).epsilon(0.02));
    const json steep = run(StoppedArm({{30.0, 0.06317}, {95.0, 0.21706}}), 883.0);
    REQUIRE(steep.contains("higher_before"));
    CHECK(steep["higher_before"]["max_von_mises_mpa"].get<double>() == doctest::Approx(55.1).epsilon(0.02));
}

TEST_CASE("an arm bent over a sharp edge is judged by the stress beside it") {
    // The arm rests on the far edge of its stop, 60 mm from its tip. Beam theory: F * 60 mm / (b h^2 / 6).
    const double force = 2000.0, beam = force * 60.0 / (20.0 * 10.0 * 10.0 / 6.0);
    json last;
    double coarse = 0.0;
    for (const int fine : {1, 2}) {
        const json out = chudware::sim::fea_run_static(StoppedArm({{50.0, 0.1}}, fine).study(force, 0.0));
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", std::string()));
        last = out["summary"];
        INFO(last.dump());
        CHECK(last["peak_stress_converges"] == false);
        CHECK(out["warnings"].dump().find("contact_edge_peak") != std::string::npos);
        const json& rest = last["contact_edges"]["elsewhere"];
        CHECK(rest["max_von_mises_mpa"].get<double>() == doctest::Approx(beam).epsilon(0.04));
        CHECK(rest["min_fos"].get<double>() == doctest::Approx(370.0 / beam).epsilon(0.04));
        CHECK(last["max_von_mises_away_from_contact_edges_mpa"].get<double>() ==
              doctest::Approx(rest["max_von_mises_mpa"].get<double>()).epsilon(1e-4));
        if (fine == 1) coarse = last["max_von_mises_mpa"].get<double>();
    }
    CHECK(last["max_von_mises_mpa"].get<double>() > 1.2 * coarse);  // the peak itself follows the mesh
    CHECK(last["min_fos"].get<double>() < 0.9);                     // and would call the part broken

    // The highest stress is at the root here, so it stands.
    const json root = chudware::sim::fea_run_static(StoppedArm({{50.0, 0.1}}, 2).study(296.0, 0.0));
    REQUIRE(root.value("ok", false));
    CHECK_FALSE(root["summary"].contains("peak_stress_converges"));
    CHECK_FALSE(root["summary"].contains("min_fos_note"));
    CHECK(root["warnings"].dump().find("contact_edge_stress") != std::string::npos);

    // A life says the same about its worst point.
    const json life = chudware::sim::fea_run_fatigue(StoppedArm({{50.0, 0.1}}, 2).study(900.0, 0.0));
    REQUIRE_MESSAGE(life.value("ok", false), life.value("error", std::string()));
    const json& edges = life["summary"]["contact_edges"];
    INFO(life["summary"].dump());
    REQUIRE(edges["elsewhere"].contains("theories"));
    CHECK(edges["elsewhere"]["max_cycle_stress_mpa"].get<double>() == doctest::Approx(0.45 * beam).epsilon(0.03));
    CHECK(life["summary"]["max_cycle_stress_mpa"].get<double>() > 0.48 * beam);
}

TEST_CASE("a fatigue study refuses a material that yields") {
    json study = cube_study(json{{"ultimate_mpa", 440.0}, {"yield_mpa", 370.0}});
    study["material"]["plasticity"] = {{"yield_mpa", 370.0}, {"hardening_mpa", 1000.0}};
    const json out = fea_run_fatigue(study);
    CHECK_FALSE(out.value("ok", true));
    CHECK(out.value("error", std::string()).find("stays elastic") != std::string::npos);
}

TEST_CASE("a part that yields on the first load gets no fatigue life") {
    // A 1 mm^2 bar of A36 (yield 250, ultimate 400 MPa), nu = 0, so the stress is uniform.
    const auto run = [](double force, double lmin, double lmax, bool with_yield = true) {
        json fatigue = {{"se_corrected_mpa", 200.0}, {"ultimate_mpa", 400.0}, {"lmin", lmin}, {"lmax", lmax}};
        if (with_yield) fatigue["yield_mpa"] = 250.0;
        json study = cube_study(fatigue);
        study["material"]["nu"] = 0.0;
        if (!with_yield) study["material"].erase("yield_mpa");
        study["loads"] = {{{"type", "pressure"}, {"magnitude", -force}, {"faces", cube_face(1.0)}}};
        const json out = fea_run_fatigue(study);
        REQUIRE_MESSAGE(out.value("ok", false), out.dump());
        return out;
    };
    const auto warned = [](const json& out) {
        return out.value("warnings", json::array()).dump().find("first_cycle_yield") != std::string::npos;
    };
    // 140 to 260 MPa: sa = 60, sm = 200, Goodman 60/(1 - 200/400) = 120, well under the endurance
    // limit of 200. Yet the bar yields at 250 the first time it is loaded.
    const json over = run(260.0, 140.0 / 260.0, 1.0);
    CHECK(over["summary"]["theories"]["goodman"]["sa_eq_mpa"].get<double>() == doctest::Approx(120.0).epsilon(1e-6));
    CHECK(over["summary"]["max_cycle_stress_mpa"].get<double>() == doctest::Approx(260.0).epsilon(1e-6));
    CHECK(over["summary"]["yield_fos"].get<double>() == doctest::Approx(250.0 / 260.0).epsilon(1e-4));
    CHECK(warned(over));
    // The larger end of the cycle counts, whichever way it points.
    const json reversed = run(260.0, -1.0, 0.5);
    CHECK(reversed["summary"]["yield_fos"].get<double>() == doctest::Approx(250.0 / 260.0).epsilon(1e-4));
    CHECK(warned(reversed));
    const json under = run(240.0, 0.5, 1.0);
    CHECK(under["summary"]["yield_fos"].get<double>() == doctest::Approx(250.0 / 240.0).epsilon(1e-4));
    CHECK_FALSE(warned(under));
    // Without a yield strength it cannot be checked, and the result says so.
    const json unknown = run(260.0, 0.5, 1.0, false);
    CHECK(unknown["summary"]["yield_fos"].is_null());
    CHECK(unknown["solver_notes"].dump().find("not checked whether the part yields") != std::string::npos);
}

TEST_CASE("a column that yields before it buckles says so") {
    // 1000 N on 10 x 10 mm is 10 MPa, and Euler gives 10.28 times that load for 200 mm.
    const Tet10Box column = make_tet10_box(3, 3, 50, 10.0, 10.0, 200.0);
    const auto end = [&](double z) {
        json points = json::array();
        for (size_t n = 0; n < column.points.size() / 3; ++n)
            if (column.points[3 * n + 2] == z)
                points.push_back({column.points[3 * n], column.points[3 * n + 1], z});
        return json{{"points", points}, {"tol_mm", 0.01}};
    };
    json study = {{"points", column.points}, {"tets", column.tets}, {"nodes_per_elem", 10},
                  {"material", {{"E_mpa", 200000.0}, {"nu", 0.3}}},
                  {"fixtures", json::array({end(0.0)})},
                  {"loads", {{{"type", "pressure"}, {"magnitude", 10.0}, {"faces", end(200.0)}}}}};
    const auto run = [&](double yield_mpa) {
        if (yield_mpa > 0.0) study["material"]["yield_mpa"] = yield_mpa;
        const json out = chudware::sim::fea_run_buckling(study, 1);
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
        CHECK(out["critical_load_factor"].get<double>() == doctest::Approx(10.28).epsilon(0.05));
        CHECK(out["reference_max_von_mises_mpa"].get<double>() == doctest::Approx(10.0).epsilon(0.03));
        return out;
    };
    const auto warned = [](const json& out) {
        return out.value("warnings", json::array()).dump().find("yields_before_buckling") != std::string::npos;
    };
    const json unknown = run(0.0);
    CHECK(unknown["yield_load_factor"].is_null());
    CHECK_FALSE(warned(unknown));
    const json stocky = run(50.0);
    CHECK(stocky["yield_load_factor"].get<double>() == doctest::Approx(5.0).epsilon(0.03));
    CHECK(warned(stocky));
    CHECK(stocky["design_load_factor"].get<double>() == doctest::Approx(5.0 * (1.0 - 5.0 / (4 * 10.28))).epsilon(0.03));
    const json slender = run(250.0);
    CHECK(slender["yield_load_factor"].get<double>() == doctest::Approx(25.0).epsilon(0.03));
    CHECK_FALSE(warned(slender));
    CHECK(slender["design_load_factor"] == slender["critical_load_factor"]);
    const json before = run(75.0);  // buckles at 10.28 and yields at 7.5 times the load, or at 12.5 with 125 MPa
    CHECK(before["design_load_factor"].get<double>() == doctest::Approx(7.5 * (1.0 - 7.5 / (4 * 10.28))).epsilon(0.03));
    const json both = run(125.0);
    CHECK_FALSE(warned(both));
    CHECK(both["design_load_factor"].get<double>() == doctest::Approx(12.5 * (1.0 - 12.5 / (4 * 10.28))).epsilon(0.03));
    CHECK(both["warnings"].dump().find("yielding_lowers_buckling") != std::string::npos);
    CHECK_FALSE(both.contains("curved_wall"));
}

TEST_CASE("legacy load_type fallback: zero_based derives lmin=0,lmax=1") {
    json res = fea_run_fatigue(cube_study(json{{"se_corrected_mpa", 200.0},
                                               {"ultimate_mpa", 440.0},
                                               {"yield_mpa", 370.0},
                                               {"load_type", "zero_based"}}));
    check_summary_shape(res);
    CHECK(res["summary"]["lmin"].get<double>() == doctest::Approx(0.0));
    CHECK(res["summary"]["lmax"].get<double>() == doctest::Approx(1.0));
    CHECK(res["summary"]["crit_sigma_m"].get<double>() > 0.0);
}

TEST_CASE("legacy load_type fallback: reversed (default) -> lmin=-1,lmax=1") {
    json res = fea_run_fatigue(cube_study(json{{"se_corrected_mpa", 200.0},
                                               {"ultimate_mpa", 440.0}}));
    check_summary_shape(res);
    CHECK(res["summary"]["lmin"].get<double>() == doctest::Approx(-1.0));
    CHECK(res["summary"]["lmax"].get<double>() == doctest::Approx(1.0));
    CHECK(res["summary"]["crit_sigma_m"].get<double>() == doctest::Approx(0.0));
}

TEST_CASE("legacy load_type fallback: ratio uses load_ratio for lmin") {
    json res = fea_run_fatigue(cube_study(json{{"se_corrected_mpa", 200.0},
                                               {"ultimate_mpa", 440.0},
                                               {"load_type", "ratio"},
                                               {"load_ratio", 0.1}}));
    check_summary_shape(res);
    CHECK(res["summary"]["lmin"].get<double>() == doctest::Approx(0.1));
    CHECK(res["summary"]["lmax"].get<double>() == doctest::Approx(1.0));
}

TEST_CASE("Se_corrected falls back to material endurance, then 0.5*Sut") {
    // No se_corrected_mpa in fatigue -> pull from material.endurance_mpa (220).
    json res = fea_run_fatigue(cube_study(json{{"ultimate_mpa", 440.0}}));
    check_summary_shape(res);
    CHECK(res["summary"]["se_corrected_mpa"].get<double>() == doctest::Approx(220.0));

    // Strip material endurance too -> 0.5*Sut = 220.
    json study = cube_study(json{{"ultimate_mpa", 440.0}});
    study["material"].erase("endurance_mpa");
    json res2 = fea_run_fatigue(study);
    check_summary_shape(res2);
    CHECK(res2["summary"]["se_corrected_mpa"].get<double>() == doctest::Approx(220.0));
}

TEST_CASE("Sy<=0 -> soderberg/asme fall back to Sut (no crash)") {
    // Strengths sized above the cube's high peak stress so the Sut fallback actually
    // exercises a valid (non-saturated) denominator rather than the 1e9 sentinel.
    json study = cube_study(json{{"se_corrected_mpa", 40000.0},
                                 {"ultimate_mpa", 100000.0},
                                 {"yield_mpa", 0.0},
                                 {"lmin", 0.0},
                                 {"lmax", 1.0}});
    study["material"].erase("yield_mpa");
    json res = fea_run_fatigue(study);
    check_summary_shape(res);
    // soderberg/asme still produce finite, non-saturated sa_eq (denominator used Sut).
    const json& t = res["summary"]["theories"];
    const double soderberg = t["soderberg"]["sa_eq_mpa"].get<double>();
    const double asme = t["asme"]["sa_eq_mpa"].get<double>();
    CHECK(soderberg > 0.0);
    CHECK(asme > 0.0);
    CHECK(soderberg < 1e9);  // not the "fails" sentinel
    CHECK(asme < 1e9);
}

TEST_CASE("missing Sut everywhere is a clean error, not a crash") {
    json study = cube_study(json{{"se_corrected_mpa", 200.0}});
    study["material"].erase("ultimate_mpa");
    study["material"].erase("endurance_mpa");
    json res = fea_run_fatigue(study);
    CHECK_FALSE(res.value("ok", true));
    CHECK(res.value("error", std::string()).find("Sut") != std::string::npos);
}

TEST_CASE("failed static solve propagates ok:false") {
    json study = cube_study(json{{"se_corrected_mpa", 200.0}, {"ultimate_mpa", 440.0}});
    study["points"] = json::array();  // empty mesh -> static fails
    study["tets"] = json::array();
    json res = fea_run_fatigue(study);
    CHECK_FALSE(res.value("ok", true));
}

TEST_CASE("invalid fatigue cycle and endurance data fail before the static solve") {
    json reversed_zero =
        cube_study(json{{"ultimate_mpa", 440.0},
                        {"se_corrected_mpa", 200.0},
                        {"lmin", 1.0},
                        {"lmax", 1.0}});
    json result = fea_run_fatigue(reversed_zero);
    CHECK_FALSE(result.value("ok", true));
    CHECK(result.value("error", std::string()).find("lmax") !=
          std::string::npos);

    json invalid_endurance =
        cube_study(json{{"ultimate_mpa", 440.0},
                        {"se_corrected_mpa", 400.0}});
    result = fea_run_fatigue(invalid_endurance);
    CHECK_FALSE(result.value("ok", true));
    CHECK(result.value("error", std::string()).find("0.9*Sut") !=
          std::string::npos);

    json nonfinite =
        cube_study(json{{"ultimate_mpa", 440.0},
                        {"se_corrected_mpa", 200.0},
                        {"lmin", std::numeric_limits<double>::quiet_NaN()},
                        {"lmax", 1.0}});
    result = fea_run_fatigue(nonfinite);
    CHECK_FALSE(result.value("ok", true));

    json overflowing_range =
        cube_study(json{{"ultimate_mpa", 440.0},
                        {"se_corrected_mpa", 200.0},
                        {"lmin", -std::numeric_limits<double>::max()},
                        {"lmax", std::numeric_limits<double>::max()}});
    result = fea_run_fatigue(overflowing_range);
    CHECK_FALSE(result.value("ok", true));
    CHECK(result.value("error", std::string()).find("representable") !=
          std::string::npos);
}

TEST_CASE("accepted fatigue cancellation cannot publish a cached-static success") {
    using chudware::sim::cache::Kind;
    namespace sim_cache = chudware::sim::cache;

    sim_cache::clear();
    sim_cache::reset_stats();
    json study =
        cube_study(json{{"se_corrected_mpa", 200.0},
                        {"ultimate_mpa", 440.0}});
    study["job_id"] = "fatigue-cancel-after-static-cache-hit";

    json cache_study = study;
    cache_study.erase("job_id");
    cache_study["reverses"] = true;  // as the fatigue study asks for it
    cache_study["real_stress"] = true;
    const std::string hash =
        sim_cache::hash_fea_study(Kind::FeaStatic, cache_study);
    REQUIRE_FALSE(hash.empty());

    constexpr int kStressNodes = 1000000;
    const json cached_static = {
        {"ok", true},
        {"von_mises", std::vector<double>(kStressNodes, 100.0)},
        {"n_nodes", kStressNodes},
        {"n_elems", 1},
        {"n_dof", kStressNodes * 3}};
    REQUIRE(sim_cache::store(Kind::FeaStatic, hash, cached_static));

    std::atomic<bool> finished{false};
    json result;
    std::thread worker([&] {
        result = fea_run_fatigue(study);
        finished.store(true, std::memory_order_release);
    });

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!finished.load(std::memory_order_acquire) &&
           sim_cache::stats().hits == 0 &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    const bool saw_cache_hit = sim_cache::stats().hits > 0;
    json cancelled = {{"cancelled", false}};
    if (saw_cache_hit) {
        // Let the cache-hit wrapper return so cancellation targets fatigue
        // post-processing rather than the nested static call.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        cancelled = chudware::sim::sim_cancel(study["job_id"]);
    }
    worker.join();
    REQUIRE(saw_cache_hit);
    REQUIRE(cancelled.value("cancelled", false));

    CHECK_FALSE(result.value("ok", true));
    CHECK(result.value("error", std::string()).find("cancelled") !=
          std::string::npos);
    sim_cache::clear();
}

TEST_CASE("mean-stress theory limit is reported explicitly") {
    json study = cube_study(json{{"ultimate_mpa", 440.0},
                                 {"se_corrected_mpa", 200.0},
                                 {"yield_mpa", 370.0},
                                 {"lmin", 0.0},
                                 {"lmax", 1.0}});
    study["loads"][0]["vector"][2] = 1500.0;
    const json result = fea_run_fatigue(study);
    check_summary_shape(result);
    const json& theories = result["summary"]["theories"];
    CHECK(theories["goodman"]["status"] ==
          "mean_stress_limit_exceeded");
    CHECK(theories["soderberg"]["status"] ==
          "mean_stress_limit_exceeded");
}

}  // namespace
