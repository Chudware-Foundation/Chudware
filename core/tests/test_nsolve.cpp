// Unit tests for the C++ nsolve core. These mirror the solver-level behaviors the
// Python nsolve relies on (LM convergence, constrained drag staying on the hard
// manifold, DOF / redundant / conflicting diagnostics). The full sketch/mate
// parity lives in the differential corpus harness; this file just proves the
// numeric core builds and behaves under MSVC.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "solver/nsolve.h"
#include "solver/row_space.h"

#include <Eigen/SVD>

#include <algorithm>
#include <cmath>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using chudware::solver::System;

namespace {

// Residual/Jacobian for "x_i - target" (a fix / dimension on a single var).
chudware::solver::ResidualFunc fix_r(double target) {
    return [target](const Eigen::VectorXd& xs) {
        Eigen::VectorXd r(1);
        r(0) = xs(0) - target;
        return r;
    };
}
chudware::solver::JacobianFunc fix_j() {
    return [](const Eigen::VectorXd&) {
        Eigen::MatrixXd j(1, 1);
        j(0, 0) = 1.0;
        return j;
    };
}

}  // namespace

TEST_CASE("empty system solves trivially") {
    System s;
    s.add_vars(3, {1.0, 2.0, 3.0});
    auto res = s.solve();
    CHECK(res.converged);
    CHECK(res.x.size() == 3);
    CHECK(res.x(1) == doctest::Approx(2.0));
}

TEST_CASE("two fixes drive two vars to targets (fully defined, dof 0)") {
    System s;
    auto v = s.add_vars(2, {0.0, 0.0});
    s.add_residual(fix_r(5.0), {v[0]}, fix_j(), "cx");
    s.add_residual(fix_r(-3.0), {v[1]}, fix_j(), "cy");

    auto res = s.solve();
    REQUIRE(res.converged);
    CHECK(res.x(0) == doctest::Approx(5.0));
    CHECK(res.x(1) == doctest::Approx(-3.0));

    auto a = s.analyze(res.x);
    CHECK(a.dof == 0);
    CHECK(a.well_posed);
    CHECK(a.conflicting_tags.empty());
    CHECK(a.redundant_tags.empty());
}

TEST_CASE("nonlinear: point on unit circle plus an x-pin solves") {
    // var0=x, var1=y. Constraints: x^2 + y^2 = 1, and x = 0.6 -> y = +-0.8.
    System s;
    auto v = s.add_vars(2, {0.5, 0.5});  // initial guess in the +y branch
    s.add_residual(
        [](const Eigen::VectorXd& xs) {
            Eigen::VectorXd r(1);
            r(0) = xs(0) * xs(0) + xs(1) * xs(1) - 1.0;
            return r;
        },
        {v[0], v[1]},
        [](const Eigen::VectorXd& xs) {
            Eigen::MatrixXd j(1, 2);
            j(0, 0) = 2.0 * xs(0);
            j(0, 1) = 2.0 * xs(1);
            return j;
        },
        "circle");
    s.add_residual(fix_r(0.6), {v[0]}, fix_j(), "xpin");

    auto res = s.solve();
    REQUIRE(res.converged);
    CHECK(res.x(0) == doctest::Approx(0.6));
    CHECK(std::abs(res.x(1)) == doctest::Approx(0.8));
    CHECK(res.x(1) > 0.0);  // started in +y branch, should stay there
}

TEST_CASE("redundant vs conflicting diagnostics") {
    SUBCASE("duplicate consistent dim -> redundant, still well posed") {
        System s;
        auto v = s.add_vars(1, {0.0});
        s.add_residual(fix_r(10.0), {v[0]}, fix_j(), "d1");
        s.add_residual(fix_r(10.0), {v[0]}, fix_j(), "d2");  // same value
        auto res = s.solve();
        REQUIRE(res.converged);
        auto a = s.analyze(res.x);
        CHECK(a.well_posed);
        CHECK(a.conflicting_tags.empty());
        // chronological attribution blames the later duplicate
        REQUIRE(a.redundant_tags.size() == 1);
        CHECK(a.redundant_tags[0] == "d2");
    }
    SUBCASE("contradictory dim -> conflicting, not well posed") {
        System s;
        auto v = s.add_vars(1, {0.0});
        s.add_residual(fix_r(10.0), {v[0]}, fix_j(), "d1");
        s.add_residual(fix_r(12.0), {v[0]}, fix_j(), "d2");  // contradiction
        auto res = s.solve();
        auto a = s.analyze(res.x);
        CHECK_FALSE(a.well_posed);
        REQUIRE(a.conflicting_tags.size() == 1);
        CHECK(a.conflicting_tags[0] == "d2");
    }
}

