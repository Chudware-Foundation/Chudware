// Own weight, steady acceleration and rotation (sim/body_load.h) against theory.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <BRepPrimAPI_MakeBox.hxx>
#include <STEPControl_Writer.hxx>
#include <gp_Pnt.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include <Eigen/Dense>
#include <nlohmann/json.hpp>

#include "sim/body_load.h"
#include "sim/fea_fatigue.h"
#include "sim/fea_modal.h"
#include "sim/fea_run.h"
#include "sim/stress_path.h"

using namespace chudware::sim;
using nlohmann::json;

namespace {

constexpr double kG = 9806.65, kE = 200000.0, kRho = 7.85;
const std::filesystem::path kStep = std::filesystem::temp_directory_path() / "chudware_body_load.step";

using Box = std::array<double, 6>;  // corner, then size

// Points on the face of a box where `axis` has the value `at`.
json face(const Box& box, int axis, double at, int steps = 20) {
    std::array<double, 3> normal{};
    normal[axis] = 1.0;
    json out{{"points", json::array()}, {"tol_mm", 1.0}, {"face_normal", normal}, {"perp_tol_mm", 0.01}};
    const int u = (axis + 1) % 3, v = (axis + 2) % 3;
    for (int i = 0; i <= steps; ++i)
        for (int j = 0; j <= steps; ++j) {
            std::array<double, 3> p{};
            p[axis] = at;
            p[u] = box[u] + box[3 + u] * i / steps;
            p[v] = box[v] + box[3 + v] * j / steps;
            out["points"].push_back(p);
        }
    return out;
}

json study(const std::vector<Box>& boxes, double size_mm, double nu) {
    STEPControl_Writer writer;
    for (const Box& b : boxes)
        REQUIRE(writer.Transfer(BRepPrimAPI_MakeBox(gp_Pnt(b[0], b[1], b[2]), b[3], b[4], b[5]).Shape(), STEPControl_AsIs) ==
                IFSelect_RetDone);
    REQUIRE(writer.Write(kStep.string().c_str()) == IFSelect_RetDone);
    return {{"step_path", kStep.string()}, {"target_size_mm", size_mm}, {"mesh_order", 2},
            {"material", {{"E_mpa", kE}, {"nu", nu}, {"yield_mpa", 250.0}, {"density_g_cm3", kRho}}},
            {"fixtures", json::array()}};
}

json solved(const json& s) {
    const json out = fea_run_static(s);
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    return out;
}
double most(const json& out, const char* key) { return out["summary"][key].get<double>(); }

}  // namespace

TEST_CASE("a hanging bar stretches under its own weight exactly as the theory says") {
    const Box bar{0, 0, 0, 60, 10, 10};
    json s = study({bar}, 5.0, 0.0);
    s["fixtures"].push_back(face(bar, 0, 0.0));
    const double g = 1e5;
    s["gravity_g"] = {g, 0, 0};
    const json out = solved(s);
    // u = rho g (L x - x^2 / 2) / E is quadratic, so these elements hold it exactly.
    const double pull = kRho * 1e-9 * kG * g;  // N/mm^3
    CHECK(most(out, "max_disp_mm") == doctest::Approx(pull * 60 * 60 / 2 / kE).epsilon(1e-4));
    CHECK(most(out, "max_von_mises_raw_mpa") == doctest::Approx(pull * 60).epsilon(1e-4));
    CHECK(out["body_load"]["mass_g"].get<double>() == doctest::Approx(6000 * kRho * 1e-3).epsilon(1e-6));
    CHECK(out["body_load"]["force_n"][0].get<double>() == doctest::Approx(pull * 6000).epsilon(1e-6));
    CHECK(out["reactions"]["reaction_force_n"][0].get<double>() == doctest::Approx(-pull * 6000).epsilon(1e-6));
}

TEST_CASE("each held place of a beam takes its share, at rest and while it shakes") {
    // Built in at both ends, which are one fixture: half the weight each, and w L^2 / 12 against each other.
    const Box bar{0, 0, 0, 120, 10, 6};
    json s = study({bar}, 4.0, 0.3);
    s["fixtures"].push_back({{"facesets", {face(bar, 0, 0.0), face(bar, 0, 120.0)}}});
    s["gravity_g"] = {0, 0, -10};
    const double weight = 120 * 10 * 6 * kRho * 1e-9 * kG, moment = weight * 120 / 12;
    const json rest = solved(s)["reactions"]["supports"];
    REQUIRE(rest.size() == 2);
    for (const json& place : rest) {
        const double end = place["at_mm"][0].get<double>() > 60 ? 120.0 : 0.0;
        CHECK(place["fixture"] == 0);
        CHECK(place["at_mm"][0].get<double>() == doctest::Approx(end));
        CHECK(place["at_mm"][2].get<double>() == doctest::Approx(3.0));
        CHECK(place["force_n"][2].get<double>() == doctest::Approx(5 * weight).epsilon(1e-3));
        CHECK(place["moment_nmm"][1].get<double>() == doctest::Approx((end > 0 ? 10 : -10) * moment).epsilon(0.02));
    }
    // Shaken so slowly that it only follows, beside that weight.
    s["base_motion"] = {{"direction", {0, 0, 1}}, {"accel_g", 4.0}, {"sweep_hz", {5.0}}};
    const json out = fea_run_modal(s, 4);
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    const json shaken = out["shaking"]["sine"]["supports"];
    REQUIRE(shaken.size() == 2);
    for (const json& place : shaken) {
        CHECK(place["steady_force_n"][2].get<double>() == doctest::Approx(5 * weight).epsilon(1e-3));
        CHECK(place["force_n"][2].get<double>() == doctest::Approx(7 * weight).epsilon(1e-3));
        CHECK(place["max_moment_nmm"].get<double>() == doctest::Approx(14 * moment).epsilon(0.02));
    }
}

