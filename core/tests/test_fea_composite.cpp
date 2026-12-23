#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "sim/fea_composite.h"
#include "sim/refined_solve.h"
#include "materials/materials.h"

#include <Eigen/SparseCholesky>
#include <cmath>

using chudware::sim::fea_run_composite;
using doctest::Approx;
using nlohmann::json;

namespace {
json cube() {
    return json::parse(R"({
        "mesh":{"points_mm":[[0,0,0],[1,0,0],[1,1,0],[0,1,0]],"triangles":[[0,1,2],[0,2,3]]},
        "plies":[{"material":"ud_carbon_epoxy_55","thickness_mm":1,"angle_deg":0}],
        "reference":[1,0,0],
        "constraints":[
            {"box_mm":[[0,0,0],[0,1,1]],"displacement_mm":[0,null,null]},
            {"box_mm":[[0,0,0],[1,0,1]],"displacement_mm":[null,0,null]},
            {"box_mm":[[0,0,0],[1,1,0]],"displacement_mm":[null,null,0]}],
        "loads":[{"box_mm":[[1,0,0],[1,1,1]],"force_n":[10,0,0]}],
        "detail":true
    })");
}

json run(const json& study) {
    auto r = fea_run_composite(study);
    REQUIRE_MESSAGE(r["ok"] == true, r.dump().substr(0, 500));
    return r;
}

json interface_study() {
    json s = cube();
    s["plies"].push_back(s["plies"][0]);
    s.erase("loads");
    s["constraints"] = json::parse(R"([
        {"box_mm":[[0,0,0],[1,1,1]],"ply":1,"displacement_mm":[0,0,0]},
        {"box_mm":[[0,0,1],[1,1,2]],"ply":2,"displacement_mm":[0,0,0.02]}])");
    s["interfaces"] = json::parse(R"([{"plies":[1,2],"K_n_mm3":1000,"normal_mpa":10,"shear_mpa":10,
        "GI_n_mm":0.2,"GII_n_mm":0.4,"eta":1,"source":"test"}])");
    return s;
}

double reaction(const json& step, int group, int axis) {
    return step.at("reactions")[group][axis].get<double>();
}
}  // namespace

TEST_CASE("Solid stress, orientation, pressure and reactions match the uniaxial patch") {
    auto study = cube();
    for (int angle : {0, 90}) {
        study["plies"][0]["angle_deg"] = angle;
        study["mesh"]["refinements"] = 1;
        const auto r = run(study);
        CHECK(r["mesh_quality"]["tet4"] == 24);
        CHECK(r["mass_g"].get<double>() == Approx(.0016));
        CHECK(reaction(r, 0, 0) == Approx(-10));
        for (const auto& e : r["elements"])
            CHECK(e["stress_mpa"][angle ? 1 : 0].get<double>() == Approx(10));
        for (const auto& node : r["nodes"])
            if (node["point_mm"][0] == 1)
                CHECK(node["displacement_mm"][0].get<double>() ==
                      Approx(10. / (angle ? 10000 : 130000)));
    }
    study["loads"][0].erase("force_n");
    study["loads"][0]["pressure_mpa"] = 5;
    CHECK(reaction(run(study), 0, 0) == Approx(5));
}

TEST_CASE("General volume mesh, out-of-plane load and free thermal expansion") {
    auto s = cube();
    s["mesh"] = json::parse(R"({"points_mm":[[0,0,0],[1,0,0],[0,1,0],[0,0,1]],
        "tets":[[0,1,2,3]],"ply_ids":[1]})");
    s["plies"][0].erase("thickness_mm");
    s["plies"][0]["normal"] = {0, 0, 1};
    s.erase("loads");
    s["delta_t_c"] = 10;
    auto r = run(s);
    CHECK(r["summary"]["max_effective_ratio"].get<double>() < 1e-12);
    CHECK(r["nodes"][3]["displacement_mm"][2].get<double>() == Approx(.0003));
    s["delta_t_c"] = 0;
    s["constraints"].push_back(
        {{"box_mm", {{0, 0, 1}, {0, 0, 1}}}, {"displacement_mm", {nullptr, nullptr, .001}}});
    s["constraints"].push_back(  // the mid-side nodes at half height
        {{"box_mm", {{0, 0, .5}, {1, 1, .5}}}, {"displacement_mm", {nullptr, nullptr, .0005}}});
    r = run(s);
    CHECK(r["elements"][0]["stress_mpa"][2].get<double>() == Approx(10));
    CHECK(r["ply_peaks"][0]["mode"] == "Zt_mpa");
}