TEST_CASE("under-defined system reports dof") {
    System s;
    auto v = s.add_vars(2, {0.0, 0.0});
    s.add_residual(fix_r(4.0), {v[0]}, fix_j(), "xpin");  // only x pinned
    auto res = s.solve();
    REQUIRE(res.converged);
    auto a = s.analyze(res.x);
    CHECK(a.dof == 1);  // y is free
}

TEST_CASE("large under-defined solve preserves free coordinates and minimum-norm motion") {
    constexpr int pairs = 64;
    constexpr int variables = pairs * 3;
    std::vector<double> initial(variables, 0.0);
    for (int i = pairs * 2; i < variables; ++i) initial[i] = 3.0 + i * 0.25;
    System s;
    auto ids = s.add_vars(variables, initial);
    for (int i = 0; i < pairs; ++i) {
        const double target = (i % 2 ? -1.0 : 1.0) * (i + 1) / 100.0;
        s.add_residual(
            [target](const Eigen::VectorXd& xs) {
                Eigen::VectorXd r(1);
                r(0) = xs(0) + xs(1) - target;
                return r;
            },
            {ids[2 * i], ids[2 * i + 1]},
            [](const Eigen::VectorXd&) {
                return Eigen::MatrixXd::Ones(1, 2).eval();
            }, "coupled_pair");
    }
    const auto result = s.solve();
    INFO("iterations=" << result.iterations << " residual=" << result.max_residual
         << " first coordinates=" << result.x.head(6).transpose());
    REQUIRE(result.converged);
    for (int i = 0; i < pairs; ++i) {
        const double expected = (i % 2 ? -1.0 : 1.0) * (i + 1) / 200.0;
        CHECK(std::abs(result.x(2 * i) - expected) < 1e-8);
        CHECK(std::abs(result.x(2 * i + 1) - expected) < 1e-8);
    }
    for (int i = pairs * 2; i < variables; ++i)
        CHECK(result.x(i) == doctest::Approx(initial[i]).epsilon(1e-12));

    // Nor must solving the pairs one at a time.
    s.set_split_groups(true);
    const auto split_result = s.solve();
    REQUIRE(split_result.converged);
    CHECK((split_result.x - result.x).cwiseAbs().maxCoeff() < 1e-12);

    // Grouping the same equations into one residual must not change the motion.
    System grouped;
    const auto grouped_ids = grouped.add_vars(variables, initial);
    grouped.add_residual(
        [pairs](const Eigen::VectorXd& xs) {
            Eigen::VectorXd r(pairs);
            for (int i = 0; i < pairs; ++i) {
                const double target = (i % 2 ? -1.0 : 1.0) * (i + 1) / 100.0;
                r(i) = xs(2 * i) + xs(2 * i + 1) - target;
            }
            return r;
        }, grouped_ids,
        [pairs, variables](const Eigen::VectorXd&) {
            Eigen::MatrixXd j = Eigen::MatrixXd::Zero(pairs, variables);
            for (int i = 0; i < pairs; ++i) {
                j(i, 2 * i) = 1.0;
                j(i, 2 * i + 1) = 1.0;
            }
            return j;
        }, "grouped_pairs");
    const auto grouped_result = grouped.solve();
    REQUIRE(grouped_result.converged);
    CHECK((grouped_result.x - result.x).cwiseAbs().maxCoeff() < 1e-8);
}