TEST_CASE("curved elements carry the whole weight and the whole pull of rotation") {
    // One element with an edge bent outwards. A linear pull over it: total force = mass times the pull at its centre of mass.
    std::vector<double> points{0, 0, 0, 10, 0, 0, 0, 10, 0, 0, 0, 10, 5, -1, -0.5, 5, 5, 0, 0, 5, 0, 0, 0, 5, 0, 5, 5, 5, 0, 5};
    std::vector<int> tet{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    const auto total = [&](const BodyLoads& loads) {
        std::vector<double> forces(points.size(), 0.0);
        BodyLoadSum sum;
        REQUIRE(add_body_loads(loads, points, tet, 10, [](std::size_t) { return kRho; }, forces, sum) == "");
        Eigen::Vector3d moment = Eigen::Vector3d::Zero();
        for (std::size_t i = 0; i < 10; ++i)
            moment += Eigen::Vector3d::Map(&points[3 * i]).cross(Eigen::Vector3d::Map(&forces[3 * i]));
        return std::pair{sum, moment};
    };
    BodyLoads weight;
    weight.gravity_g = {0, 0, -1};
    const auto [w, about_origin] = total(weight);
    CHECK(w.force_n.z() == doctest::Approx(-w.mass_g * 1e-6 * kG));
    // The moment of the weight gives the centre of mass, M = c x W.
    const double cx = -about_origin.y() / w.force_n.z(), cy = about_origin.x() / w.force_n.z();
    BodyLoads turn;
    turn.axis = {0, 0, 1};
    turn.rpm = 600;
    const double omega = 20 * std::acos(-1.0);
    const auto t = total(turn).first;
    CHECK(t.force_n.x() == doctest::Approx(w.mass_g * 1e-6 * omega * omega * cx));
    CHECK(t.force_n.y() == doctest::Approx(w.mass_g * 1e-6 * omega * omega * cy));
    CHECK(std::abs(t.force_n.z()) < 1e-12);
    CHECK(turn.pull({3, 4, 99}).norm() == doctest::Approx(5 * omega * omega));
}

TEST_CASE("an attached mass pulls like the same force at its centre of gravity") {
    const Box bar{0, 0, 0, 60, 10, 10};
    json s = study({bar}, 5.0, 0.3);
    s["fixtures"].push_back(face(bar, 0, 0.0));
    json force = s;
    s["material"]["density_g_cm3"] = 1e-9;  // only the attached mass counts
    s["gravity_g"] = {0, 0, -10};
    s["masses"] = json::array({{{"faces", face(bar, 0, 60.0)}, {"mass_g", 500.0}, {"at", {80, 5, 30}}}});
    force["loads"] = json::array({{{"type", "force"}, {"vector", {0, 0, -500e-6 * kG * 10}}, {"at", {80, 5, 30}}, {"faces", face(bar, 0, 60.0)}}});
    const json a = solved(s), b = solved(force);
    CHECK(most(a, "max_disp_mm") == doctest::Approx(most(b, "max_disp_mm")).epsilon(1e-6));
    CHECK(most(a, "max_von_mises_mpa") == doctest::Approx(most(b, "max_von_mises_mpa")).epsilon(1e-4));
    CHECK(a["body_load"]["attached_g"] == 500.0);
}

TEST_CASE("a mass on a wide face swings as if every node of the face carried it") {
    // Up to 0.4.2 a frequency study tied the mass to 250 nodes of the face, by their number in the mesh: 1.3 % off. Spread evenly
    // they left up to 0.3 %, because the plate gives way between them.
    const Box plate{0, 0, 0, 120, 120, 8};
    json s = study({plate}, 6.0, 0.3);
    json end = face(plate, 0, 0.0), wide = face(plate, 2, 8.0);
    end["tol_mm"] = wide["tol_mm"] = 5.0;  // its points stand 6 mm apart
    s["fixtures"].push_back(end);
    s["masses"] = json::array({{{"faces", wide}, {"mass_g", 3000.0}, {"at", {60, 60, 40}}}});
    s["gravity_g"] = {0, 0, -1};
    s["return_mesh"] = true;
    const json mesh = solved(s)["mesh"];
    for (const char* key : {"gravity_g", "return_mesh", "step_path", "target_size_mm", "mesh_order"}) s.erase(key);
    s.update(mesh);
    const json out = fea_run_modal(s, 4);
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    const auto points = mesh["points"].get<std::vector<double>>();
    const auto tets = mesh["tets"].get<std::vector<int>>();
    REQUIRE(mesh["nodes_per_elem"] == 10);

    // Each quadratic triangle of a flat face gives a third of its area to the middle of each edge.
    constexpr int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    std::vector<double> area(points.size() / 3, 0.0);
    std::vector<int> fixed, nodes;
    for (std::size_t e = 0; e < tets.size(); e += 10) {
        std::vector<int> top;
        for (std::size_t v = 0; v < 4; ++v)
            if (std::abs(points[3 * tets[e + v] + 2] - 8.0) < 1e-6) top.push_back(static_cast<int>(v));
        if (top.size() != 3) continue;
        const auto p = [&](int v) { return RemotePoint::node(points, tets[e + v]); };
        const double third = (p(top[1]) - p(top[0])).cross(p(top[2]) - p(top[0])).norm() / 6;
        for (std::size_t k = 0; k < 6; ++k)
            if (std::count(top.begin(), top.end(), edges[k][0]) && std::count(top.begin(), top.end(), edges[k][1]))
                area[tets[e + 4 + k]] += third;
    }
    std::vector<double> weights;
    for (int i = 0; i < static_cast<int>(area.size()); ++i) {
        if (std::abs(points[3 * i]) < 1e-6) fixed.push_back(i);
        if (area[i] > 0) nodes.push_back(i), weights.push_back(area[i]);
    }
    REQUIRE(nodes.size() > 500);
    CHECK(std::accumulate(weights.begin(), weights.end(), 0.0) == doctest::Approx(120 * 120).epsilon(1e-6));
    const FeaAttachedMass unit{3000.0, {60, 60, 40}, *RemotePoint::build(points, nodes, weights)};
    const FeaModalResult all = fea_modal_solve(points, tets, kE, 0.3, kRho, fixed, 4, 10, {}, {unit});
    REQUIRE_MESSAGE(all.ok, all.error);
    for (std::size_t m = 0; m < 4; ++m) {
        CAPTURE(m);
        CHECK(out["freqs_hz"][m].get<double>() == doctest::Approx(all.freqs_hz[m]).epsilon(1e-7));
    }
}

TEST_CASE("a strip with a honeycomb core swings as sandwich theory says, and its core is judged by its own strengths") {
    // Facings of 1 mm on a core of 10 mm. Along x the core shears by its G13, which lowers the second mode most.
    const double L = 240, b = 30, t = 1, c = 10, d = c + t, facing = 70000, G = 120, light = 0.05;
    const Box lower{0, 0, 0, L, b, t}, core{0, 0, t, L, b, c}, upper{0, 0, t + c, L, b, t};
    json s = study({lower, core, upper}, 5.0, 0.3);
    const json skin{{"E_mpa", facing}, {"nu", 0.33}, {"density_g_cm3", 2.7}, {"yield_mpa", 270.0}, {"ultimate_mpa", 310.0}, {"endurance_mpa", 97.0}};
    const json honeycomb{{"E1_mpa", 1}, {"E2_mpa", 1}, {"E3_mpa", 1000}, {"G12_mpa", 1}, {"G23_mpa", 60}, {"G13_mpa", G}, {"nu12", 0.3},
                         {"nu13", 0}, {"nu23", 0}, {"axis1", {1, 0, 0}}, {"axis3", {0, 0, 1}}, {"density_g_cm3", light}};
    s["material"] = {{"per_body", {{"1", skin}, {"2", honeycomb}, {"3", skin}}}};
    s["interfaces"] = {{"default", "bonded"}};
    for (const Box& part : {lower, core, upper}) s["fixtures"].push_back(face(part, 0, 0.0));
    const auto bending = [&](const json& out) {  // the modes that move in z
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
        std::vector<double> hz;
        const auto& percent = out["effective_mass"]["percent"];
        for (std::size_t m = 0; m < percent.size(); ++m)
            if (percent[m][2].get<double>() > 3.0) hz.push_back(out["freqs_hz"][m]);
        return hz;
    };
    // A beam that bends and shears, in 300 pieces: w and the turn of its section at each end of a piece.
    const int n = 300;
    const double h = L / n, D = b * facing * (t * d * d / 2 + t * t * t / 6), S = G * b * d * d / c, m = b * (2 * t * 2.7 + c * light) * 1e-9;
    Eigen::MatrixXd K = Eigen::MatrixXd::Zero(2 * n + 2, 2 * n + 2), mass = K;
    for (int i = 0; i < n; ++i) {
        const Eigen::RowVector4d bend(0, -1 / h, 0, 1 / h), shear(-1 / h, -0.5, 1 / h, -0.5);
        K.block<4, 4>(2 * i, 2 * i) += h * (D * bend.transpose() * bend + S * shear.transpose() * shear);
        for (int k = 0; k < 2; ++k) {
            mass(2 * (i + k), 2 * (i + k)) += m * h / 2;
            mass(2 * (i + k) + 1, 2 * (i + k) + 1) += b * (2.7e-9 * t * d * d / 2 + light * 1e-9 * c * c * c / 12) * h / 2;
        }
    }
    const Eigen::GeneralizedSelfAdjointEigenSolver<Eigen::MatrixXd> theory(K.bottomRightCorner(2 * n, 2 * n), mass.bottomRightCorner(2 * n, 2 * n));
    const json out = fea_run_modal(s, 6);
    const auto hz = bending(out);
    REQUIRE(hz.size() >= 2);
    for (std::size_t i = 0; i < 2; ++i) {
        const double exact = std::sqrt(theory.eigenvalues()[static_cast<Eigen::Index>(i)]) / (2 * std::acos(-1.0));
        INFO("bending mode ", i + 1, ": ", hz[i], " Hz, sandwich theory ", exact, " Hz");
        CHECK(hz[i] == doctest::Approx(exact).epsilon(0.02));
    }
    // With the ribbon across the strip its softer direction carries the shear.
    json across = s;
    across["material"]["per_body"]["2"]["axis1"] = {0, 1, 0};
    CHECK(bending(fea_run_modal(across, 6))[1] < 0.9 * hz[1]);

    s["base_motion"] = {{"direction", {0, 0, 1}}, {"accel_g", 5.0}, {"sweep_hz", {20.0, 500.0}}, {"damping", 0.02}};
    const json shaken = fea_run_modal(s, 6);
    REQUIRE_MESSAGE(shaken.value("ok", false), shaken.value("error", ""));
    const json& sine = shaken["shaking"]["sine"];
    CHECK(sine["min_fos"].get<double>() == doctest::Approx(std::min(15.0, 270 / sine["max_von_mises_mpa"].get<double>())).epsilon(0.02));
    CHECK(shaken["warnings"].dump().find("direction_not_judged: no safety factor counts the stress of body 2,") != std::string::npos);

    // Nor does the core shorten the life: with an even core as strong as the facings, which its little stress cannot crack, it is as long.
    const auto lives = [&](json core_material) {
        json w = s;
        for (json* m : {&w["material"]["per_body"]["1"], &w["material"]["per_body"]["3"]}) (*m)["endurance_mpa"] = 97.0, (*m)["ultimate_mpa"] = 310.0;
        w["material"]["per_body"]["2"] = std::move(core_material);
        w["base_motion"]["accel_g"] = 40.0;
        w["base_motion"]["psd"] = {{20.0, 0.5}, {2000.0, 0.5}};
        w["base_motion"]["duration_s"] = 60.0;
        const json out = fea_run_modal(w, 6);
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
        return std::array<double, 2>{out["shaking"]["sine"]["life_s"], out["shaking"]["random"]["life_s"]};
    };
    json even = s["material"]["per_body"]["2"], same = {{"nu", 0.3}, {"density_g_cm3", even["density_g_cm3"]}, {"yield_mpa", 270.0}, {"endurance_mpa", 97.0}, {"ultimate_mpa", 310.0}};
    same["E_mpa"] = 2.6 * G;
    even = {{"E1_mpa", 2.6 * G}, {"E2_mpa", 2.6 * G}, {"E3_mpa", 2.6 * G}, {"G12_mpa", G}, {"G23_mpa", G}, {"G13_mpa", G}, {"nu12", 0.3}, {"nu13", 0.3},
            {"nu23", 0.3}, {"density_g_cm3", even["density_g_cm3"]}, {"axis1", {1, 0, 0}}, {"axis3", {0, 0, 1}}};
    const auto judged = lives(same), skipped = lives(even);
    for (std::size_t i = 0; i < 2; ++i) CHECK(skipped[i] == doctest::Approx(judged[i]).epsilon(0.01));

    // The shear in the core, away from the clamp, at the resonance and under even random shaking. The force that the core
    // carries is spread over the height between the middles of the facings.
    json strong = s;
    strong["material"]["per_body"]["2"]["strength_mpa"] = {{"13", 0.5}, {"23", 0.3}};
    strong["base_motion"] = {{"direction", {0, 0, 1}}, {"accel_g", 5.0}, {"sweep_hz", {100.0, 500.0}}, {"damping", 0.02}, {"psd", {{20.0, 0.05}, {2000.0, 0.05}}}};
    const json core_judged = fea_run_modal(strong, 8);
    REQUIRE_MESSAGE(core_judged.value("ok", false), core_judged.value("error", ""));
    CHECK(core_judged.value("warnings", json::array()).dump().find("direction_not_judged") == std::string::npos);
    const double first = std::sqrt(theory.eigenvalues()[0]);
    Eigen::VectorXd ones = Eigen::VectorXd::Zero(2 * n);
    for (int i = 0; i < n; ++i) ones[2 * i] = 1.0;
    Eigen::VectorXcd moved = Eigen::VectorXcd::Zero(2 * n);  // in mm at the first resonance
    for (int m2 = 0; m2 < 6; ++m2) {
        const Eigen::VectorXd shape = theory.eigenvectors().col(m2);
        const double own = theory.eigenvalues()[m2], part = shape.dot(mass.bottomRightCorner(2 * n, 2 * n) * ones);
        moved += shape * (part * 5.0 * 9806.65 / std::complex<double>(own - first * first, 2 * 0.02 * std::sqrt(own) * first));
    }
    const auto shear_at = [&](const auto& w, int i) {  // node i of `w` is the end of piece i
        return std::abs((w[2 * i + 2] - w[2 * i]) / h - 0.5 * (w[2 * i + 1] + w[2 * i + 3])) * G * d / c;
    };
    // The mean stress of a facing, which can wrinkle it.
    const auto pressed_at = [&](const auto& w, int i) { return std::abs(w[2 * i + 3] - w[2 * i + 1]) / h * facing * d / 2; };
    double shear_there = 0.0, random_there = 0.0, pressed_there = 0.0;
    for (int i = n / 24; i + 1 < n; ++i) {  // from 10 mm on
        shear_there = std::max(shear_there, shear_at(moved, i));
        pressed_there = std::max(pressed_there, pressed_at(moved, i));
        double squares = 0.0;  // each mode by the formula of Miles
        for (int m2 = 0; m2 < 2; ++m2) {
            const Eigen::VectorXd shape = theory.eigenvectors().col(m2);
            const double own = theory.eigenvalues()[m2], part = shape.dot(mass.bottomRightCorner(2 * n, 2 * n) * ones);
            const double g_rms = std::sqrt(std::acos(-1.0) / 2 * std::sqrt(own) / (2 * std::acos(-1.0)) * 25 * 0.05);
            squares += std::pow(shear_at(shape, i) * part * 9806.65 / own * g_rms, 2);
        }
        random_there = std::max(random_there, 3 * std::sqrt(squares));
    }
    const auto row = [&](const char* kind, const char* direction) {
        for (const json& one : core_judged["shaking"][kind]["directional"]["stresses"])
            if (one["direction"] == direction) return one;
        return json();
    };
    CHECK(row("sine", "13")["stress_mpa"].get<double>() == doctest::Approx(shear_there).epsilon(0.05));
    INFO("wrinkling ", row("sine", "wrinkling").dump(), " theory ", pressed_there);
    CHECK(row("sine", "wrinkling")["stress_mpa"].get<double>() == doctest::Approx(pressed_there).epsilon(0.05));
    CHECK(row("sine", "wrinkling")["strength_mpa"].get<double>() == doctest::Approx(60 * c / (2 * t)).epsilon(1e-3));
    INFO(row("random", "13")["stress_mpa"].dump(), " theory ", random_there, ", sine ", row("sine", "13")["stress_mpa"].dump(), " theory ", shear_there);
    CHECK(row("random", "13")["stress_mpa"].get<double>() == doctest::Approx(random_there).epsilon(0.05));
    CHECK(core_judged.value("warnings", json::array()).dump().find("beside a held face at") == std::string::npos);
    // Held by the end of the core alone, all of the load goes through the core there: a real peak, and no reason for "it holds".
    json hung = strong;
    json end = face(core, 0, 0.0);
    end["points"] = json::array();
    for (int i = 0; i <= 60; ++i)
        for (int j = 0; j <= 20; ++j) end["points"].push_back({0.0, 0.5 * i, t + 0.5 * j});
    end["tol_mm"] = 0.4;  // finer than face(): it must not reach across the thin facings
    hung["fixtures"] = json::array({end});
    const json through = fea_run_modal(hung, 8);
    REQUIRE_MESSAGE(through.value("ok", false), through.value("error", ""));
    const json& strained = through["shaking"]["sine"]["directional"];
    INFO(strained.dump());
    CHECK(strained["fos_raw"].get<double>() < 0.5 * strained["fos"].get<double>());
    CHECK(strained["verdict"] != "pass");
    CHECK(through["warnings"].dump().find("in body 2, shear 1-3 beside a held face") != std::string::npos);
    CHECK(core_judged["shaking"]["sine"]["directional"]["fos"].get<double>() == doctest::Approx(0.5 / row("sine", "13")["stress_mpa"].get<double>()).epsilon(0.02));

    const auto refused = [&](auto&& change, bool frequencies, const char* words) {
        json wrong = s;
        wrong.erase("base_motion");
        if (!frequencies) wrong["gravity_g"] = {0, 0, -1};
        change(wrong);
        const json reply = frequencies ? fea_run_modal(wrong, 3) : fea_run_static(wrong);
        INFO(reply.value("error", "no error"));
        CHECK_FALSE(reply["ok"].get<bool>());
        CHECK(reply.value("error", "").find(words) != std::string::npos);
    };
    refused([](json& w) { w["temperature"] = {{"uniform_c", 80}}; }, false, "temperature cannot be used here yet: a material that is stiffer");
    refused([](json& w) { w["material"]["plasticity"] = {{"enabled", true}}; }, false, "metal yields cannot be used here yet");
    refused([](json& w) { w["interfaces"] = {{"default", "contact"}}; w["contact"] = {{"max_gap_mm", 0.1}}; }, false, "contact cannot be used here yet");
    refused([](json& w) { w["mesh_order"] = 1; }, false, "needs quadratic elements");
    CHECK(fea_run_fatigue(s).value("error", "").find("no life is known for a material that is stiffer") != std::string::npos);
    refused([](json& w) { w["material"]["per_body"]["2"]["strength_mpa"] = {{"31", 2.0}}; }, true, "strength_mpa as an object with any of");
    refused([](json& w) { w["temperature"] = {{"uniform_c", 80}}; }, true, "temperature cannot be combined");
    refused([](json& w) { w["material"]["per_body"]["2"]["nu13"] = 0.3; }, true, "body 2: a material with E1_mpa needs nu12");
}

TEST_CASE("a fibre bar pulled at an angle to its fibres stretches and is stressed exactly as the theory of plies says") {
    const Box bar{0, 0, 0, 60, 12, 10};
    json s = study({bar}, 5.0, 0.3);
    const double turn = std::acos(-1.0) / 6, c = std::cos(turn), t = std::sin(turn), pull = 100.0;
    s["material"] = {{"E1_mpa", 140000}, {"E2_mpa", 9000}, {"E3_mpa", 9000}, {"G12_mpa", 5000}, {"G13_mpa", 5000}, {"G23_mpa", 3200},
                     {"nu12", 0.3}, {"nu13", 0.3}, {"nu23", 0.4}, {"axis1", {c, t, 0}}, {"axis3", {0, 0, 1}}, {"density_g_cm3", 1.6},
                     {"strength_mpa", {{"1", 1500}, {"2", 40}, {"12", 140}}}};
    // Held so that it can shear freely: on one end along x, on the bottom along z, and by almost nothing along y.
    json end = face(bar, 0, 0.0), bottom = face(bar, 2, 0.0), side = end;
    bottom["tol_mm"] = 3.0;  // its points stand 3 mm apart
    end["dofs"] = {0};
    bottom["dofs"] = {2};
    side["dofs"] = {1};
    side["stiffness_n_mm"] = 1e-3;
    s["fixtures"] = json::array({end, bottom, side});
    s["loads"] = json::array({{{"type", "force"}, {"vector", {pull * 120, 0, 0}}, {"faces", face(bar, 0, 60.0)}}});
    s["return_mesh"] = true;
    const json out = solved(s);
    const auto points = out["mesh"]["points"].get<std::vector<double>>();
    const auto moved = out["displacement"].get<std::vector<double>>();
    const double softness = std::pow(c, 4) / 140000 + std::pow(t, 4) / 9000 + (1.0 / 5000 - 0.6 / 140000) * c * c * t * t;
    int ends = 0;
    for (std::size_t i = 0; i < points.size(); i += 3)
        if (std::abs(points[i] - 60) < 1e-6) {
            ++ends;
            CHECK(moved[i] == doctest::Approx(pull * softness * 60).epsilon(1e-5));
        }
    CHECK(ends > 10);
    const auto row = [&](const char* direction) {
        for (const json& one : out["directional"]["stresses"])
            if (one["direction"] == direction) return one["stress_mpa"].get<double>();
        return -1.0;
    };
    CHECK(row("1") == doctest::Approx(pull * c * c).epsilon(1e-4));
    CHECK(row("2") == doctest::Approx(pull * t * t).epsilon(1e-4));
    CHECK(row("12") == doctest::Approx(pull * c * t).epsilon(1e-4));
    CHECK(row("3") < 1e-3);
    // It breaks from the stress across its fibres and the shear together, sooner than from either.
    const double used = pull * std::hypot(c * c / 1500, t * t / 40, c * t / 140);
    CHECK(out["directional"]["fos"].get<double>() == doctest::Approx(1 / used).epsilon(1e-4));
    CHECK(out["directional"]["governed_by"] == "the part, all directions together");
    CHECK(out["directional"]["stresses"].back()["used"].get<double>() == doctest::Approx(used).epsilon(1e-4));
    CHECK(out["directional"]["verdict"] == "pass");
    CHECK(out["summary"]["directional_fos"] == out["directional"]["fos"]);
    CHECK(out["summary"]["min_fos"].is_null());
    CHECK(out["summary"]["fos_note"].get<std::string>().find("stronger in some directions") != std::string::npos);

    s["loads"][0]["vector"][0] = 2.4 * pull * 120;
    const json torn = solved(s);
    CHECK(torn["directional"]["verdict"] == "fail");
    CHECK(torn["warnings"].dump().find("breaks_along_a_direction: under the load the stress is 1.7 times the strength in the part, all directions together") != std::string::npos);
}

TEST_CASE("a material as strong in every direction breaks where the von Mises stress says, when one direction pulls and another pushes") {
    const Box block{0, 0, 0, 30, 20, 10};
    json s = study({block}, 5.0, 0.3);
    const double strength = 200.0, along = 90.0, across = 60.0;
    s["material"] = {{"E1_mpa", 70000}, {"E2_mpa", 30000}, {"E3_mpa", 20000}, {"G12_mpa", 9000}, {"G13_mpa", 8000}, {"G23_mpa", 7000},
                     {"nu12", 0.3}, {"nu13", 0.3}, {"nu23", 0.3}, {"axis1", {1, 0, 0}}, {"axis3", {0, 0, 1}}, {"density_g_cm3", 2.0},
                     {"strength_mpa", {{"1", strength}, {"2", strength}, {"3", strength}}}};
    for (int a = 0; a < 3; ++a) {
        json held = face(block, a, 0.0);
        held["dofs"] = {a};
        if (a == 2) held["tol_mm"] = 3.0;
        s["fixtures"].push_back(held);
    }
    const auto factor = [&](double y) {
        s["loads"] = json::array({{{"type", "force"}, {"vector", {along * 200, 0, 0}}, {"faces", face(block, 0, 30.0)}},
                                  {{"type", "force"}, {"vector", {0, y * 300, 0}}, {"faces", face(block, 1, 20.0)}}});
        return solved(s)["directional"]["fos"].get<double>();
    };
    CHECK(factor(-across) == doctest::Approx(strength / std::sqrt(along * along + along * across + across * across)).epsilon(1e-4));
    // Both pulling, neither helps the other.
    CHECK(factor(across) == doctest::Approx(strength / std::hypot(along, across)).epsilon(1e-4));
}

TEST_CASE("a strip with a honeycomb core sags as sandwich theory says, and its core and facings are judged apart") {
    const double L = 240, b = 30, t = 1, c = 10, d = c + t, facing = 70000, G = 120, light = 0.05, g = 300;
    const Box lower{0, 0, 0, L, b, t}, core{0, 0, t, L, b, c}, upper{0, 0, t + c, L, b, t};
    json s = study({lower, core, upper}, 5.0, 0.3);
    const json skin{{"E_mpa", facing}, {"nu", 0.33}, {"density_g_cm3", 2.7}, {"yield_mpa", 270.0}};
    s["material"] = {{"per_body", {{"1", skin}, {"3", skin}, {"2", {{"E1_mpa", 1}, {"E2_mpa", 1}, {"E3_mpa", 1000}, {"G12_mpa", 1}, {"G23_mpa", 60},
        {"G13_mpa", G}, {"nu12", 0.3}, {"nu13", 0}, {"nu23", 0}, {"axis1", {1, 0, 0}}, {"axis3", {0, 0, 1}}, {"density_g_cm3", light},
        {"strength_mpa", {{"13", 0.5}, {"23", 0.3}}}}}}}};
    s["interfaces"] = {{"default", "bonded"}};
    for (const Box& part : {lower, core, upper}) s["fixtures"].push_back(face(part, 0, 0.0));
    s["gravity_g"] = {0, 0, -g};
    s["return_mesh"] = true;
    const json out = solved(s);
    const double w = b * (2 * t * 2.7 + c * light) * 1e-9 * kG * g, D = b * facing * (t * d * d / 2 + t * t * t / 6), S = G * b * d * d / c;
    const double sag = w * std::pow(L, 4) / (8 * D) + w * L * L / (2 * S);
    INFO("sag ", most(out, "max_disp_mm"), " mm, theory ", sag);
    CHECK(most(out, "max_disp_mm") == doctest::Approx(sag).epsilon(0.02));
    json shear;
    for (const json& one : out["directional"]["stresses"])
        if (one["direction"] == "13") shear = one;
    const double there = w * (L - shear["at_mm"][0].get<double>()) / (b * d);
    INFO("core shear ", shear.dump(), ", theory ", there);
    CHECK(shear["stress_mpa"].get<double>() == doctest::Approx(there).epsilon(0.05));
    CHECK(out["directional"]["fos"].get<double>() == doctest::Approx(0.5 / shear["stress_mpa"].get<double>()).epsilon(0.02));

    // Halfway, on the outside of the upper facing. The facings follow the whole curve of the strip, also the part that comes from the
    // shear of the core and turns the other way, so they bend a little less by themselves than the strip does.
    const auto points = out["mesh"]["points"].get<std::vector<double>>();
    const auto along = out["stress_xx"].get<std::vector<double>>();
    double sum = 0.0, at = 0.0;
    int count = 0;
    for (std::size_t i = 0; i < along.size(); ++i)
        if (std::abs(points[3 * i + 2] - (2 * t + c)) < 1e-6 && std::abs(points[3 * i] - L / 2) < 6 && std::abs(points[3 * i + 1] - b / 2) < 10)
            sum += along[i], at += std::pow(L - points[3 * i], 2), ++count;
    REQUIRE(count > 3);
    const double facings = b * facing * t * t * t / 6, sheared = w / S, bent = (w * at / count / 2 + facings * sheared) / D;
    const double outside = facing * (bent * (c / 2 + t) - sheared * t / 2);
    INFO("facing ", sum / count, " MPa, theory ", outside);
    CHECK(sum / count == doctest::Approx(outside).epsilon(0.02));

    // The core counts in none of the numbers of the facings, not even where the load goes through it.
    CHECK(most(out, "min_fos") == doctest::Approx(270 / most(out, "max_von_mises_mpa")).epsilon(0.03));
    for (const json& spot : out["hot_spots"]) {
        const double z = spot["location_mm"][2];
        CHECK((z < t + 1e-6 || z > t + c - 1e-6));
    }
    CHECK(out["material"]["body_summary"].contains("1"));
    CHECK_FALSE(out["material"]["body_summary"].contains("2"));
    CHECK(out["material_yield_mpa"].dump().find("null") != std::string::npos);

    // An even material given by directions gives what the same material gives in the ordinary way.
    json even = s, plain = s;
    even["material"]["per_body"]["2"] = {{"E1_mpa", 312}, {"E2_mpa", 312}, {"E3_mpa", 312}, {"G12_mpa", G}, {"G23_mpa", G}, {"G13_mpa", G},
        {"nu12", 0.3}, {"nu13", 0.3}, {"nu23", 0.3}, {"axis1", {1, 0, 0}}, {"axis3", {0, 0, 1}}, {"density_g_cm3", light}};
    plain["material"]["per_body"]["2"] = {{"E_mpa", 312}, {"nu", 0.3}, {"density_g_cm3", light}, {"yield_mpa", 1e4}};
    const json one = solved(even), other = solved(plain);
    for (const char* key : {"max_disp_mm", "max_von_mises_mpa", "min_fos", "max_von_mises_raw_mpa", "min_fos_raw", "max_principal_mpa", "max_tresca_mpa"})
        CHECK_MESSAGE(most(one, key) == doctest::Approx(most(other, key)).epsilon(1e-3), key);
    CHECK(one["summary"]["directional_fos"].is_null());
    CHECK_FALSE(other["summary"].contains("fos_by_direction"));
    CHECK(other["directional"]["governed_by"].get<std::string>().find("wrinkling") != std::string::npos);
    CHECK(one["warnings"].dump().find("direction_not_judged: no safety factor counts the stress of body 2,") != std::string::npos);
}

TEST_CASE("the facings of a pressed sandwich wrinkle where NASA's design rules put it") {
    const double L = 120, b = 40, t = 1, c = 10, facing = 70000;
    const Box lower{0, 0, 0, L, b, t}, core{0, 0, t, L, b, c}, upper{0, 0, t + c, L, b, t};
    const json skin{{"E_mpa", facing}, {"nu", 0.3}, {"density_g_cm3", 2.7}, {"yield_mpa", 270.0}};
    const auto honeycomb = [](double G) {
        return json{{"E1_mpa", 1}, {"E2_mpa", 1}, {"E3_mpa", 1000}, {"G12_mpa", 1}, {"G23_mpa", G}, {"G13_mpa", 2 * G}, {"nu12", 0.3}, {"nu13", 0},
                    {"nu23", 0}, {"axis1", {1, 0, 0}}, {"axis3", {0, 0, 1}}, {"density_g_cm3", 0.05}, {"strength_mpa", {{"13", 5}, {"23", 3}}}};
    };
    const auto solid = [](double E) { return json{{"E_mpa", E}, {"nu", 0.3}, {"density_g_cm3", 0.1}, {"yield_mpa", 50.0}}; };
    const json foam = solid(1000);
    // Rollers at two sides and forces on the ends of the facings: the same stress everywhere in them.
    const auto pressed = [&](const json& middle, double x, double y) {
        json s = study({lower, core, upper}, 5.0, 0.3);
        s["material"] = {{"per_body", {{"1", skin}, {"2", middle}, {"3", skin}}}};
        s["interfaces"] = {{"default", "bonded"}};
        s["loads"] = json::array();
        for (const Box& part : {lower, core, upper})
            for (const int axis : {0, 1}) {
                json side = face(part, axis, 0.0, 80);
                side["dofs"] = {axis};
                s["fixtures"].push_back(side);
            }
        json down = face(lower, 2, 0.0, 80);
        down["dofs"] = {2};
        s["fixtures"].push_back(down);
        for (const Box& part : {lower, upper}) {
            s["loads"].push_back({{"type", "force"}, {"vector", {-x * b * t, 0, 0}}, {"faces", face(part, 0, L)}});
            if (y != 0) s["loads"].push_back({{"type", "force"}, {"vector", {0, -y * L * t, 0}}, {"faces", face(part, 1, b, 80)}});
        }
        return solved(s);
    };
    const auto rows = [](const json& out) {
        std::vector<json> found;
        for (const json& one : out["directional"]["stresses"])
            if (one["direction"] == "wrinkling") found.push_back(one);
        return found;
    };
    const double stiff = 0.33 * std::sqrt(1000 * facing * t / c), shears = 30 * c / (2 * t);
    const double soft = 0.5 * std::cbrt(facing * 1000 * (1000 / 2.6) / (1 - 0.09));
    for (const auto& [middle, limit, x] : {std::tuple{honeycomb(400), stiff, 200.0}, {honeycomb(30), shears, 100.0}, {foam, soft, 400.0}, {solid(100), 100 / 2.6 * c / (2 * t), 100.0}}) {
        const json out = pressed(middle, x, 0);
        const auto found = rows(out);
        REQUIRE(found.size() == 2);
        for (const json& one : found) {
            INFO(one.dump());
            CHECK(one["strength_mpa"].get<double>() == doctest::Approx(limit).epsilon(1e-3));
            CHECK(one["stress_mpa"].get<double>() == doctest::Approx(x).epsilon(0.08));  // foam takes a little of it
            CHECK(one["core"] == "body 2");
            CHECK(one["thickness_mm"].get<double>() == doctest::Approx(t).epsilon(1e-4));
        }
        CHECK(most(out, "directional_fos") == doctest::Approx(limit / x).epsilon(0.08));
        CHECK(out["directional"]["governed_by"].get<std::string>().find("wrinkling") != std::string::npos);
        CHECK(out["summary"].contains("fos_by_direction") == middle.contains("E1_mpa"));
        CHECK((out["directional"]["not_checked"].dump().find("dimples") != std::string::npos) == middle.contains("E1_mpa"));
    }

    // The metal holds, and the panel does not.
    const json gives = pressed(solid(100), 240, 0);
    CHECK(most(gives, "min_fos") > 1.0);
    CHECK(most(gives, "directional_fos") < 1.0);
    CHECK(gives["directional"]["verdict"] == "fail");
    CHECK(gives["warnings"].dump().find("facing_wrinkles: under the load the compression in body ") != std::string::npos);
    CHECK(gives["directional"]["headline"].get<std::string>().find("It can wrinkle") == 0);

    // Pressed alike both ways: u^3 = R u^2 + R^3. Pulled one way, only the other counts. Pulled both ways, nothing wrinkles.
    CHECK(most(pressed(foam, 300, 300), "directional_fos") == doctest::Approx(soft / 300 / 1.46557).epsilon(0.03));
    CHECK(most(pressed(foam, 300, -300), "directional_fos") == doctest::Approx(soft / 300).epsilon(0.03));
    CHECK(most(pressed(foam, -300, -300), "directional_fos") == 15.0);
}

TEST_CASE("only thin flat facings on both sides of a soft core count as a sandwich") {
    const double L = 100, b = 40;
    const json skin{{"E_mpa", 70000}, {"nu", 0.3}, {"density_g_cm3", 2.7}, {"yield_mpa", 270.0}}, foam{{"E_mpa", 100}, {"nu", 0.3}, {"density_g_cm3", 0.1}, {"yield_mpa", 2.0}};
    const auto judged = [&](const Box& lower, const Box& core, const Box& upper, const json& middle) {
        json s = study({lower, core, upper}, 6.0, 0.3);
        s["material"] = {{"per_body", {{"1", skin}, {"2", middle}, {"3", skin}}}};
        s["interfaces"] = {{"default", "bonded"}};
        for (const Box& part : {lower, core, upper}) s["fixtures"].push_back(face(part, 0, 0.0));
        s["gravity_g"] = {0, 0, -10};
        return solved(s)["summary"].contains("directional_fos");
    };
    CHECK(judged({0, 0, 0, L, b, 2}, {0, 0, 2, L, b, 10}, {0, 0, 12, L, b, 2}, foam));
    CHECK_FALSE(judged({0, 0, 0, L, b, 2}, {0, 0, 2, L, b, 10}, {0, 0, 12, L, b, 2}, skin));    // a core as stiff as they are
    CHECK_FALSE(judged({0, 0, 0, L, b, 12}, {0, 0, 12, L, b, 25}, {0, 0, 37, L, b, 12}, foam));  // blocks, not facings
    CHECK_FALSE(judged({0, 0, 0, L, b, 2}, {0, 0, 2, L, b, 10}, {45, 15, 12, 10, 10, 4}, foam));  // on one side a block
}

TEST_CASE("the size of an attached unit counts for the frequencies, not for its weight at rest") {
    const Box bar{0, 0, 0, 200, 10, 10};
    json s = study({bar}, 3.3, 0.3);  // at 5 mm the bar twists 2.8 % too fast
    s["material"]["density_g_cm3"] = 1e-4;
    s["fixtures"].push_back(face(bar, 0, 0.0));
    s["masses"] = json::array({{{"faces", face(bar, 0, 200.0)}, {"mass_g", 500.0}, {"size_mm", {60, 80, 120}}}});
    const auto hz = [](const json& study) {
        const json out = fea_run_modal(study, 4);
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
        return out["freqs_hz"].get<std::vector<double>>();
    };
    // Bending up and down turns it about y, sideways about z.
    const double EI = kE * 1e4 / 12, L = 200, mass = 500e-6;
    std::vector<double> theory;
    for (const double across : {120.0, 80.0}) {
        const double J = mass / 12 * (60 * 60 + across * across), a = mass * J, b = mass * 4 * EI / L + J * 12 * EI / (L * L * L),
                     c = 12 * EI * EI / (L * L * L * L), root = std::sqrt(b * b - 4 * a * c);
        for (const double square : {(b - root) / (2 * a), (b + root) / (2 * a)}) theory.push_back(std::sqrt(square) / (2 * std::acos(-1.0)));
    }
    theory.push_back(std::sqrt(kE / 2.6 * 0.140577 * 1e4 / L / (mass / 12 * (80 * 80 + 120 * 120))) / (2 * std::acos(-1.0)));  // twist
    std::sort(theory.begin(), theory.end());
    const std::vector<double> got = hz(s);
    for (std::size_t m = 0; m < 4; ++m) CHECK(got[m] == doctest::Approx(theory[m]).epsilon(0.01));

    s["gravity_g"] = {0, 0, -1};
    json point = s;
    point["masses"][0].erase("size_mm");
    CHECK(most(solved(s), "max_disp_mm") == most(solved(point), "max_disp_mm"));
    for (const json& bad : {json("large"), json::array({10, 20}), json::array({10, 0, 0}), json::array({-10, 20, 30})}) {
        s["masses"][0]["size_mm"] = bad;
        CHECK(fea_run_modal(s, 2).value("error", "").find("size_mm must be the lengths of its box") != std::string::npos);
    }
    s["masses"][0]["size_mm"] = {60, 80, 120};
    s.erase("gravity_g");
    s["rotation"] = {{"axis", {1, 0, 0}}, {"rpm", 100}};
    CHECK(fea_run_modal(s, 2).value("error", "").find("does not count in a part that turns") != std::string::npos);
}

TEST_CASE("a shaken unit pushes on the whole of its face, not on a sample of its nodes") {
    // Without sideways contraction a bar that swings lengthwise moves alike all over each cross-section.
    const Box bar{0, 0, 0, 40, 30, 30};
    json s = study({bar}, 3.0, 0.0);
    json held = face(bar, 0, 0.0), end = face(bar, 0, 40.0);
    held["tol_mm"] = end["tol_mm"] = 2.5;  // every node of both, for its points stand further apart than the nodes
    s["fixtures"].push_back(held);
    s["masses"] = json::array({{{"faces", end}, {"mass_g", 50000.0}}});
    s["gravity_g"] = {0, 0, -1};
    s["return_mesh"] = true;
    const json mesh = solved(s)["mesh"];
    for (const char* key : {"gravity_g", "return_mesh", "step_path", "target_size_mm", "mesh_order"}) s.erase(key);
    s.update(mesh);
    const auto points = mesh["points"].get<std::vector<double>>();
    for (const bool shaken : {false, true}) {
        CAPTURE(shaken);
        json one = s;
        if (shaken) one["base_motion"] = {{"direction", {1, 0, 0}}, {"accel_g", 1.0}, {"sweep_hz", {5.0}}};
        else one["up_to_hz"] = 4000.0;
        const json out = fea_run_modal(one, 4);
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
        CHECK(out["all_modes_counted"] == true);
        const auto shapes = out["mode_shapes"].get<std::vector<double>>();
        const double own = 40 * 900 * kRho * 1e-3;
        // Two bends come first. With w^2 = k / (M + m / 3) the bar itself counts for a third.
        const double hz = std::sqrt(kE * 900 / 40 / ((50000 + own / 3) * 1e-6)) / (2 * std::acos(-1.0));
        CHECK(out["freqs_hz"][2].get<double>() == doctest::Approx(hz).epsilon(1e-4));
        double low = 1e9, high = -1e9;
        std::size_t on_end = 0;
        for (std::size_t n = 0; 3 * n < points.size(); ++n) {
            if (std::abs(points[3 * n] - 40) > 1e-6) continue;
            const double x = std::abs(shapes[2 * points.size() + 3 * n]);
            low = std::min(low, x), high = std::max(high, x), ++on_end;
        }
        CHECK(on_end > 400);
        CHECK(high == doctest::Approx(1.0).epsilon(1e-6));
        CHECK(low == doctest::Approx(1.0).epsilon(1e-5));
        if (!shaken) continue;
        const json& steady = out["steady_shape"];
        if (steady.is_array()) {
            const auto still = steady.get<std::vector<double>>();
            for (std::size_t n = 0; 3 * n < points.size(); ++n)
                if (std::abs(points[3 * n] - 40) < 1e-6)
                    CHECK(std::abs(still[3 * n]) == doctest::Approx((50000 + own / 2) * 1e-6 * kG * 40 / (kE * 900)).epsilon(1e-4));
        }
    }
}

TEST_CASE("a column buckles under its own weight where Greenhill says") {
    const Box column{0, 0, 0, 10, 10, 200};
    json s = study({column}, 5.0, 0.3);
    s["fixtures"].push_back(face(column, 2, 0.0));
    s["gravity_g"] = {0, 0, -50};
    const json out = fea_run_buckling(s, 2);
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    const double inertia = 1e4 / 12, weight = kRho * 1e-9 * kG * 50 * 2e4;
    CHECK(out["critical_load_factor"].get<double>() == doctest::Approx(7.837 * kE * inertia / 4e4 / weight).epsilon(0.01));
    CHECK(out["reference_load_n"].get<double>() == doctest::Approx(weight).epsilon(1e-4));

    s["rotation"] = {{"axis", {0, 0, 1}}, {"rpm", 100}};
    CHECK(fea_run_buckling(s, 2).value("error", "").find("rotation") != std::string::npos);
}

TEST_CASE("a load above a column buckles it sooner, and one that hangs below its top later") {
    const Box column{0, 0, 0, 10, 10, 200};
    json s = study({column}, 5.0, 0.3);
    s["fixtures"].push_back(face(column, 2, 0.0));
    const double euler = kE * 1e4 / 12 / 4e4;  // E I / L^2
    // The force follows the lean of a rigid arm of height h: cos(k L) = k h sin(k L).
    for (const auto& [height, exact] : {std::pair{200.0, 0.740174}, {100.0, 1.159658}, {-100.0, 6.045275}}) {
        double x = std::sqrt(exact);
        CHECK(std::cos(x) == doctest::Approx(x * height / 200.0 * std::sin(x)).epsilon(1e-4));
        json push = s, weigh = s;
        push["loads"] = json::array({{{"type", "force"}, {"vector", {0, 0, -100}}, {"at", {5, 5, 200 + height}}, {"faces", face(column, 2, 200.0)}}});
        weigh["material"]["density_g_cm3"] = 1e-9;  // only the attached mass counts
        weigh["gravity_g"] = {0, 0, -100 / (1e-6 * kG * 5000)};
        weigh["masses"] = json::array({{{"faces", face(column, 2, 200.0)}, {"mass_g", 5000.0}, {"at", {5, 5, 200 + height}}}});
        for (const json& load : {push, weigh}) {
            const json out = fea_run_buckling(load, 2);
            REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
            CHECK(100 * out["critical_load_factor"].get<double>() == doctest::Approx(exact * euler).epsilon(0.015));
        }
    }
}

TEST_CASE("a mass that stands on a column swings slower the nearer its weight is to buckling it") {
    const double L = 200, stiff = kE * 1e4 / 12, grams = 5000;
    const Box column{0, 0, 0, 10, 10, L};
    json s = study({column}, 5.0, 0.3);
    s["material"]["density_g_cm3"] = 1e-3;  // the mass alone swings
    s["fixtures"].push_back(face(column, 2, 0.0));
    for (const double arm : {0.0, 60.0}) {
        s["masses"] = json::array({{{"faces", face(column, 2, L)}, {"mass_g", grams}, {"at", {5, 5, L + arm}}}});
        // Sideways force for one mm of the mass, from the beam that bends under its weight P: with a = sqrt(P/EI),
        // P / ((s/a + h c)/(c - h a s) - L - h). Without weight it is the limit of a small P.
        const auto spring = [&](double p) {
            const double a = std::sqrt(p / stiff), c = std::cos(a * L), n = std::sin(a * L);
            return p / ((n / a + arm * c) / (c - arm * a * n) - L - arm);
        };
        const auto hertz = [&](double k) { return std::sqrt(k / (grams * 1e-6)) / 6.283185307179586; };
        double critical = 1.0;  // the least weight that leaves no spring
        while (std::cos(std::sqrt(critical / stiff) * L) > arm * std::sqrt(critical / stiff) * std::sin(std::sqrt(critical / stiff) * L)) critical *= 1.0001;
        for (const double share : {0.0, 0.5, 0.9, -1.0}) {  // of the buckling weight, -1 hangs from it
            json loaded = s;
            if (share != 0.0) loaded["gravity_g"] = {0, 0, -share * critical / (grams * 1e-6 * kG)};
            const json out = fea_run_modal(loaded, 1);
            REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
            const double got = out["freqs_hz"][0].get<double>();
            if (share < 0) {  // the same formula with tanh
                const double p = critical, a = std::sqrt(p / stiff), c = std::cosh(a * L), n = std::sinh(a * L);
                CHECK(got == doctest::Approx(hertz(p / (L + arm - (n / a + arm * c) / (c + arm * a * n)))).epsilon(0.01));
                continue;
            }
            const double exact = hertz(spring(share == 0.0 ? 1e-3 * critical : share * critical));
            MESSAGE("arm ", arm, " mm, ", share, " of the buckling weight: ", got, " Hz, theory ", exact);
            CHECK(got == doctest::Approx(exact).epsilon(share > 0.8 ? 0.03 : 0.01));
            CHECK(out.contains("steady_load") == (share != 0.0));
            if (share != 0.0) CHECK(out["steady_load"]["force_n"][2].get<double>() == doctest::Approx(-share * critical).epsilon(1e-3));
        }
        s["gravity_g"] = {0, 0, -1.05 * critical / (grams * 1e-6 * kG)};
        CHECK(fea_run_modal(s, 1).value("error", "").find("buckles under this load") != std::string::npos);
        s.erase("gravity_g");
    }
}

TEST_CASE("the work of a force on a rigid arm is exact to second order in the tilt of its face") {
    // Four nodes of unequal share, so no symmetry hides a term.
    const std::vector<double> points{0, 0, 0, 9, 1, 0, 2, 7, 1, 8, 8, -1};
    const auto tie = RemotePoint::build(points, {0, 1, 2, 3}, {1.0, 2.0, 1.5, 0.7});
    REQUIRE(tie);
    const Eigen::Vector3d force(3, -5, -11), at(12, -4, 30), r = at - tie->centroid;
    const auto arm = LeverArm::build(points, *tie, at, force);
    REQUIRE(arm);
    for (const Eigen::Vector3d& way : {Eigen::Vector3d(1, 0, 0), Eigen::Vector3d(0, 1, 0), Eigen::Vector3d(0.3, -0.5, 0.8)}) {
        const auto left_out = [&](double size) {
            const Eigen::Matrix3d turn = Eigen::AngleAxisd(size, way.normalized()).toRotationMatrix() - Eigen::Matrix3d::Identity();
            double work = force.dot(turn * r);
            for (std::size_t i = 0; i < tie->nodes.size(); ++i)
                work -= tie->nodal_force(points, i, force, r.cross(force)).dot(turn * (RemotePoint::node(points, tie->nodes[i]) - tie->centroid));
            return -work;
        };
        const double t = 1e-3, second = (left_out(t) + left_out(-t)) / (t * t);
        CHECK(way.normalized().dot(arm->stiffness * way.normalized()) == doctest::Approx(second).epsilon(1e-5));
        // The matrix over the nodes gives the same for the same tilt.
        std::vector<Eigen::Vector3d> u;
        for (int id : tie->nodes) u.push_back(way.normalized().cross(RemotePoint::node(points, id) - tie->centroid));
        double energy = 0.0;
        arm->add_stiffness(points, [&](int a, int i, int b, int j, double k) { energy += u[a][i] * k * u[b][j]; });
        CHECK(energy == doctest::Approx(second).epsilon(1e-5));
    }
}

TEST_CASE("a block that rests on another presses on it with its own weight") {
    const Box low{0, 0, 0, 20, 20, 10}, high{0, 0, 10, 20, 20, 10};
    json s = study({low, high}, 4.0, 0.3);
    s["material"] = {{"per_body", {{"1", s["material"]}, {"2", s["material"]}}}};
    s["material"]["per_body"]["2"]["density_g_cm3"] = 2.7;
    s["fixtures"].push_back(face(low, 2, 0.0));
    s["fixtures"].push_back(face(high, 2, 20.0));
    s["fixtures"][1]["dofs"] = {0, 1};  // keeps it from sliding, not from sinking
    s["contact"] = {{"enabled", true}, {"max_gap_mm", 0.1}};
    s["gravity_g"] = {0, 0, -100};
    const json out = solved(s);
    const double weight = 2.7e-9 * kG * 100 * 4000;
    CHECK(out["contact"]["pairs"][0]["contact_force_n"].get<double>() == doctest::Approx(weight).epsilon(0.005));
    CHECK(out["body_load"]["mass_g"].get<double>() == doctest::Approx(4 * (2.7 + kRho)).epsilon(1e-6));
}

TEST_CASE("weight and rotation swing with the loads of a cycle, also where parts touch") {
    const json turning{{"gravity_g", {1, 2, 3}}, {"rotation", {{"axis", {0, 0, 1}}, {"at", {1, 0, 0}}, {"rpm", 900}}}};
    BodyLoads full, half;
    REQUIRE(read_body_loads(turning, full).empty());
    REQUIRE(read_body_loads(at_load(at_load(turning, -2.0), 0.25), half).empty());
    const Eigen::Vector3d at(7, -4, 5);
    CHECK((half.pull(at) + 0.5 * full.pull(at)).norm() < 1e-12 * full.pull(at).norm());

    const Box low{0, 0, 0, 20, 20, 10}, high{0, 0, 10, 20, 20, 10};
    json s = study({low, high}, 4.0, 0.0);
    s["material"]["ultimate_mpa"] = 1e6;  // no effect of the mean stress
    s["fixtures"].push_back(face(low, 2, 0.0));
    s["fixtures"].push_back(face(high, 0, 0.0));
    s["fixtures"][1]["dofs"] = {0, 1};
    s["contact"] = {{"enabled", true}, {"max_gap_mm", 0.1}};
    s["gravity_g"] = {0, 0, -100};
    const double peak = kRho * 1e-9 * kG * 100 * 20;  // at the bottom, under both blocks
    s["fatigue"] = {{"ultimate_mpa", 1e6}, {"yield_mpa", 250.0}, {"se_corrected_mpa", 100.0}, {"se_base_mpa", 200.0},
                    {"lmin", 0.5}, {"lmax", 2.0}};
    const json out = fea_run_fatigue(s);
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    CHECK(out["summary"]["cycle_ends"] == "solved");
    CHECK(most(out, "max_cycle_stress_mpa") == doctest::Approx(2.0 * peak).epsilon(0.02));
    CHECK(out["summary"]["theories"]["goodman"]["sa_eq_mpa"].get<double>() == doctest::Approx(0.75 * peak).epsilon(0.02));
    CHECK(out["body_load"]["force_n"][2].get<double>() == doctest::Approx(-kRho * 1e-9 * kG * 100 * 8000).epsilon(1e-4));
}

TEST_CASE("a bar that is spun up bends backwards as the theory says") {
    const Box bar{0, 0, 0, 200, 10, 10};
    json s = study({bar}, 5.0, 0.0);
    s["fixtures"].push_back(face(bar, 0, 0.0));
    const double alpha = 5000.0, line = kRho * 1e-9 * 100 * alpha;  // N/mm for each mm from the axis
    s["rotation"] = {{"at", {0, 5, 5}}, {"alpha_rad_s2", {0, 0, alpha}}};
    const json out = solved(s);
    // A load that grows evenly towards the free end, and the shear of a square section.
    const double bend = 11.0 * line * 200 * std::pow(200.0, 4) / (120.0 * kE * 1e4 / 12);
    const double shear = line * std::pow(200.0, 3) / 3 / (5.0 / 6 * kE / 2 * 100);
    CHECK(most(out, "max_disp_mm") == doctest::Approx(bend + shear).epsilon(0.005));
    const std::vector<double> force = out["body_load"]["force_n"];
    CHECK(force[1] == doctest::Approx(-line * 200 * 200 / 2).epsilon(1e-4));
    CHECK(std::abs(force[0]) + std::abs(force[2]) < 1e-4 * std::abs(force[1]));

    // Turning and speeding up at once is the sum of both.
    BodyLoads both, turns, starts;
    const json turn{{"axis", {1, 2, 2}}, {"at", {3, 0, 1}}, {"rpm", 700}};
    json all = turn;
    all["alpha_rad_s2"] = {4, 5, 6};
    REQUIRE(read_body_loads({{"rotation", all}}, both).empty());
    REQUIRE(read_body_loads({{"rotation", turn}}, turns).empty());
    REQUIRE(read_body_loads({{"rotation", {{"at", {3, 0, 1}}, {"alpha_rad_s2", {4, 5, 6}}}}}, starts).empty());
    const Eigen::Vector3d at(7, -4, 5), r = at - Eigen::Vector3d(3, 0, 1);
    CHECK((both.pull(at) - turns.pull(at) - starts.pull(at)).norm() < 1e-9);
    CHECK((starts.pull(at) + Eigen::Vector3d(4, 5, 6).cross(r)).norm() < 1e-9);
}

TEST_CASE("a yielding part is not stopped by its own second pass when the run has a name to cancel it by") {
    const Box bar{0, 0, 0, 120, 20, 6};
    json s = study({bar}, 6.0, 0.3);
    s["fixtures"].push_back(face(bar, 0, 0.0));
    s["loads"] = json::array({{{"type", "force"}, {"vector", {0, 0, -340}}, {"faces", face(bar, 0, 120.0)}}});
    s["material"]["plasticity"] = {{"enabled", true}};
    s["job_id"] = "yielding bar";  // as the app gives it
    const json out = solved(s);
    // The whole section flows at 250 b h^2 / 4 = 45 N m, against 340 N at 120 mm. The mesh and the held end carry more.
    const double factor = out["plasticity"]["collapse_factor"].get<double>();
    CHECK(factor > 1.10);
    CHECK(factor < 1.40);
}

TEST_CASE("weight and rotation that cannot be read are refused") {
    const Box bar{0, 0, 0, 60, 10, 10};
    json good = study({bar}, 5.0, 0.3);
    good["fixtures"].push_back(face(bar, 0, 0.0));
    const auto refused = [&](const char* key, const json& value, const char* says) {
        json s = good;
        s[key] = value;
        const json out = fea_run_static(s);
        CAPTURE(out.value("error", ""));
        CHECK_FALSE(out.value("ok", true));
        CHECK(out.value("error", "").find(says) != std::string::npos);
    };
    refused("gravity_g", {0, 1}, "gravity_g needs three numbers");
    refused("gravity_g", {0, 0, 0}, "at least one non-zero load");
    refused("rotation", {{"axis", {0, 0, 0}}, {"rpm", 5}}, "direction");
    refused("rotation", {{"axis", {0, 0, 1}}}, "rpm");
    refused("rotation", {{"at", {0, 0, 1}}, {"alpha_rad_s2", {0, 0, 0}}}, "direction");
    refused("rotation", {{"alpha_rad_s2", 3}}, "alpha_rad_s2");
    refused("rotation", {{"axis", {0, 0, 1}}, {"rpm", 5}, {"speed", 1}}, "unknown key: speed");
    refused("masses", json::array({{{"faces", face(bar, 0, 60.0)}, {"mass_g", 5.0}}}), "only with gravity_g or rotation");
    good["material"].erase("density_g_cm3");
    refused("gravity_g", {0, 0, -1}, "density_g_cm3");
    std::filesystem::remove(kStep);
}

namespace {

// (omega L^2 sqrt(rho A / E I))^2 of a beam that turns about its held end and swings out of the plane in which it
// turns, at the speed `turns` in the same unit. Its own pull at x is rho A turns^2 (L^2 - x^2) / 2. Ritz with x^2 to x^10.
double turning_beam(double turns) {
    constexpr int n = 9;
    Eigen::MatrixXd stiff(n, n), mass(n, n);
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) {
            const double a = i + 2, b = j + 2, s = a + b;
            stiff(i, j) = a * (a - 1) * b * (b - 1) / (s - 3) + turns * turns * a * b * (1 / (s - 1) - 1 / (s + 1)) / 2;
            mass(i, j) = 1 / (s + 1);
        }
    return Eigen::GeneralizedSelfAdjointEigenSolver<Eigen::MatrixXd>(stiff, mass).eigenvalues()(0);
}

json frequencies(const json& s, int modes) {
    const json out = fea_run_modal(s, modes);
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    return out;
}

}  // namespace

