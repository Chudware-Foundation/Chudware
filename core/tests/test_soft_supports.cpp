// Supports that give way (`stiffness_n_mm`, sim/support_forces.h) against formulas.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

#include <Eigen/Eigenvalues>
#include <nlohmann/json.hpp>

#include "environment_test_support.h"
#include "quadratic_mesh.h"
#include "sim/fea_buckling.h"
#include "sim/fea_run.h"

using namespace chudware::sim;
using nlohmann::json;

namespace {

constexpr double kPi = 3.14159265358979324;

// A box with one corner at the origin, of six tetrahedra per cell.
json block(const std::array<double, 3>& size, const std::array<int, 3>& cells, double E, double nu = 0.3) {
    const auto node = [&](int i, int j, int k) { return (k * (cells[1] + 1) + j) * (cells[0] + 1) + i; };
    json points = json::array(), tets = json::array();
    for (int k = 0; k <= cells[2]; ++k)
        for (int j = 0; j <= cells[1]; ++j)
            for (int i = 0; i <= cells[0]; ++i)
                for (const double x : {size[0] * i / cells[0], size[1] * j / cells[1], size[2] * k / cells[2]}) points.push_back(x);
    constexpr int split[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6}, {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
    for (int k = 0; k < cells[2]; ++k)
        for (int j = 0; j < cells[1]; ++j)
            for (int i = 0; i < cells[0]; ++i) {
                const int corner[8] = {node(i, j, k), node(i + 1, j, k), node(i + 1, j + 1, k), node(i, j + 1, k),
                                       node(i, j, k + 1), node(i + 1, j, k + 1), node(i + 1, j + 1, k + 1), node(i, j + 1, k + 1)};
                for (const auto& tet : split)
                    for (const int v : tet) tets.push_back(corner[v]);
            }
    return quadratic({{"points", points}, {"tets", tets}, {"nodes_per_elem", 4},
                      {"material", {{"E_mpa", E}, {"nu", nu}, {"yield_mpa", 250.0}, {"density_g_cm3", 7.85}, {"alpha_per_k", 1.2e-5}}}});
}

// The face of that box where `axis` has the value `at`.
json face(const std::array<double, 3>& size, int axis, double at) {
    std::array<double, 3> normal{};
    normal[axis] = 1.0;
    json out{{"points", json::array()}, {"tol_mm", 2.0}, {"face_normal", normal}, {"perp_tol_mm", 0.01}};
    const int u = (axis + 1) % 3, v = (axis + 2) % 3;
    for (int i = 0; i <= 40; ++i)
        for (int j = 0; j <= 40; ++j) {
            std::array<double, 3> p{};
            p[axis] = at, p[u] = size[u] * i / 40.0, p[v] = size[v] * j / 40.0;
            out["points"].push_back(p);
        }
    return out;
}

json soft(json where, const json& stiffness) {
    where["stiffness_n_mm"] = stiffness;
    return where;
}

json solved(json out) {
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    return out;
}

// The six frequencies, Hz, of a stiff steel block whose lower face stands on springs `k`, N/mm, along x, y and z.
std::array<double, 6> rigid_on_springs(const std::array<double, 3>& size, const std::array<double, 3>& k) {
    // About the middle of the face: x, y, z, then the turns. The springs are spread evenly over the face.
    const double m = 7.85e-9 * size[0] * size[1] * size[2], h = size[2] / 2;  // tonnes
    const auto square = [](double a) { return a * a; };
    Eigen::Matrix<double, 6, 6> K = Eigen::Matrix<double, 6, 6>::Zero(), M = K;
    K.diagonal() << k[0], k[1], k[2], k[2] * square(size[1]) / 12, k[2] * square(size[0]) / 12,
        (k[0] * square(size[1]) + k[1] * square(size[0])) / 12;
    M.diagonal() << m, m, m, m * (square(size[1]) + square(size[2])) / 12 + m * h * h,
        m * (square(size[0]) + square(size[2])) / 12 + m * h * h, m * (square(size[0]) + square(size[1])) / 12;
    M(0, 4) = M(4, 0) = m * h;
    M(1, 3) = M(3, 1) = -m * h;
    const Eigen::VectorXd w2 = Eigen::GeneralizedSelfAdjointEigenSolver<Eigen::MatrixXd>(K, M).eigenvalues();
    std::array<double, 6> out{};
    for (int i = 0; i < 6; ++i) out[static_cast<std::size_t>(i)] = std::sqrt(w2(i)) / (2 * kPi);
    return out;
}

}  // namespace

TEST_CASE("a stiff block on soft supports swings at the six frequencies of a rigid body on springs") {
    const std::array<double, 3> size{40, 30, 20}, k{3e4, 5e4, 9e4};
    json s = block(size, {4, 3, 2}, 2e8);
    s["fixtures"] = json::array({soft(face(size, 2, 0.0), k)});
    const json out = solved(fea_run_modal(s, 7));

    const auto theory_hz = rigid_on_springs(size, k);
    for (int i = 0; i < 6; ++i) {
        const double theory = theory_hz[i], got = out["freqs_hz"][i];
        MESSAGE("mode " << i + 1 << ": " << got << " Hz, theory " << theory);
        CHECK(got == doctest::Approx(theory).epsilon(1e-3));
    }
    CHECK(out["mode_shapes"].size() == 7 * s["points"].size());
    CHECK(out["n_nodes"] == s["points"].size() / 3);
    CHECK(out["freqs_hz"][6].get<double>() > 10 * out["freqs_hz"][5].get<double>());

    // Held rigidly it does not swing like that at all.
    s["fixtures"] = json::array({face(size, 2, 0.0)});
    CHECK(solved(fea_run_modal(s, 1))["freqs_hz"][0].get<double>() > 10 * out["freqs_hz"][5].get<double>());
}

// Where the factor of the stiffness does not fit in memory, the frequencies come from a search that needs none.
TEST_CASE("a block too large for the memory swings at the frequencies of theory too") {
    const std::array<double, 3> size{40, 30, 20}, k{3e4, 5e4, 9e4};
    json s = block(size, {32, 24, 16}, 2e8);
    s["fixtures"] = json::array({soft(face(size, 2, 0.0), k)});
    chudware::test::setOrUnsetEnvironment("CHUDWARE_MEM_CAP_GB", "3");  // the governor never allows less
    const auto start = std::chrono::steady_clock::now();
    const json out = fea_run_modal(s, 7);
    chudware::test::setOrUnsetEnvironment("CHUDWARE_MEM_CAP_GB", nullptr);
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    MESSAGE("nodes: ", s["points"].size() / 3, ", ", std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), " s");
    CHECK(out["all_modes_counted"] == false);
    CHECK(out["warnings"].dump().find("modes_not_counted: this mesh is too large for the memory here") != std::string::npos);
    const auto theory = rigid_on_springs(size, k);
    for (std::size_t i = 0; i < 6; ++i) CHECK(out["freqs_hz"][i].get<double>() == doctest::Approx(theory[i]).epsilon(1e-3));
    CHECK(out["freqs_hz"][6].get<double>() > 10 * theory[5]);
}