TEST_CASE("large sparse solve retains weak coordinates in mixed-scale constraints") {
    int variables = 128;
    SUBCASE("fully constrained") {}
    SUBCASE("with an unrelated free coordinate") { variables = 129; }
    System s;
    std::vector<double> initial(variables, 0.0);
    if (variables > 128) initial[128] = 17.0;
    const auto ids = s.add_vars(variables, initial);
    for (int i = 0; i < 64; ++i) {
        s.add_residual(
            [](const Eigen::VectorXd& xs) {
                Eigen::VectorXd r(2);
                r << xs(0) + 3000.0 * xs(1), xs(1) - 0.1;
                return r;
            }, {ids[2 * i], ids[2 * i + 1]},
            [](const Eigen::VectorXd&) {
                Eigen::MatrixXd j(2, 2);
                j << 1.0, 3000.0, 0.0, 1.0;
                return j;
            }, "offset_rotation");
    }
    const auto result = s.solve();
    INFO("iterations=" << result.iterations << " residual=" << result.max_residual);
    REQUIRE(result.converged);
    for (int i = 0; i < 64; ++i) {
        CHECK(std::abs(result.x(2 * i) + 300.0) < 1e-6);
        CHECK(std::abs(result.x(2 * i + 1) - 0.1) < 1e-10);
    }
    if (variables > 128) CHECK(result.x(128) == 17.0);
}

// A closed outline, each link joined to the next one. The factor of its matrix is almost as
// sparse as the matrix when the rows are ordered well and nearly full when they are not, which
// at this size is the difference between milliseconds and many seconds.
TEST_CASE("a long closed chain solves within the time of a sparse factorization") {
    constexpr int links = 1200;
    System s;
    std::vector<double> initial;
    for (int i = 0; i < links; ++i)
        for (const int end : {i, i + 1}) {
            const double a = 2.0 * M_PI * end / links;
            initial.push_back(100.0 * std::cos(a) + 0.01 * (end == i));
            initial.push_back(100.0 * std::sin(a));
        }
    const auto ids = s.add_vars(4 * links, initial);
    for (int i = 0; i < links; ++i) {
        const int end = 4 * i + 2, next = 4 * ((i + 1) % links);
        s.add_residual([](const Eigen::VectorXd& x) { return Eigen::VectorXd(x.head(2) - x.tail(2)); },
                       {ids[end], ids[end + 1], ids[next], ids[next + 1]},
                       [](const Eigen::VectorXd&) {
                           Eigen::MatrixXd j(2, 4);
                           j << 1, 0, -1, 0, 0, 1, 0, -1;
                           return j;
                       }, "joint");
    }
    const auto result = s.solve(std::nullopt, 1e-10, 50, 5000.0);
    CHECK(result.converged);
    CHECK_FALSE(result.budget_exceeded);
    // Each joint closes halfway from both sides.
    CHECK(std::abs(result.x(4) - (initial[4] - 0.005)) < 1e-6);
}

TEST_CASE("high initial damping does not stop a progressing solve") {
    System s;
    const auto ids = s.add_vars(1);
    s.add_residual([](const Eigen::VectorXd& x) {
        return Eigen::VectorXd::Constant(1, 1e4 * x(0) - 1e-4).eval();
    }, ids, [](const Eigen::VectorXd&) {
        return Eigen::MatrixXd::Constant(1, 1, 1e4).eval();
    }, "scaled_coordinate");
    const auto result = s.solve();
    INFO("iterations=" << result.iterations << " residual=" << result.max_residual);
    REQUIRE(result.converged);
    CHECK(std::abs(result.x(0) - 1e-8) < 1e-14);
}

TEST_CASE("rank-only DOF counts independent hard constraints") {
    System s;
    CHECK(s.degrees_of_freedom(s.init_vector()) == 0);
    auto v = s.add_vars(2, {4.0, 3.0});
    CHECK(s.degrees_of_freedom(s.init_vector()) == 2);
    CHECK(s.degrees_of_freedom(s.init_vector()) == s.analyze(s.init_vector()).dof);

    s.add_residual(fix_r(4.0), {v[0]}, fix_j(), "xpin");
    CHECK(s.degrees_of_freedom(s.init_vector()) == 1);
    CHECK(s.degrees_of_freedom(s.init_vector()) == s.analyze(s.init_vector()).dof);

    SUBCASE("a consistent dependent row removes no freedom") {
        s.add_residual(fix_r(4.0), {v[0]}, fix_j(), "duplicate");
    }
    SUBCASE("a conflicting dependent row removes no freedom") {
        s.add_residual(fix_r(5.0), {v[0]}, fix_j(), "conflict");
    }
    CHECK(s.degrees_of_freedom(s.init_vector()) == 1);
    CHECK(s.degrees_of_freedom(s.init_vector()) == s.analyze(s.init_vector()).dof);

    s.add_residual(fix_r(3.0), {v[1]}, fix_j(), "ypin");
    CHECK(s.degrees_of_freedom(s.init_vector()) == 0);
    CHECK(s.degrees_of_freedom(s.init_vector()) == s.analyze(s.init_vector()).dof);
}