TEST_CASE("frequencies and buckling with a far end that slides, and half a beam for the whole one") {
    const double L = 300, stiff = kE * 1e4 / 12, line = kRho * 1e-9 * 100;  // N mm2, t/mm
    const Box bar{0, 0, 0, L, 10, 10};
    json s = study({bar}, 5.0, 0.3);
    json end = face(bar, 0, L);
    end["dofs"] = {1, 2};  // it can turn, and move along the bar
    s["fixtures"] = {face(bar, 0, 0.0), end};
    const json out = frequencies(s, 2);
    // Clamped and pinned: 3.9266^2, and 4.4934^2 for the column.
    CHECK(out["freqs_hz"][0].get<double>() ==
          doctest::Approx(3.92660 * 3.92660 / (L * L) * std::sqrt(stiff / line) / 6.283185307179586).epsilon(0.01));
    CHECK_FALSE(out.contains("warnings"));
    json load = face(bar, 0, L);
    s["loads"] = json::array({{{"type", "pressure"}, {"magnitude", 1.0}, {"faces", load}}});
    const json column = fea_run_buckling(s, 1, 1e6);
    REQUIRE_MESSAGE(column.value("ok", false), column.value("error", ""));
    CHECK(column["critical_load_factor"].get<double>() * 100 == doctest::Approx(4.49341 * 4.49341 * stiff / (L * L)).epsilon(0.015));
    s.erase("loads");

    // A beam held at both ends, and its half with a plane of symmetry in the middle.
    s["fixtures"] = {face(bar, 0, 0.0), face(bar, 0, L)};
    const double whole = frequencies(s, 1)["freqs_hz"][0].get<double>();
    const Box half{0, 0, 0, L / 2, 10, 10};
    json h = study({half}, 5.0, 0.3);
    json middle = face(half, 0, L / 2);
    middle["dofs"] = {0};
    h["fixtures"] = {face(half, 0, 0.0), middle};
    const json cut = frequencies(h, 1);
    CHECK(cut["freqs_hz"][0].get<double>() == doctest::Approx(whole).epsilon(0.001));
    CHECK(cut["warnings"].dump().find("symmetry_plane") != std::string::npos);

    // Half of a beam on two pins, shaken across: nothing in it is clamped. The first mode carries 4 / pi^3 of w L^2, of 1 / 8.
    json pin = face(half, 0, 0.0);
    pin["dofs"] = {1, 2};
    h["fixtures"] = {pin, middle};
    h["base_motion"] = {{"direction", {0, 0, 1}}, {"damping", 0.02}, {"sweep_hz", {50, 1000}}, {"accel_g", 1.0}};
    const json shaken = frequencies(h, 4);
    const double pi = 3.14159265358979324, bend = line * 9806.65 * L * L * 6 / 1000, first = 4 / (pi * pi * pi);
    CHECK(shaken["freqs_hz"][0].get<double>() == doctest::Approx(pi / 2 / (L * L) * std::sqrt(stiff / line)).epsilon(0.01));
    CHECK(shaken["shaking"]["sine"]["max_von_mises_mpa"].get<double>() ==
          doctest::Approx(bend * std::hypot(first / 0.04, 0.125 - first)).epsilon(0.03));
    h.erase("base_motion");

    // Held at the plane of symmetry alone it can slide two ways and turn. Then come the shapes of a free beam, 22.373 / (2 pi L^2).
    h["fixtures"] = json::array({middle});
    const json slides = frequencies(h, 4);
    CHECK(slides["n_rigid_modes"] == 3);
    CHECK(slides["freqs_hz"][2].get<double>() == 0.0);
    CHECK(slides["freqs_hz"][3].get<double>() == doctest::Approx(22.3733 / (2 * pi * L * L) * std::sqrt(stiff / line)).epsilon(0.01));
    CHECK(slides["warnings"].dump().find("free_to_move") != std::string::npos);
    h["gravity_g"] = {0, 0, -1};
    CHECK(fea_run_modal(h, 1).value("error", "").find("rigid-body modes free") != std::string::npos);
    h.erase("gravity_g");
    middle["dofs"] = {3};
    h["fixtures"] = json::array({middle});
    CHECK(fea_run_modal(h, 1).value("error", "").find("dofs must list") != std::string::npos);
}