TEST_CASE("Opening softens, unloads irreversibly, then closes at full penalty") {
    auto s = interface_study();
    s["load_factors"] = {.25, 1, .5, -.5, 2.5};
    const auto r = run(s);
    const auto& h = r.at("history");
    CHECK(r["mesh_quality"]["nodes"] == 54);  // 8 corners and 19 edges per ply
    CHECK(r["mesh_quality"]["interface_triangles"] == 2);
    CHECK(reaction(h[0], 1, 2) == Approx(5));
    CHECK(reaction(h[1], 1, 2) == Approx(20. / 3));
    CHECK(h[1]["max_interface_damage"].get<double>() == Approx(2. / 3));
    CHECK(reaction(h[2], 1, 2) == Approx(10. / 3));
    CHECK(reaction(h[3], 1, 2) == Approx(-10));
    CHECK(h[3]["max_interface_damage"] == h[1]["max_interface_damage"]);
    CHECK(h[4]["separated_area_mm2"].get<double>() == Approx(1));
    CHECK(std::abs(reaction(h[4], 1, 2)) < 1e-5);
}

TEST_CASE("Mode II, mixed mode and compression-only response") {
    auto s = interface_study();
    s["constraints"][1]["displacement_mm"] = {.02, 0, 0};
    CHECK(reaction(run(s), 1, 0) == Approx(60. / 7));
    s["constraints"][1]["displacement_mm"] = {.012, 0, .016};
    const auto r = run(s);
    const double end = 2 * (.2 + .2 * .36) / 10;
    const double traction = 10 * (end - .02) / (end - .01);
    CHECK(reaction(r, 1, 0) == Approx(.6 * traction));
    CHECK(reaction(r, 1, 2) == Approx(.8 * traction));
    s["constraints"][1]["displacement_mm"] = {0, 0, -.1};
    CHECK(run(s)["summary"]["max_interface_damage"] == 0);
}

TEST_CASE("Cohesive compliance redistributes a prescribed displacement across free ply nodes") {
    auto s = interface_study();
    s["constraints"] = json::parse(R"([
        {"box_mm":[[0,0,0],[1,1,2]],"displacement_mm":[0,0,null]},
        {"box_mm":[[0,0,0],[1,1,0]],"displacement_mm":[null,null,0]},
        {"box_mm":[[0,0,2],[1,1,2]],"displacement_mm":[null,null,0.02]}])");
    const auto r = run(s);
    const double opening = r["interface_peaks"][0]["opening_mm"].get<double>();
    CHECK(opening > .01);
    CHECK(opening < .02);
    CHECK(reaction(r, 2, 2) == Approx(10 * (.04 - opening) / .03).epsilon(1e-6));
    CHECK(reaction(r, 1, 2) == Approx(-reaction(r, 2, 2)));
    CHECK(r["history"][0]["iterations"].get<int>() > 2);
}