TEST_CASE("a soft support adds its own movement and tilt to a beam, and carries the load") {
    const std::array<double, 3> size{120, 10, 10};
    const double force = 50.0, kz = 2e4, kx = 4e4;
    json s = block(size, {24, 2, 2}, 2e5);
    s["loads"] = {{{"type", "force"}, {"faces", face(size, 0, size[0])}, {"vector", {0, 0, -force}}}};
    const auto tip = [&](const json& fixture) {
        s["fixtures"] = json::array({fixture});
        const json out = solved(fea_run_static(s));
        const json& forces = out["reactions"]["supports"];
        REQUIRE(forces.size() == 1);
        CHECK(forces[0]["force_n"][2].get<double>() == doctest::Approx(force).epsilon(1e-4));
        CHECK(std::abs(forces[0]["moment_nmm"][1].get<double>()) == doctest::Approx(force * size[0]).epsilon(1e-3));
        CHECK(std::abs(out["reactions"]["equilibrium_error_pct"].get<double>()) < 1e-3);
        return out["summary"]["max_disp_mm"].get<double>();
    };
    const double rigid = tip(face(size, 0, 0.0)), gives = tip(soft(face(size, 0, 0.0), {kx, 1e5, kz}));
    const double own = force / kz + force * size[0] * size[0] / (kx * size[2] * size[2] / 12);
    MESSAGE("the support adds " << gives - rigid << " mm, theory " << own);
    CHECK(gives - rigid == doctest::Approx(own).epsilon(0.01));
    // A very stiff one is a rigid one.
    CHECK(tip(soft(face(size, 0, 0.0), 1e10)) == doctest::Approx(rigid).epsilon(0.01));
}

TEST_CASE("soft supports share a load by their stiffness, and a heated bar presses less on them") {
    const std::array<double, 3> size{80, 10, 10};
    const double k1 = 2e4, k2 = 6e4, E = 2e5, area = 100.0;
    json s = block(size, {16, 2, 2}, E, 0.0);
    const auto guide = [&](int axis) {
        json f = face(size, axis, 0.0);
        f["dofs"] = json::array({axis});
        return f;
    };
    const auto along = [&](double at, double k) {
        json f = soft(face(size, 0, at), k);
        f["dofs"] = json::array({0});
        return f;
    };
    s["fixtures"] = json::array({along(0.0, k1), along(size[0], k2), guide(1), guide(2)});
    s["loads"] = {{{"type", "force"}, {"faces", face(size, 0, 0.0)}, {"vector", {1000, 0, 0}}}};
    json at = solved(fea_run_static(s))["reactions"]["supports"];
    // The bar is a spring too, between the load and the far support.
    const double stiff2 = 1.0 / (1.0 / k2 + size[0] / (E * area));
    CHECK(at[0]["force_n"][0].get<double>() == doctest::Approx(-1000 * k1 / (k1 + stiff2)).epsilon(1e-3));
    CHECK(at[1]["force_n"][0].get<double>() == doctest::Approx(-1000 * stiff2 / (k1 + stiff2)).epsilon(1e-3));

    s.erase("loads");
    s["temperature"] = {{"uniform_c", 70.0}};
    const json hot = solved(fea_run_static(s));
    at = hot["reactions"]["supports"];
    const double push = 1.2e-5 * 50 * size[0] / (1 / k1 + 1 / k2 + size[0] / (E * area));
    CHECK(at[0]["force_n"][0].get<double>() == doctest::Approx(push).epsilon(1e-3));
    CHECK(at[1]["force_n"][0].get<double>() == doctest::Approx(-push).epsilon(1e-3));
    CHECK(hot["summary"]["max_von_mises_mpa"].get<double>() == doctest::Approx(push / area).epsilon(0.01));
    // Nothing in the result but the nodes of the part.
    CHECK(hot["temperature"].size() == s["points"].size() / 3);
    CHECK(hot["von_mises"].size() == s["points"].size() / 3);
    CHECK(hot["displacement"].size() == s["points"].size());
    CHECK(hot["n_nodes"] == s["points"].size() / 3);
}