TEST_CASE("heat buckles a bar between two walls, and slows its vibration before that") {
    const double L = 300, stiff = kE * 1e4 / 12, alpha = 1.2e-5, pi = 3.14159265358979324;
    const Box bar{0, 0, 0, L, 10, 10};
    json s = study({bar}, 5.0, 0.3);
    s["material"]["alpha_per_k"] = alpha;
    s["fixtures"] = {face(bar, 0, 0.0), face(bar, 0, L)};
    // Euler with both ends clamped, less what shear gives way: E A alpha rise = P / (1 + P / (5/6 G A)).
    const double euler = 4 * pi * pi * stiff / (L * L), shear = kE / 2.6 * 100 * 5 / 6;
    const double rise = euler / (1 + euler / shear) / (kE * 100 * alpha);
    const auto buckles = [&](const json& temperature) {
        s["temperature"] = temperature;
        const json out = fea_run_buckling(s, 1, 1e6);
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
        MESSAGE("buckles at " << out["critical_load_factor"].get<double>() << " times the rise, theory " << rise / 100);
        CHECK(out["critical_load_n"].is_null());
        CHECK(out["warnings"].dump().find("heat_at_fixed_face") != std::string::npos);
        return out;
    };
    const json even = buckles({{"uniform_c", 120.0}});
    CHECK(even["critical_load_factor"].get<double>() * 100 == doctest::Approx(rise).epsilon(0.01));
    CHECK(even["critical_temperature"]["max_c"].get<double>() == doctest::Approx(20 + rise).epsilon(0.01));
    // From 20 to 220 degrees along the bar: the push is that of the middle, 120.
    const auto at = [&](double x, double c) {
        json f = face(bar, 0, x);
        f["temp_c"] = c;
        return f;
    };
    s["material"]["k_w_mk"] = 45.0;
    const json slope = buckles({{"heat", {{"fixtures", {at(0.0, 20.0), at(L, 220.0)}}}}});
    CHECK(slope["critical_load_factor"].get<double>() == doctest::Approx(even["critical_load_factor"].get<double>()).epsilon(0.01));
    CHECK(slope["critical_temperature"]["max_c"].get<double>() == doctest::Approx(20 + 2 * rise).epsilon(0.015));
    s["temperature"] = {{"uniform_c", -80.0}};  // a cold bar is pulled
    CHECK_FALSE(fea_run_buckling(s, 1, 1e6).value("ok", true));

    // The clamped beam equation with a push p = P L^2 / (E I), here half of what buckles it.
    const auto beam = [&](double p) {
        const auto left = [&](double w) {
            const double root = std::sqrt(p * p / 4 + w * w), a = std::sqrt(root - p / 2), b = std::sqrt(root + p / 2);
            return 2 * a * b * (1 - std::cosh(a) * std::cos(b)) + (a * a - b * b) * std::sinh(a) * std::sin(b);
        };
        double low = 1.0, high = 30.0;
        for (int i = 0; i < 100; ++i) {
            const double w = 0.5 * (low + high);
            ((left(w) > 0) == (left(1.0) > 0) ? low : high) = w;
        }
        return low;
    };
    CHECK(beam(0.0) == doctest::Approx(4.730041 * 4.730041).epsilon(1e-5));
    s.erase("temperature");
    const double cold = frequencies(s, 1)["freqs_hz"][0].get<double>();
    s["temperature"] = {{"uniform_c", 20 + rise / 2}};
    const json hot = frequencies(s, 1);
    CHECK(hot["freqs_hz"][0].get<double>() / cold == doctest::Approx(beam(2 * pi * pi) / beam(0.0)).epsilon(0.005));
    CHECK(hot["temperature_load"]["max_c"].get<double>() == doctest::Approx(20 + rise / 2));
    s["temperature"] = {{"uniform_c", 20 + 1.1 * rise}};
    CHECK(fea_run_modal(s, 1).value("error", "").find("buckles under this load") != std::string::npos);

    // Held against expanding along x only, and hardly shaken: the stress is that of the heat, E alpha rise.
    const auto guided = [&](int axis, double x) {
        json f = face(bar, axis, x);
        f["dofs"] = json::array({axis});
        return f;
    };
    s["fixtures"] = json::array({guided(0, 0.0), guided(0, L), guided(1, 0.0), guided(2, 0.0)});
    s["temperature"] = {{"uniform_c", 70.0}};
    s["base_motion"] = {{"direction", {0, 0, 1}}, {"damping", 0.02}, {"sweep_hz", {50, 1000}}, {"accel_g", 1e-6}};
    CHECK(frequencies(s, 2)["shaking"]["sine"]["max_von_mises_mpa"].get<double>() == doctest::Approx(kE * alpha * 50).epsilon(1e-3));
    // Between two walls the peak is beside them, where the stress is read another way: as in the static study.
    s["fixtures"] = {face(bar, 0, 0.0), face(bar, 0, L)};
    const double shaken = frequencies(s, 2)["shaking"]["sine"]["max_von_mises_mpa"].get<double>();
    s.erase("base_motion");
    const json still = fea_run_static(s);
    REQUIRE_MESSAGE(still.value("ok", false), still.value("error", ""));
    CHECK(shaken == doctest::Approx(still["summary"]["max_von_mises_mpa"].get<double>()).epsilon(0.05));
}