TEST_CASE("Ply damage changes the equilibrium path and cannot heal on unloading") {
    auto s = cube();
    s.erase("loads");
    s["constraints"].push_back(
        {{"box_mm", {{1, 0, 0}, {1, 1, 1}}}, {"displacement_mm", {.02, nullptr, nullptr}}});
    auto m = chudware::materials::get("ud_carbon_epoxy_55")["mechanical"];
    m["nu12"] = m["nu13"] = m["nu23"] = 0;
    m["E1_mpa"] = 1000;
    m["Xt_mpa"] = m["Xc_mpa"] = 10;
    s["custom_cards"]["test"] = {
        {"mechanical", m}, {"source", "test"}, {"condition", "synthetic"}, {"reinforcement", "test"}};
    s["plies"][0]["material"] = "test";
    s["plies"][0]["fracture_n_mm"] = {.2, .2, 10, 10, 10, 10, 10, 10, 10};
    s["plies"][0]["damage_source"] = "synthetic";
    s["load_factors"] = {.25, 1, .5};
    const auto r = run(s);
    const auto& h = r.at("history");
    CHECK(reaction(h[0], 3, 0) == Approx(5));
    CHECK(reaction(h[1], 3, 0) == Approx(20. / 3));
    CHECK(reaction(h[2], 3, 0) == Approx(10. / 3));
    CHECK(h[2]["max_ply_damage"].get<double>() == Approx(2. / 3));
    s["plies"][0]["fracture_n_mm"][0] = .001;
    CHECK(fea_run_composite(s)["ok"] == false);
}

TEST_CASE("Reject missing interfaces, coarse energy data, invalid BCs and unsupported geometry") {
    auto s = interface_study();
    s.erase("interfaces");
    CHECK(fea_run_composite(s)["ok"] == false);
    s = interface_study();
    s["interfaces"][0]["GI_n_mm"] = .001;
    CHECK(fea_run_composite(s)["ok"] == false);
    s = cube();
    s["reference"] = {0, 0, 1};
    CHECK(fea_run_composite(s)["ok"] == false);
    s = cube();
    s["constraints"].erase(1);
    CHECK(fea_run_composite(s)["ok"] == false);
    s = cube();
    s["mesh"]["triangles"][1] = {0, 1, 2};
    CHECK(fea_run_composite(s)["ok"] == false);
    s = cube();
    s["loads"][0]["box_mm"] = {{2, 2, 2}, {3, 3, 3}};
    CHECK(fea_run_composite(s)["ok"] == false);
}

TEST_CASE("Overload cannot be supported by residual stiffness after separation") {
    auto s = interface_study();
    s["constraints"][1]["displacement_mm"] = {0, 0, nullptr};
    s["loads"] = {{{"box_mm", {{0, 0, 2}, {1, 1, 2}}}, {"force_n", {0, 0, 15}}}};
    s["load_factors"] = {.25, 1};
    auto r = fea_run_composite(s);
    INFO(r.dump());
    CHECK(r["code"] == "loss_of_capacity");
    CHECK(r["history"].size() == 1);
}

TEST_CASE("Curved hybrid skin has local fiber frames and only one physical interface") {
    auto s = interface_study();
    s["reference"] = {0, 0, 1};
    s["plies"][1]["material"] = "ud_eglass_epoxy_55";
    s["plies"][1]["angle_deg"] = 90;
    s["mesh"] = json::parse(R"({"points_mm":[[5,0,0],[4,3,0],[0,5,0],[5,0,4],[4,3,4],[0,5,4]],
        "triangles":[[0,1,4],[0,4,3],[1,2,5],[1,5,4]],"layers_per_ply":2,"refinements":1})");
    s["constraints"] = {{{"box_mm", {{-2, -2, 0}, {8, 8, 0}}}, {"displacement_mm", {0, 0, 0}}}};
    s["loads"] = {{{"box_mm", {{-2, -2, 4}, {8, 8, 4}}}, {"force_n", {0, 0, 10}}}};
    auto r = run(s);
    CHECK(r["mesh_quality"]["tet4"] == 192);
    CHECK(r["mesh_quality"]["interface_triangles"] == 16);
    CHECK(reaction(r, 0, 2) == Approx(-10));
    CHECK(r["elements"][0]["normal"] != r["elements"].back()["normal"]);
    for (const auto& e : r["elements"])
        CHECK(e["fiber"][2].get<double>() == Approx(e["ply"] == 1 ? 1. : 0.));
}