TEST_CASE("rank-only DOF excludes soft targets before and after hard constraints") {
    System s;
    auto v = s.add_vars(2, {0.0, 0.0});
    s.soft_target(v[0], 7.0);
    s.soft_target(v[1], 5.0);
    CHECK(s.degrees_of_freedom(s.init_vector()) == 2);
    CHECK(s.degrees_of_freedom(s.init_vector()) == s.analyze(s.init_vector()).dof);

    s.add_residual(fix_r(0.0), {v[1]}, fix_j(), "horizontal");
    CHECK(s.degrees_of_freedom(s.init_vector()) == 1);
    CHECK(s.degrees_of_freedom(s.init_vector()) == s.analyze(s.init_vector()).dof);

    s.clear_soft_targets();
    CHECK(s.degrees_of_freedom(s.init_vector()) == 1);
    CHECK(s.degrees_of_freedom(s.init_vector()) == s.analyze(s.init_vector()).dof);
}

TEST_CASE("rank-only DOF follows configuration-dependent constraint rank") {
    System s;
    auto v = s.add_vars(2, {1.0, 0.0});
    s.add_residual(
        [](const Eigen::VectorXd& xs) {
            Eigen::VectorXd r(1);
            r(0) = xs.squaredNorm() - 1.0;
            return r;
        },
        v,
        [](const Eigen::VectorXd& xs) {
            Eigen::MatrixXd j(1, 2);
            j.row(0) = 2.0 * xs.transpose();
            return j;
        },
        "circle");
    s.add_residual(fix_r(1.0), {v[0]}, fix_j(), "xpin");

    // At the tangent point the circle and x-pin have dependent gradients.
    Eigen::VectorXd x = s.init_vector();
    CHECK(s.degrees_of_freedom(x) == 1);
    CHECK(s.degrees_of_freedom(x) == s.analyze(x).dof);

    // Away from tangency their gradients are independent, even off the solution.
    x(1) = 1.0;
    CHECK(s.degrees_of_freedom(x) == 0);
    CHECK(s.degrees_of_freedom(x) == s.analyze(x).dof);
}

TEST_CASE("rank-only DOF preserves absolute and relative rank thresholds") {
    double scale = 0.1;
    SUBCASE("absolute tolerance below unit pivot") { scale = 0.1; }
    SUBCASE("relative tolerance above unit pivot") { scale = 10.0; }
    const double tol = 1e-5;
    const double threshold = tol * (scale > 1.0 ? scale : 1.0);
    Eigen::MatrixXd j = Eigen::MatrixXd::Zero(3, 3);
    j.diagonal() << scale, threshold, 2.0 * threshold;
    System s;
    auto v = s.add_vars(3);
    s.add_residual(
        [j](const Eigen::VectorXd& xs) -> Eigen::VectorXd { return j * xs; },
        v, [j](const Eigen::VectorXd&) { return j; }, "scaled_pins");

    // A pivot equal to the threshold is excluded, not rounded up to full rank.
    CHECK(s.degrees_of_freedom(s.init_vector(), tol) == 1);
    CHECK(s.degrees_of_freedom(s.init_vector(), tol) == s.analyze(s.init_vector(), tol).dof);
    CHECK(s.degrees_of_freedom(s.init_vector()) == 0);
}

TEST_CASE("rank-only DOF rejects wrong-sized configurations") {
    System s;
    CHECK_THROWS_AS(s.degrees_of_freedom(Eigen::VectorXd::Zero(1)), std::invalid_argument);
    auto v = s.add_vars(2);
    CHECK_THROWS_AS(s.degrees_of_freedom(Eigen::VectorXd::Zero(1)), std::invalid_argument);
    CHECK_THROWS_AS(s.degrees_of_freedom(Eigen::VectorXd::Zero(3)), std::invalid_argument);
    s.add_residual(fix_r(0.0), {v[1]}, fix_j(), "ypin");
    CHECK_THROWS_AS(s.degrees_of_freedom(Eigen::VectorXd::Zero(1)), std::invalid_argument);
    CHECK_THROWS_AS(s.degrees_of_freedom(Eigen::VectorXd::Zero(3)), std::invalid_argument);
}