TEST_CASE("a mass on a turning shaft swings at its frequency at rest less and plus the speed, in circles") {
    const Box shaft{0, 0, 0, 10, 10, 200};
    json s = study({shaft}, 5.0, 0.3);
    s["fixtures"].push_back(face(shaft, 2, 0.0));
    s["masses"] = json::array({{{"faces", face(shaft, 2, 200.0)}, {"mass_g", 2000.0}, {"at", {5, 5, 200}}}});
    const json rest = frequencies(s, 2);
    const double hz = 0.5 * (rest["freqs_hz"][0].get<double>() + rest["freqs_hz"][1].get<double>());
    CHECK_FALSE(rest.contains("quarter_shapes"));
    for (const double share : {0.2, 0.7, 0.95}) {
        s["rotation"] = {{"axis", {0, 0, 1}}, {"at", {5, 5, 0}}, {"rpm", 60 * share * hz}};
        const json out = frequencies(s, 2);
        MESSAGE(share, " of the critical speed: ", out["freqs_hz"][0].get<double>() / hz, " and ", out["freqs_hz"][1].get<double>() / hz);
        CHECK(out["freqs_hz"][0].get<double>() == doctest::Approx((1 - share) * hz).epsilon(share > 0.9 ? 0.01 : 0.002));
        CHECK(out["freqs_hz"][1].get<double>() == doctest::Approx((1 + share) * hz).epsilon(0.002));
        // The top runs in a circle: a quarter of a swing later it is as far out, square to where it was.
        const auto now = out["mode_shapes"].get<std::vector<double>>(), later = out["quarter_shapes"].get<std::vector<double>>();
        REQUIRE(now.size() == later.size());
        double a = 0, b = 0, both = 0;
        for (std::size_t i = 0; i < now.size() / 2; ++i) a += now[i] * now[i], b += later[i] * later[i], both += now[i] * later[i];
        CHECK(std::sqrt(b / a) == doctest::Approx(1.0).epsilon(0.02));
        CHECK(std::abs(both) < 0.02 * a);
        CHECK_FALSE(out.contains("participation"));
    }
    s["rotation"]["rpm"] = 60 * 1.02 * hz;
    CHECK(fea_run_modal(s, 2).value("error", "").find("critical speed") != std::string::npos);
    s["rotation"]["rpm"] = 60 * 0.5 * hz;
    s["gravity_g"] = {0, 0, -1};  // along the axis
    CHECK(fea_run_modal(s, 1).value("ok", false));
    s["gravity_g"] = {0, -1, 0};
    CHECK(fea_run_modal(s, 1).value("error", "").find("weight across the axis") != std::string::npos);
    s.erase("gravity_g");
    s["rotation"]["alpha_rad_s2"] = {0, 0, 10};
    CHECK(fea_run_modal(s, 1).value("error", "").find("steady speed") != std::string::npos);
}