TEST_CASE("Reject disconnected region even for zero load") {
    auto s = cube();
    s.erase("loads");
    s["mesh"] = json::parse(R"({"points_mm":[[0,0,0],[1,0,0],[0,1,0],[3,0,0],[4,0,0],[3,1,0]],
        "triangles":[[0,1,2],[3,4,5]]})");
    CHECK(fea_run_composite(s)["error"].get<std::string>().find("Disconnected") != std::string::npos);
}

TEST_CASE("Nonuniform opening advances the separation front and unloading keeps the failed area") {
    auto s = interface_study();
    s["constraints"][1]["box_mm"][1][0] = 0;
    s["constraints"][1]["displacement_mm"] = {0, 0, 0};
    s["constraints"].push_back(
        {{"box_mm", {{1, 0, 1}, {1, 1, 2}}}, {"ply", 2}, {"displacement_mm", {0, 0, .06}}});
    s["load_factors"] = {.5, 1., 2., .1};
    s["mesh"]["refinements"] = 2;
    s["mesh"]["layers_per_ply"] = 2;
    auto r = run(s);
    auto& h = r.at("history");
    CHECK(h[0]["separated_area_mm2"] == 0);
    CHECK(h[1]["separated_area_mm2"].get<double>() > 0);
    CHECK(h[1]["separated_area_mm2"] < h[2]["separated_area_mm2"]);
    CHECK(h[2]["separated_area_mm2"] == h[3]["separated_area_mm2"]);
}

TEST_CASE("Through-thickness shear drives ply damage and interfacial slip together") {
    auto s = interface_study();
    // Lower ply fixed. Upper ply slides at its base and shears over its thickness.
    s["constraints"][1]["box_mm"][1][2] = 1;
    s["constraints"][1]["displacement_mm"] = {0, .02, 0};
    s["constraints"].push_back({{"box_mm", {{0, 0, 2}, {1, 1, 2}}}, {"displacement_mm", {0, .04, 0}}});
    s["constraints"].push_back(  // the mid-side nodes at half height
        {{"box_mm", {{0, 0, 1.5}, {1, 1, 1.5}}}, {"displacement_mm", {0, .03, 0}}});
    s["plies"][1]["fracture_n_mm"] = {100, 100, 10, 10, 10, 10, 10, .5, 10};
    s["plies"][1]["damage_source"] = "synthetic";
    s["load_factors"] = {.25, 1., .5};
    auto r = run(s);
    const auto& h = r.at("history");
    CHECK(reaction(h[0], 2, 1) == Approx(.005 * 3500));
    CHECK(h[0]["max_ply_damage"] == 0);
    CHECK(h[0]["max_interface_damage"] == 0);
    CHECK(h[1]["max_ply_damage"].get<double>() > 0);
    CHECK(h[1]["max_interface_damage"].get<double>() > 0);
    CHECK(reaction(h[1], 2, 1) < 40);
    CHECK(reaction(h[2], 2, 1) == Approx(.5 * reaction(h[1], 2, 1)));
    CHECK(r["ply_peaks"][1]["mode"] == "S23_mpa");
    CHECK(r["ply_peaks"][1]["stress_mpa"][4].get<double>() == Approx(reaction(r, 2, 1)));
}

namespace {
// A unidirectional strip 100 x 20 x 2 mm, clamped at x = 0, with 10 N down the free end.
json strip(int nx, int ny) {
    json s = cube();
    json points = json::array(), triangles = json::array();
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) points.push_back({100. * i / nx, 20. * j / ny, 0});
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int a = j * (nx + 1) + i, b = a + nx + 1;
            triangles.push_back({a, a + 1, b + 1});
            triangles.push_back({a, b + 1, b});
        }
    s["mesh"] = {{"points_mm", points}, {"triangles", triangles}};
    s["plies"][0]["thickness_mm"] = 2;
    s["constraints"] = {{{"box_mm", {{0, 0, 0}, {0, 20, 2}}}, {"displacement_mm", {0, 0, 0}}}};
    s["loads"] = {{{"box_mm", {{100, 0, 0}, {100, 20, 2}}}, {"force_n", {0, 0, 10}}}};
    s.erase("detail");
    return s;
}
}  // namespace