TEST_CASE("a column whose foot can tilt buckles sooner, as theory says") {
    const std::array<double, 3> size{10, 10, 200};
    const double E = 2e5, stiff = E * 1e4 / 12, L = size[2];
    json s = block(size, {2, 2, 40}, E);
    s["loads"] = {{{"type", "force"}, {"faces", face(size, 2, L)}, {"vector", {0, 0, -1000}}}};
    const double kz = 3e5, turn = kz * 100 / 12;  // N mm for each radian
    s["fixtures"] = json::array({soft(face(size, 2, 0.0), {1e9, 1e9, kz})});
    const json out = solved(fea_run_buckling(s, 1, 1e4));
    // k L tan(k L) = turn L / (E I)
    double low = 0.0, high = kPi / 2;
    for (int i = 0; i < 100; ++i) {
        const double u = 0.5 * (low + high);
        (u * std::tan(u) < turn * L / stiff ? low : high) = u;
    }
    const double theory = low * low * stiff / (L * L) / 1000, got = out["critical_load_factor"], rigid = kPi * kPi / 4 * stiff / (L * L) / 1000;
    MESSAGE("buckles at " << got << ", theory " << theory << ", with a rigid foot " << rigid);
    CHECK(theory < 0.8 * rigid);
    CHECK(out["mode_shapes"].size() == s["points"].size());
    CHECK(got == doctest::Approx(theory).epsilon(0.01));
}

TEST_CASE("the supports of a shaken block carry its mass times what it feels") {
    const std::array<double, 3> size{40, 40, 20};
    json s = block(size, {3, 3, 2}, 2e8);
    const double m = 7.85e-9 * size[0] * size[1] * size[2], k = 5e4, damping = 0.02, g = 9806.65;
    const double hz = std::sqrt(k / m) / (2 * kPi);
    s["fixtures"] = json::array({soft(face(size, 2, 0.0), k)});
    s["base_motion"] = {{"direction", {0, 0, 1}}, {"damping", damping}, {"sweep_hz", {hz / 2, hz * 2}}, {"accel_g", 1.0}};
    const json out = solved(fea_run_modal(s, 6));
    const json& at = out["shaking"]["sine"]["supports"];
    REQUIRE(at.size() == 1);
    const double theory = m * g * std::sqrt(1 + 1 / (4 * damping * damping)), got = at[0]["max_force_n"];
    MESSAGE("the support takes " << got << " N, theory " << theory);
    CHECK(got == doctest::Approx(theory).epsilon(0.01));
}

TEST_CASE("a support that gives way is refused where it cannot be read") {
    const std::array<double, 3> size{40, 30, 20};
    json s = block(size, {4, 3, 2}, 2e5);
    s["loads"] = {{{"type", "force"}, {"faces", face(size, 2, size[2])}, {"vector", {0, 0, -100}}}};
    const auto refused = [&](const json& fixture, const std::string& why) {
        s["fixtures"] = json::array({fixture});
        for (const json& out : {fea_run_static(s), fea_run_modal(s, 2), fea_run_buckling(s, 1, 1e6)}) {
            CHECK_FALSE(out.value("ok", true));
            CHECK_MESSAGE(out.value("error", "").find(why) != std::string::npos, out.value("error", ""));
        }
    };
    const json foot = face(size, 2, 0.0);
    for (const json& bad : {json(0.0), json(-5.0), json("stiff"), json(nullptr), json({1.0, 2.0}), json({1.0, 0.0, 1.0})})
        refused(soft(foot, bad), "stiffness_n_mm must be above 0");
    json slides = soft(foot, 1e5);
    slides["dofs"] = json::array({2});
    refused(slides, "rigid-body modes free");
    json corners{{"points", json::array({{0, 0, 0}, {40, 0, 0}, {0, 30, 0}})}, {"tol_mm", 0.1}};  // they hold it, but have no area
    refused(soft(corners, 1e5), "it needs a face");
}