TEST_CASE("a mass hangs on the whole of its face also in a part that turns") {
    // Up to 0.4.2 it hung on 250 nodes there. At a speed too slow to matter the twist of this cube read 2.1 % low.
    const Box cube{0, 0, 0, 60, 60, 60};
    json s = study({cube}, 6.0, 0.3);
    json held = face(cube, 2, 0.0), top = face(cube, 2, 60.0);
    held["tol_mm"] = top["tol_mm"] = 2.5;  // every node of both
    s["fixtures"].push_back(held);
    s["masses"] = json::array({{{"faces", top}, {"mass_g", 50000.0}}});
    const json rest = frequencies(s, 4);
    CHECK(rest["freqs_hz"][2].get<double>() == doctest::Approx(2489).epsilon(0.005));
    s["rotation"] = {{"axis", {0, 0, 1}}, {"at", {30, 30, 0}}, {"rpm", 0.001}};
    const json slow = frequencies(s, 4);
    CHECK(slow["all_modes_counted"] == true);
    for (std::size_t m = 0; m < 4; ++m) CHECK(slow["freqs_hz"][m].get<double>() == doctest::Approx(rest["freqs_hz"][m].get<double>()).epsilon(1e-6));
    // The pair of bends splits by the speed. The twist does not feel it.
    const double hz = 0.5 * (rest["freqs_hz"][0].get<double>() + rest["freqs_hz"][1].get<double>());
    s["rotation"]["rpm"] = 60 * 0.4 * hz;
    s["up_to_hz"] = 1.2 * hz;
    const json fast = frequencies(s, 4);
    MESSAGE("bend ", hz, " Hz, turning ", fast["freqs_hz"].dump());
    CHECK(fast["freqs_hz"][0].get<double>() == doctest::Approx(0.6 * hz).epsilon(0.01));
    CHECK(fast["freqs_hz"][1].get<double>() == doctest::Approx(1.4 * hz).epsilon(0.01));
    CHECK(fast["freqs_hz"][2].get<double>() == doctest::Approx(rest["freqs_hz"][2].get<double>()).epsilon(0.01));
}