TEST_CASE("Bending of a thin strip matches beam theory, and a mesh too coarse to tell gives no numbers") {
    // PL^3/3EI + 1.2 PL/GA = 1.923 + 0.007 mm. Root bending stress 6PL/bt^2 = 75 MPa.
    const auto r = run(strip(10, 2));
    CHECK(r["summary"]["max_displacement_mm"].get<double>() == Approx(1.930).epsilon(.01));
    CHECK(r["mesh_error_pct"].get<double>() < 10);
    CHECK(r["ply_peaks"][0]["effective_ratio"].get<double>() > 75. / 1800);
    CHECK(r["verdict"] == "below_checked_limits");
    CHECK(r["failure"]["governing"]["at_support"] == true);
    CHECK(r["warnings"][0].get<std::string>().find("at a support") != std::string::npos);
    for (const int nx : {1, 2}) {
        const auto coarse = fea_run_composite(strip(nx, 1));
        CHECK(coarse["ok"] == false);
        CHECK(coarse["code"] == "mesh_not_converged");
        for (const char* key : {"summary", "failure", "history", "ply_peaks"}) CHECK_FALSE(coarse.contains(key));
        CHECK(coarse["raise"] == "refinements");
    }
}

TEST_CASE("Combined stress fails the solid check and the result names what was not checked") {
    // Transverse tension 35 MPa with 60 MPa in-plane shear: each below its limit, Tsai-Wu above 1.
    // The displacement depends on y alone, so prescribing it at y = 0, 0.5 and 1 covers every node.
    auto s = cube();
    s.erase("loads");
    s["constraints"] = {{{"box_mm", {{0, 0, 0}, {1, 1, 0}}}, {"displacement_mm", {nullptr, nullptr, 0}}}};
    const double shear = 60. / 4500, stretch = 35 * (1 - .28 * .28 / 13) / 10000;
    for (const double y : {0., .5, 1.})
        s["constraints"].push_back({{"box_mm", {{0, y, 0}, {1, y, 1}}},
                                    {"displacement_mm", {shear * y, stretch * y, nullptr}}});
    const auto r = fea_run_composite(s);
    INFO(r.dump().substr(0, 1500));
    REQUIRE(r["ok"] == true);
    CHECK(r["failure"]["criteria"]["max_stress"]["index"].get<double>() == Approx(.875).epsilon(.01));
    CHECK(r["failure"]["governing"]["criterion"] == "tsai_wu");
    CHECK(r["limit_reached"] == true);
    CHECK(r["verdict"] == "limit_reached");
    CHECK(r["not_checked"].size() >= 6);
}

TEST_CASE("An interface softer than the plies is reported") {
    auto s = interface_study();
    s["load_factors"] = {.25};
    // 50 E3/t = 500000 N/mm3 for these 1 mm plies, and the study gives 1000.
    CHECK(run(s)["warnings"][0].get<std::string>().find("Interface 1-2") == 0);
}

TEST_CASE("A coarse mesh that is too tall asks for more layers, not smaller triangles") {
    auto s = strip(10, 2);
    s["mesh"]["points_mm"] = json::array();
    for (int j = 0; j <= 2; ++j)
        for (int i = 0; i <= 10; ++i) s["mesh"]["points_mm"].push_back({i, 1. * j, 0});
    s["plies"][0]["thickness_mm"] = 20;
    s["constraints"][0]["box_mm"] = {{0, 0, 0}, {10, 2, 0}};
    s["loads"] = {{{"box_mm", {{0, 0, 20}, {10, 2, 20}}}, {"force_n", {10, 0, 0}}}};
    const auto r = fea_run_composite(s);
    CHECK(r["code"] == "mesh_not_converged");
    CHECK(r["raise"] == "layers_per_ply");
    CHECK(r["error"].get<std::string>().find("taller than they are wide") != std::string::npos);
}