TEST_CASE("constrained drag keeps the hard constraint, follows the cursor") {
    // var0=x, var1=y, hard constraint y = 0 (horizontal). Drag toward (7, 5):
    // x should follow to ~7, y must stay pinned at 0 (the soft pull never wins).
    System s;
    auto v = s.add_vars(2, {1.0, 0.0});
    s.add_residual(fix_r(0.0), {v[1]}, fix_j(), "horiz");  // hard: y == 0
    s.soft_target(v[0], 7.0, 0.01);
    s.soft_target(v[1], 5.0, 0.01);

    auto res = s.solve(std::nullopt, 1e-10, 50, /*time_budget_ms=*/50.0);
    CHECK(res.x(0) == doctest::Approx(7.0).epsilon(0.02));  // followed cursor in x
    CHECK(std::abs(res.x(1)) < 1e-6);                       // hard constraint held
}

TEST_CASE("conflicting row dependency identifies only its independent partners") {
    System s;
    auto vars = s.add_vars(2, {0.0, 0.0});
    s.add_residual(fix_r(10.0), {vars[0]}, fix_j(), "x1");
    s.add_residual(fix_r(3.0), {vars[1]}, fix_j(), "y");
    s.add_residual(fix_r(20.0), {vars[0]}, fix_j(), "x2");
    const auto solved = s.solve();
    const auto analysis = s.analyze(solved.x);
    REQUIRE_FALSE(analysis.conflicting_tags.empty());
    const auto it = std::find_if(analysis.dependency_partners.begin(),
        analysis.dependency_partners.end(),
        [](const auto& entry) { return entry.first == "x2"; });
    REQUIRE(it != analysis.dependency_partners.end());
    REQUIRE(it->second.size() == 1);
    CHECK(it->second[0] == "x1");
}

// A 280-segment outline with collapsed segments, as agents draw gear profiles: every joint
// closes x and y, and a collapsed segment repeats the joint before it.
TEST_CASE("a long outline names exactly its repeated joints") {
    System s;
    const int n = 280;
    std::vector<std::vector<int>> start, end;
    for (int i = 0; i < n; ++i) {
        start.push_back(s.add_vars(2, {double(i), double(i % 3)}));
        end.push_back(s.add_vars(2, {double(i + 1), double((i + 1) % 3)}));
    }
    auto join = [&](const std::vector<int>& a, const std::vector<int>& b, const std::string& tag) {
        s.add_residual([](const Eigen::VectorXd& v) {
            return Eigen::VectorXd(Eigen::Vector2d(v(0) - v(2), v(1) - v(3)));
        }, {a[0], a[1], b[0], b[1]}, [](const Eigen::VectorXd&) {
            Eigen::MatrixXd j = Eigen::MatrixXd::Zero(2, 4);
            j(0, 0) = j(1, 1) = 1.0;
            j(0, 2) = j(1, 3) = -1.0;
            return j;
        }, tag);
    };
    std::vector<std::string> repeated;
    for (int i = 0; i + 1 < n; ++i) {
        join(end[i], start[i + 1], "joint" + std::to_string(i));
        if (i % 7 == 0) {
            repeated.push_back("again" + std::to_string(i));
            join(start[i + 1], end[i], repeated.back());
        }
    }
    const auto a = s.analyze(s.init_vector());
    CHECK(a.rank == 2 * (n - 1));
    CHECK(a.dof == 4 * n - 2 * (n - 1));
    CHECK(a.conflicting_tags.empty());
    REQUIRE(a.dependency_partners.size() == repeated.size());
    for (size_t i = 0; i < repeated.size(); ++i) {
        CHECK(a.dependency_partners[i].first == repeated[i]);
        CHECK(a.dependency_partners[i].second ==
              std::vector<std::string>{"joint" + repeated[i].substr(5)});
    }
}