TEST_CASE("a turning blade swings as fast as the theory of Southwell says, along and across its plane") {
    CHECK(std::sqrt(turning_beam(0)) == doctest::Approx(3.51602).epsilon(1e-5));
    CHECK(std::sqrt(turning_beam(4)) == doctest::Approx(5.5850).epsilon(1e-4));    // Wright and others, 1982
    CHECK(std::sqrt(turning_beam(10)) == doctest::Approx(11.2023).epsilon(1e-4));
    const double L = 200, wide = 8, thick = 4;  // turns about z, so it is thin across the plane
    const Box blade{0, 0, 0, L, wide, thick};
    json s = study({blade}, 4.0, 0.3);
    s["fixtures"].push_back(face(blade, 0, 0.0));
    const json rest = frequencies(s, 2);  // first across the plane, then in it
    const auto unit = [&](double t) { return std::sqrt(kE * t * t / 12 / (kRho * 1e-9)) / (L * L); };  // rad/s
    for (const double speed : {1.0, 2.0, 4.0}) {
        const double spin = speed * unit(thick), in_plane = spin / unit(wide);
        s["rotation"] = {{"axis", {0, 0, 1}}, {"at", {0, wide / 2, 0}}, {"rpm", spin * 60 / 6.283185307179586}};
        const json out = frequencies(s, 2);
        const double across = std::sqrt(turning_beam(speed) / turning_beam(0));
        const double along = std::sqrt((turning_beam(in_plane) - in_plane * in_plane) / turning_beam(0));
        std::vector<double> got{out["freqs_hz"][0].get<double>(), out["freqs_hz"][1].get<double>()};
        std::vector<double> exact{across * rest["freqs_hz"][0].get<double>(), along * rest["freqs_hz"][1].get<double>()};
        std::sort(exact.begin(), exact.end());
        MESSAGE("speed ", speed, ": ", got[0], " and ", got[1], " Hz, theory ", exact[0], " and ", exact[1]);
        for (int i = 0; i < 2; ++i) CHECK(got[i] == doctest::Approx(exact[i]).epsilon(0.01));
    }
}