TEST_CASE("A very thin plate solves the same at any load size") {
    // Length/thickness 200. The old force balance test refused this above about 1 N. At 80 N the
    // plate moves 9.6 times its own size: a check of the equation solve only. At the
    // earlier 100 N it moved 12 times its size, which is beyond a linear study and now refused.
    auto s = strip(10, 2);
    s["plies"][0]["thickness_mm"] = .25;
    s["plies"].push_back(s["plies"][0]);
    s["interfaces"] = json::parse(R"([{"plies":[1,2],"K_n_mm3":1e7,"normal_mpa":1e5,"shear_mpa":1e5,
        "GI_n_mm":1e4,"GII_n_mm":1e4,"eta":1,"source":"test"}])");
    auto warned = [](const json& r) {
        return r["warnings"].dump().find("Rounding in the equation solve") != std::string::npos;
    };
    for (const double stiffness : {1e7, 1e8}) for (const double force : {.01, 80.}) {
        CAPTURE(stiffness);
        s["interfaces"][0]["K_n_mm3"] = stiffness;
        s["loads"][0]["force_n"] = {0, 0, force};
        const auto r = run(s);
        // PL^3/3EI for the bonded 20 x 0.5 mm section.
        const double beam = force * 1e6 / 3 / (130000 * 20 * .125 / 12);
        CHECK(r["summary"]["max_displacement_mm"].get<double>() == Approx(beam).epsilon(.01));
        CHECK(r["solution_error"].get<double>() < 1e-4);
        CHECK(!warned(r));
    }
    // Stiffer than needed: solved, with the estimate stated.
    s["interfaces"][0]["K_n_mm3"] = 1e9;
    const auto r = run(s);
    CHECK(r["summary"]["max_displacement_mm"].get<double>() ==
          Approx(80 * 1e6 / 3 / (130000 * 20 * .125 / 12)).epsilon(.01));
    CHECK(r["solution_error"].get<double>() > 1e-4);
    CHECK(warned(r));
    // Length/thickness 500 at 1e8 is out of reach, and says so. Every result warns of that limit.
    CHECK(r["limitations"].get<std::string>().find("200 times their thickness may be refused") != std::string::npos);
    s["interfaces"][0]["K_n_mm3"] = 1e8;
    for (auto& ply : s["plies"]) ply["thickness_mm"] = .1;
    const auto refused = fea_run_composite(s);
    CHECK(refused["code"] == "nonconvergence");
    CHECK(refused["error"].get<std::string>().find("Lower K_n_mm3") != std::string::npos);
    CHECK(refused["error"].get<std::string>().find("too thin for its length") != std::string::npos);
}

TEST_CASE("Cure stress stays fixed while the safety factor scales the loads") {
    // One ply held at both ends across the fibers. Cooling by 50 C pulls -E2 a2 dT = 15 MPa, a 0.0005
    // stretch adds 5 MPa, and Yt is 40 MPa: the stretch may grow (40 - 15) / 5 = 5 times.
    auto s = cube();
    s["plies"][0]["angle_deg"] = 90;
    s.erase("loads");
    s["constraints"].push_back(
        {{"box_mm", {{1, 0, 0}, {1, 1, 1}}}, {"displacement_mm", {.0005, nullptr, nullptr}}});
    s["stress_free_c"] = 70;
    s["service_c"] = 20;
    const auto r = run(s);
    REQUIRE(r["history"].size() == 2);
    CHECK(r["history"][0]["stage"] == "cooling");
    CHECK(r["elements"][0]["stress_mpa"][1].get<double>() == Approx(20));
    CHECK(r["failure"]["criteria"]["max_stress"]["safety_factor"].get<double>() == Approx(5));
    CHECK(r["failure"]["criteria"]["max_stress"]["index"].get<double>() == Approx(.5));
    CHECK(r["cure"]["delta_t_c"] == -50);
    for (const auto& gap : r["not_checked"]) CHECK(gap.get<std::string>().find("cure") == std::string::npos);
    s["delta_t_c"] = -50;
    CHECK(fea_run_composite(s)["ok"] == false);
    s.erase("delta_t_c");
    s.erase("service_c");
    CHECK(fea_run_composite(s)["ok"] == false);
}