// The drag path and the exact path pick different rows to blame, but both must tell a relation
// the rest fully replaces from one that still holds something on its own.
TEST_CASE("a half-repeated relation is partial, and a relation that says nothing is redundant") {
    for (bool interactive : {false, true}) {
        CAPTURE(interactive);
        System s;
        const auto v = s.add_vars(3, {1.0, 2.0, 3.0});
        s.add_residual(fix_r(1.0), {v[0]}, fix_j(), "x");
        s.add_residual([](const Eigen::VectorXd& p) {
            return Eigen::VectorXd(Eigen::Vector2d(p(0) - 1.0, p(1) - 2.0));
        }, {v[0], v[1]}, [](const Eigen::VectorXd&) {
            return Eigen::MatrixXd(Eigen::Matrix2d::Identity());
        }, "point");
        s.set_interactive(interactive);
        const auto a = s.analyze(s.init_vector());
        CHECK(a.rank == 2);
        CHECK((a.redundant_tags.size() + a.partial_tags.size()) == 1);
        if (!a.partial_tags.empty())
            CHECK(a.partial_tags[0] == std::pair<std::string, int>("point", 1));
        else
            CHECK(a.redundant_tags[0] == "x");

        System nothing;
        const auto w = nothing.add_vars(1, {0.0});
        nothing.add_residual([](const Eigen::VectorXd&) { return Eigen::VectorXd(Eigen::VectorXd::Zero(1)); },
                             {w[0]}, [](const Eigen::VectorXd&) {
                                 return Eigen::MatrixXd(Eigen::MatrixXd::Zero(1, 1));
                             }, "empty");
        nothing.set_interactive(interactive);
        CHECK(nothing.analyze(nothing.init_vector()).redundant_tags == std::vector<std::string>{"empty"});
    }
}

// Four independent copies of one 4x4 block. BDCSVD gives 3.17, 3.17, 3.17 and 3.01 for the largest
// value, which is there four times, and is off as much for the others.
TEST_CASE("the singular value decomposition of equal blocks is right") {
    const Eigen::Matrix4d block{{1, 0, 0, 0}, {0, 0, 2, -1}, {2, 0, 0, 2}, {0, 0, 2, 0}};
    Eigen::MatrixXd M = Eigen::MatrixXd::Zero(16, 16);
    for (int i = 0; i < 16; i += 4) M.block<4, 4>(i, i) = block;
    const Eigen::VectorXd each = Eigen::JacobiSVD<Eigen::Matrix4d>(block).singularValues();
    for (const unsigned options : {unsigned(Eigen::ComputeThinU | Eigen::ComputeThinV),
                                   unsigned(Eigen::ComputeFullV)}) {
        const auto svd = chudware::solver::checked_svd(M, options);
        for (int i = 0; i < 16; ++i) CHECK(std::abs(svd.S(i) - each(i / 4)) < 1e-12);
        CHECK((svd.V.transpose() * svd.V - Eigen::MatrixXd::Identity(16, 16)).norm() < 1e-12);
        const Eigen::MatrixXd image = M * svd.V;
        for (int i = 0; i < 16; ++i) CHECK(std::abs(image.col(i).norm() - svd.S(i)) < 1e-12);
        if (svd.U.size()) CHECK((image - svd.U * svd.S.asDiagonal()).norm() < 1e-12);
    }
}

// The same small part joined again and again to one other part: every copy adds two independent
// rows and a zero one. BDCSVD counts up to three too many, or one too few, among these.
TEST_CASE("singular values above a limit are counted right for many equal parts") {
    const Eigen::Matrix3d part{{1, 0, -1}, {0, 1, 1}, {0, 0, 0}};
    for (int copies = 40; copies <= 50; ++copies) {
        Eigen::MatrixXd M = Eigen::MatrixXd::Zero(3 * copies, 3 * copies + 3);
        for (int i = 0; i < copies; ++i) {
            M.block<3, 3>(3 * i, 0) = -part;
            M.block<3, 3>(3 * i, 3 * i + 3) = part;
        }
        CAPTURE(copies);
        CHECK(chudware::solver::singular_values_above(M, 1e-9) == 2 * copies);
        CHECK(chudware::solver::singular_values_above(M.transpose(), 1e-9) == 2 * copies);
    }
    // A value on the limit, and one on either side of it.
    Eigen::MatrixXd D = Eigen::MatrixXd::Identity(130, 130);
    D(7, 7) = 1e-9;
    D(60, 60) = 1.01e-9;
    D(90, 90) = 0.99e-9;
    CHECK(chudware::solver::singular_values_above(D, 1e-9) == 128);
    CHECK(chudware::solver::singular_values_above(Eigen::MatrixXd::Zero(200, 150), 1e-9) == 0);
}