TEST_CASE("a mass that stands off the tip of a turning arm swings as the pull on it says") {
    const double L = 200, off = 40, grams = 500, stiff = kE * 1e4 / 12;
    const Box arm{0, 0, 0, L, 10, 10};
    json s = study({arm}, 5.0, 0.3);
    s["material"]["density_g_cm3"] = 1e-3;
    s["fixtures"].push_back(face(arm, 0, 0.0));
    s["masses"] = json::array({{{"faces", face(arm, 0, L)}, {"mass_g", grams}, {"at", {L + off, 5, 5}}}});
    const double spin = 300;  // rad/s
    s["rotation"] = {{"axis", {0, 0, 1}}, {"at", {0, 5, 5}}, {"rpm", spin * 60 / 6.283185307179586}};
    const json out = frequencies(s, 2);
    const double p = grams * 1e-6 * spin * spin * (L + off), a = std::sqrt(p / stiff), c = std::cosh(a * L), n = std::sinh(a * L);
    const double square = p / (L + off - (n / a + off * c) / (c + off * a * n)) / (grams * 1e-6);
    MESSAGE(out["freqs_hz"].dump(), " Hz, theory ", std::sqrt(square - spin * spin) / 6.283185307179586, " and ", std::sqrt(square) / 6.283185307179586);
    CHECK(out["freqs_hz"][0].get<double>() == doctest::Approx(std::sqrt(square - spin * spin) / 6.283185307179586).epsilon(0.01));
    CHECK(out["freqs_hz"][1].get<double>() == doctest::Approx(std::sqrt(square) / 6.283185307179586).epsilon(0.01));
}

TEST_CASE("a heated bar between two walls is pressed as the theory says, also from a heat study") {
    const Box bar{0, 0, 0, 60, 10, 10};
    json s = study({bar}, 5.0, 0.3);
    s["material"]["alpha_per_k"] = 1.2e-5;
    const auto roller = [&](int axis, double at) {
        json f = face(bar, axis, at);
        f["dofs"] = {axis};
        return f;
    };
    s["fixtures"] = {roller(0, 0.0), roller(1, 0.0), roller(2, 0.0)};
    s["temperature"] = {{"uniform_c", 120.0}};
    const json loose = solved(s);
    CHECK(most(loose, "max_von_mises_raw_mpa") < 1e-3);
    CHECK(loose["displacement"].size() == loose["temperature"].size() * 3);
    CHECK(most(loose, "max_disp_mm") == doctest::Approx(1.2e-3 * std::sqrt(60.0 * 60 + 200)).epsilon(1e-5));
    s["fixtures"].push_back(roller(0, 60.0));
    const json held = solved(s);
    CHECK(most(held, "max_von_mises_mpa") == doctest::Approx(240.0).epsilon(1e-6));
    CHECK(most(held, "min_principal_mpa") == doctest::Approx(-240.0).epsilon(1e-6));
    CHECK(held["reactions"]["equilibrium_error_pct"].get<double>() < 1e-3);
    // The same from a heat study: 20 degrees at one end and 220 at the other are 100 more on average.
    s["temperature"] = {{"reference_c", 20.0},
                        {"heat", {{"material", {{"k_w_mk", 50.0}}}, {"fixtures", {face(bar, 0, 0.0), face(bar, 0, 60.0)}}}}};
    s["temperature"]["heat"]["fixtures"][0]["temp_c"] = 20.0;
    s["temperature"]["heat"]["fixtures"][1]["temp_c"] = 220.0;
    const json graded = solved(s);
    // Such a bar would also bow its end faces, which the walls press flat: more stress there, and none of it in the middle.
    int middle = 0;
    for (std::size_t i = 0; i < graded["temperature"].size(); ++i)
        if (std::abs(graded["temperature"][i].get<double>() - 120.0) < 15.0) {
            ++middle;
            CHECK(graded["stress_xx"][i].get<double>() == doctest::Approx(-240.0).epsilon(0.02));
        }
    CHECK(middle > 5);
    CHECK(most(graded, "max_von_mises_mpa") > 240.0);
    CHECK(graded["temperature_load"]["max_c"].get<double>() == doctest::Approx(220.0));
    // Half way on the way to the load.
    CHECK(most(solved(at_load(s, 0.5)), "max_von_mises_mpa") ==
          doctest::Approx(0.5 * most(graded, "max_von_mises_mpa")).epsilon(1e-6));
}

TEST_CASE("a heated bar closes its gap first and is pressed by the rest") {
    // 0.03 mm of room, and 0.072 mm of expansion: the wall is as stiff as steel and 60 mm long too, but stays cold.
    const Box bar{0, 0, 0, 60, 10, 10}, wall{60.03, 0, 0, 60, 10, 10};
    json s = study({bar, wall}, 5.0, 0.0);
    const json steel = s["material"];
    json hot = steel, cold = steel;
    hot["alpha_per_k"] = 1.2e-5;
    cold["alpha_per_k"] = 0.0;
    s["material"] = {{"per_body", {{"1", hot}, {"2", cold}}}};
    s["fixtures"] = {face(bar, 0, 0.0), face(wall, 0, 120.03)};
    s["contact"] = {{"max_gap_mm", 0.05}};
    s["temperature"] = {{"uniform_c", 120.0}};
    const json out = solved(s);
    const auto force = [](double pressed_mm) { return 100 * kE * pressed_mm / 120.03; };
    CHECK(out["reactions"]["equilibrium_error_pct"].get<double>() < 0.1);
    // The held end cannot widen, which adds stress there but leaves the force as it is. The contact springs give way a
    // little (P16), so the force lies between those with and without the largest overlap that the result states.
    const json& pair = out["contact"]["pairs"][0];
    CHECK(pair["contact_force_n"].get<double>() < 1.0001 * force(0.072 - 0.03));
    CHECK(pair["contact_force_n"].get<double>() > force(0.072 - 0.03 - pair["max_penetration_mm"].get<double>()));
    CHECK(pair["max_penetration_mm"].get<double>() < 0.01 * (0.072 - 0.03));
}

TEST_CASE("heat that a study cannot carry is refused and not left out") {
    const Box bar{0, 0, 0, 60, 10, 10};
    json s = study({bar}, 5.0, 0.3);
    s["fixtures"].push_back(face(bar, 0, 0.0));
    s["temperature"] = {{"uniform_c", 120.0}};
    const auto refused = [](const json& out, const char* why) {
        CHECK(out["ok"] == false);
        CHECK_MESSAGE(out.value("error", "").find(why) != std::string::npos, out.value("error", ""));
    };
    refused(fea_run_static(s), "alpha_per_k");
    refused(fea_run_modal(s, 3), "alpha_per_k");
    refused(fea_run_buckling(s, 3, 1e6), "alpha_per_k");
    s["material"]["alpha_per_k"] = 1.2e-5;
    json loose = s;
    loose["fixtures"] = json::array();
    refused(fea_run_modal(loose, 3), "fixture");
    refused(fea_run_fatigue(s), "temperature");
    json bad = s;
    bad["temperature"] = {{"uniform", 120.0}};
    refused(fea_run_static(bad), "unknown key");
    bad["temperature"] = json::object();
    refused(fea_run_static(bad), "either uniform_c or heat");
    bad["temperature"] = {{"uniform_c", -300.0}};
    refused(fea_run_static(bad), "-273.15");
    bad = s;
    bad["bolts"] = json::array({json::object()});
    CHECK(fea_run_static(bad)["ok"] == false);
    CHECK(solved(s)["warnings"].dump().find("heat_at_fixed_face") != std::string::npos);
}