TEST_CASE("A solve that is out of balance is refused at any load size, and a good one is not") {
    // A chain of springs, soft and up to 1e8 times stiffer in turn, like plies and their interfaces.
    const int n = 40;
    std::vector<Eigen::Triplet<double>> entries;
    auto spring = [](int i) { return i % 2 ? 1e8 : 1.; };
    for (int i = 0; i < n; ++i) {
        entries.emplace_back(i, i, spring(i) + (i + 1 < n ? spring(i + 1) : 0));
        if (i + 1 < n) entries.emplace_back(i + 1, i, -spring(i + 1));
    }
    Eigen::SparseMatrix<double> lower(n, n);
    lower.setFromTriplets(entries.begin(), entries.end());
    const Eigen::SimplicialLLT<Eigen::SparseMatrix<double>, Eigen::Lower> llt(lower);
    using Vector = Eigen::VectorXd;
    auto good = [&](Vector& v) { return v = llt.solve(v).eval(), true; };
    using chudware::sim::refine;
    const double limit = chudware::sim::solution_error_limit;
    for (const double force : {.1, 1e4}) {
        CAPTURE(force);
        Vector b = Vector::Zero(n);
        b[n - 1] = force;
        const Vector exact = llt.solve(b);
        Vector x = exact;
        CHECK(refine(lower, b, x, good) < limit / 10);
        CHECK(x[n - 1] == Approx(20 * force * (1 + 1e-8)));
        // Stopped before any correction, with the answer 1 % off everywhere, or at one node.
        x = 1.01 * exact;
        CHECK(refine(lower, b, x, good, 0) > limit);
        x = exact;
        x[n / 2] *= 1.01;
        CHECK(refine(lower, b, x, good, 0) > limit);
        // The same start is repaired when corrections are allowed.
        CHECK(refine(lower, b, x, good) < limit / 10);
        // A factorization that returns nothing, noise or a wrong scale cannot vouch for itself.
        x = 1.01 * exact;
        CHECK(refine(lower, b, x, [](Vector& v) { return v.setZero(), true; }) > limit);
        x = 1.01 * exact;
        CHECK(refine(lower, b, x, [](Vector& v) { return v *= 1e-12, true; }) > limit);
        x = Vector::Zero(n);
        CHECK(refine(lower, b, x, good) > limit);
    }
}

TEST_CASE("A strip that moves more than its own size has no safety factor or verdict") {
    // The strip is 102 mm long corner to corner and moves 0.193 mm per newton.
    auto s = strip(10, 2);
    s["loads"][0]["force_n"] = {0, 0, 1057};
    const auto r = run(s);
    REQUIRE(r["ok"] == true);
    CHECK(r["plausibility"]["max_disp_over_bbox_diag"].get<double>() == Approx(2).epsilon(.02));
    CHECK(r["verdict"] == "not_valid");
    CHECK(r["limit_reached"].is_null());
    CHECK(r["summary"]["safety_factor"].is_null());
    CHECK(r["failure"]["safety_factor"].is_null());
    CHECK(r["history"].back()["safety_factor"].is_null());
    s["loads"][0]["force_n"] = {0, 0, 6340};
    const auto refused = fea_run_composite(s);
    CHECK(refused["ok"] == false);
    CHECK(refused["code"] == "part_not_held");
}