// Large sparse systems get their rank, dependent rows and free variables from RowSpace. It
// must say what the singular values say, or nothing.
TEST_CASE("sparse row analysis agrees with singular values") {
    std::mt19937 gen(3);
    std::uniform_real_distribution<double> value(-1.0, 1.0);
    const auto below = [&](int n) { return static_cast<int>(gen() % static_cast<unsigned>(n)); };
    int answered = 0;
    for (int trial = 0; trial < 60; ++trial) {
        const int n = 130 + below(60);
        std::vector<Eigen::VectorXd> rows;
        std::vector<int> dependent;
        const int wanted = n / 2 + below(n);
        while (static_cast<int>(rows.size()) < wanted) {
            Eigen::VectorXd row = Eigen::VectorXd::Zero(n);
            if (!rows.empty() && below(4) == 0) {  // follows from rows before it
                for (int k = 0; k < 1 + below(3); ++k) row += value(gen) * rows[below(rows.size())];
                if (trial % 3 == 1) row(below(n)) += 1e-9 * value(gen);
                if (trial % 3 == 2 && below(20) == 0) row(below(n)) += 1e-6 * value(gen);
            } else {
                const int first = below(n);
                for (int k = 0; k < 2 + below(3); ++k) row((first + below(6)) % n) = value(gen);
            }
            rows.push_back(row);
        }
        Eigen::MatrixXd J(wanted, n);
        for (int k = 0; k < wanted; ++k) J.row(k) = rows[k].transpose();
        const auto space = chudware::solver::RowSpace::of(J, 1e-7);
        if (!space) continue;
        ++answered;
        Eigen::JacobiSVD<Eigen::MatrixXd> svd(J, Eigen::ComputeFullV);
        const int rank = static_cast<int>((svd.singularValues().array() > 1e-7).count());
        REQUIRE(space->rank() == rank);
        REQUIRE(space->rank() + static_cast<int>(space->dependent().size()) == wanted);
        const Eigen::VectorXd freedom = space->freedom();
        for (int i = 0; i < n; ++i)
            CHECK(freedom(i) == doctest::Approx(svd.matrixV().row(i).tail(n - rank).norm())
                                    .epsilon(1e-5).scale(1.0));
        // A dependent row is made of independent rows that come before it.
        for (const int r : space->dependent()) {
            const auto parts = space->combination(J.row(r).transpose());
            if (!parts) continue;  // 1e-9 off
            Eigen::VectorXd sum = Eigen::VectorXd::Zero(n);
            for (int k = 0; k < rank; ++k) {
                sum += (*parts)(k) * J.row(space->independent()[k]).transpose();
                if (space->independent()[k] > r) CHECK(std::abs((*parts)(k)) < 1e-6);
            }
            CHECK((sum - J.row(r).transpose()).norm() < 1e-9);
        }
    }
    CHECK(answered >= 10);  // the rest have rows too near the tolerance to tell
}

TEST_CASE("the freedom of variables in separate shapes is that of each shape alone") {
    // 40 shapes of 1 to 9 variables, their columns shuffled together: some held in full, some in
    // part and some not at all.
    std::mt19937 gen(11);
    std::uniform_real_distribution<double> value(0.3, 1.0);
    std::vector<int> wide, high;
    int n = 0, m = 0;
    for (int s = 0; s < 40; ++s) {
        wide.push_back(1 + s % 9);
        high.push_back(s % 4 == 0 ? wide[s] : static_cast<int>(gen() % (wide[s] + 1)));
        n += wide[s];
        m += high[s];
    }
    std::vector<int> column(n);
    std::iota(column.begin(), column.end(), 0);
    std::shuffle(column.begin(), column.end(), gen);
    Eigen::MatrixXd J = Eigen::MatrixXd::Zero(m, n);
    int row = 0, from = 0;
    for (int s = 0; s < 40; ++s) {
        for (int k = 0; k < high[s]; ++k, ++row)
            for (int c = 0; c < wide[s]; ++c)
                J(row, column[from + c]) = (c == k ? 3.0 : 0.0) + (gen() % 2 ? value(gen) : -value(gen));
        from += wide[s];
    }
    const auto space = chudware::solver::RowSpace::of(J, 1e-7);
    REQUIRE(space.has_value());
    REQUIRE(space->rank() == m);
    const Eigen::VectorXd freedom = space->freedom();
    const Eigen::JacobiSVD<Eigen::MatrixXd> svd(J, Eigen::ComputeFullV);
    for (int i = 0; i < n; ++i) {
        CAPTURE(i);
        CHECK(std::abs(freedom(i) - svd.matrixV().row(i).tail(n - m).norm()) < 1e-10);
    }
}

TEST_CASE("the freedom of variables in a long chain") {
    // Every variable is held to the one before it, up to one row that is left out; the first is
    // fixed. So the variables before the gap are held, and the rest can only move together.
    const int n = 300, gap = 200;
    Eigen::MatrixXd J = Eigen::MatrixXd::Zero(n - 1, n);
    J(0, 0) = 1.0;
    for (int c = 1, row = 1; c < n; ++c) {
        if (c == gap) continue;
        J(row, c) = 1.0;
        J(row, c - 1) = -1.0;
        ++row;
    }
    const auto space = chudware::solver::RowSpace::of(J, 1e-7);
    REQUIRE(space.has_value());
    REQUIRE(space->rank() == n - 1);
    const Eigen::VectorXd freedom = space->freedom();
    for (int c = 0; c < n; ++c) {
        CAPTURE(c);
        CHECK(std::abs(freedom(c) - (c < gap ? 0.0 : std::sqrt(1.0 / (n - gap)))) < 1e-10);
    }
}

// A closed outline of 80 lines: joined ends, with every line's first point fixed.
TEST_CASE("a large outline is analyzed and dragged") {
    const int lines = 80;
    const double turn = 2 * std::acos(-1.0) / lines;
    const auto build = [&](chudware::solver::System& sys, bool fix) {
        std::vector<double> at;
        for (int i = 0; i < lines; ++i)
            for (const int k : {i, i + 1}) {
                at.push_back(50 * std::cos(turn * k));
                at.push_back(50 * std::sin(turn * k));
            }
        sys.add_vars(4 * lines, at);
        const Eigen::MatrixXd same = (Eigen::MatrixXd(2, 4) << 1, 0, -1, 0, 0, 1, 0, -1).finished();
        const auto join = [&](int i, const std::string& tag) {
            const int a = 4 * i + 2, b = 4 * ((i + 1) % lines);
            sys.add_residual([same](const Eigen::VectorXd& x) -> Eigen::VectorXd { return same * x; },
                             {a, a + 1, b, b + 1},
                             [same](const Eigen::VectorXd&) { return same; }, tag);
        };
        for (int i = 0; i < lines; ++i) join(i, "join" + std::to_string(i));
        if (fix)
            for (int i = 0; i < 4 * lines; ++i)
                sys.add_residual([v = at[i]](const Eigen::VectorXd& x) -> Eigen::VectorXd {
                                     return x.array() - v; }, {i},
                                 [](const Eigen::VectorXd&) -> Eigen::MatrixXd {
                                     return Eigen::MatrixXd::Ones(1, 1); }, "fix" + std::to_string(i));
        join(7, "again");
        return at;
    };
    for (const bool interactive : {false, true}) {
        chudware::solver::System loose;
        loose.set_interactive(interactive);
        auto at = build(loose, false);
        const auto free = loose.analyze(loose.solve().x);
        CHECK(free.dof == 2 * lines);
        CHECK(free.redundant_tags == std::vector<std::string>{"again"});
        CHECK(free.conflicting_tags.empty());
        loose.soft_target(4 * 20 + 2, at[4 * 20 + 2] + 3.0);
        loose.soft_target(4 * 20 + 3, at[4 * 20 + 3] - 2.0);
        const auto moved = loose.solve(std::nullopt, 1e-10, 40);
        CHECK(moved.converged);
        for (int i = 0; i < 4 * lines; ++i) {
            const bool x = i == 4 * 20 + 2 || i == 4 * 21, y = i == 4 * 20 + 3 || i == 4 * 21 + 1;
            CHECK(moved.x(i) == doctest::Approx(at[i] + (x ? 3.0 : y ? -2.0 : 0.0)).epsilon(1e-7));
        }

        chudware::solver::System pinned;
        pinned.set_interactive(interactive);
        at = build(pinned, true);
        const auto full = pinned.analyze(pinned.solve().x);
        CHECK(full.dof == 0);
        CHECK(full.redundant_tags.size() == 2 * lines + 1);  // every joint repeats two fixes
        CHECK(full.redundant_tags.front() == "fix4");
        pinned.soft_target(5, at[5] + 1.0);
        CHECK(pinned.solve(std::nullopt, 1e-10, 40).x(5) == doctest::Approx(at[5]).epsilon(1e-9));
    }
}
