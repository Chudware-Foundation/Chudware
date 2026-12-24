// The exploded-view planner on small analytic assemblies. Collisions are judged by each
// part's own inside() formula, never by the planner's rays, at many positions of the slider.
#include <doctest/doctest.h>

#include "doc/explode_plan.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>

using namespace chudware::doc;
using Eigen::Vector3d;

namespace {

constexpr double kPi = 3.14159265358979323846;

struct Solid {
    std::vector<float> pos;
    std::vector<uint32_t> idx;
    std::vector<ExplodeGuide> guides;
    std::function<bool(const Vector3d&)> inside = [](const Vector3d&) { return false; };
    Vector3d lo{1e9, 1e9, 1e9}, hi{-1e9, -1e9, -1e9};

    uint32_t vertex(const Vector3d& p) {
        for (int k = 0; k < 3; ++k) pos.push_back(static_cast<float>(p[k]));
        lo = lo.cwiseMin(p);
        hi = hi.cwiseMax(p);
        return static_cast<uint32_t>(pos.size() / 3 - 1);
    }
    void quad(const Vector3d& a, const Vector3d& b, const Vector3d& c, const Vector3d& d) {
        const uint32_t i = vertex(a);
        vertex(b), vertex(c), vertex(d);
        for (uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) idx.push_back(i + k);
    }
    void with(std::function<bool(const Vector3d&)> more) {
        inside = [old = inside, more = std::move(more)](const Vector3d& p) { return old(p) || more(p); };
    }

    Solid& box(const Vector3d& a, const Vector3d& b) {
        const auto at = [&](int x, int y, int z) {
            return Vector3d(x ? b.x() : a.x(), y ? b.y() : a.y(), z ? b.z() : a.z());
        };
        quad(at(0, 0, 0), at(0, 1, 0), at(1, 1, 0), at(1, 0, 0));
        quad(at(0, 0, 1), at(1, 0, 1), at(1, 1, 1), at(0, 1, 1));
        quad(at(0, 0, 0), at(1, 0, 0), at(1, 0, 1), at(0, 0, 1));
        quad(at(0, 1, 0), at(0, 1, 1), at(1, 1, 1), at(1, 1, 0));
        quad(at(0, 0, 0), at(0, 0, 1), at(0, 1, 1), at(0, 1, 0));
        quad(at(1, 0, 0), at(1, 1, 0), at(1, 1, 1), at(1, 0, 1));
        with([a, b](const Vector3d& p) { return (p.array() > a.array()).all() && (p.array() < b.array()).all(); });
        return *this;
    }
    // A square tile (half width w) from z0 to z1 with a round hole through it.
    Solid& tile(double x, double y, double w, double r, double z0, double z1) {
        constexpr int kN = 48;
        for (int i = 0; i < kN; ++i) {
            const auto ring = [&](int k, double z, bool outer) {
                const double t = 2 * kPi * k / kN, c = std::cos(t), s = std::sin(t);
                const double e = outer ? w / std::max(std::abs(c), std::abs(s)) : r;
                return Vector3d(x + e * c, y + e * s, z);
            };
            quad(ring(i, z1, false), ring(i, z1, true), ring(i + 1, z1, true), ring(i + 1, z1, false));
            quad(ring(i, z0, false), ring(i + 1, z0, false), ring(i + 1, z0, true), ring(i, z0, true));
            quad(ring(i, z0, true), ring(i + 1, z0, true), ring(i + 1, z1, true), ring(i, z1, true));
            quad(ring(i, z0, false), ring(i, z1, false), ring(i + 1, z1, false), ring(i + 1, z0, false));
        }
        guides.push_back({{x, y, z0}, {0, 0, 1}, r});
        with([=](const Vector3d& p) {
            const double dx = p.x() - x, dy = p.y() - y;
            return std::max(std::abs(dx), std::abs(dy)) < w && std::hypot(dx, dy) > r && p.z() > z0 && p.z() < z1;
        });
        return *this;
    }
    // Stacked round sections about the axis `d` through `o`: {from, to, outer r, inner r}.
    Solid& turned(const Vector3d& o, const Vector3d& d, const std::vector<std::array<double, 4>>& sections) {
        constexpr int kN = 40;  // not the tile's 48: the facets of pin and hole do not line up
        const Vector3d u = d.unitOrthogonal(), v = d.cross(u);
        for (const auto& [z0, z1, ro, ri] : sections) {
            for (int i = 0; i < kN; ++i) {
                const auto at = [&](int k, double z, double r) -> Vector3d {
                    const double t = 2 * kPi * (k + 0.3) / kN;
                    return o + d * z + (u * std::cos(t) + v * std::sin(t)) * r;
                };
                quad(at(i, z1, ri), at(i, z1, ro), at(i + 1, z1, ro), at(i + 1, z1, ri));
                quad(at(i, z0, ri), at(i + 1, z0, ri), at(i + 1, z0, ro), at(i, z0, ro));
                quad(at(i, z0, ro), at(i + 1, z0, ro), at(i + 1, z1, ro), at(i, z1, ro));
                if (ri > 0) quad(at(i, z0, ri), at(i, z1, ri), at(i + 1, z1, ri), at(i + 1, z0, ri));
            }
            guides.push_back({o, d, ro});
            if (ri > 0) guides.push_back({o, d, ri});
            with([=, z0 = z0, z1 = z1, ro = ro, ri = ri](const Vector3d& p) {
                const double z = (p - o).dot(d), r = (p - o - d * z).norm();
                return z > z0 && z < z1 && r < ro && r >= ri;
            });
        }
        return *this;
    }
};

Solid screw(const Vector3d& seat, const Vector3d& out, double r, double length) {
    Solid s;
    s.turned(seat, out, {{-length, 0.0, r, 0.0}, {0.0, 1.2 * r, 2.0 * r, 0.0}});
    return s;
}

struct Rig {
    std::map<std::string, Solid> solids;
    std::vector<ExplodeInput> inputs;

    void add(const std::string& id, Solid s, const std::string& kind = "") {
        ExplodeInput in;
        in.id = id;
        in.kind = kind;
        in.guides = s.guides;
        in.pieces.push_back({std::make_shared<const std::vector<float>>(s.pos),
                             std::make_shared<const std::vector<uint32_t>>(s.idx)});
        inputs.push_back(std::move(in));
        solids.emplace(id, std::move(s));
    }

    // Points of `a` found inside `b`, deeper than any fit tolerance, at one slider position.
    int overlap(const std::string& a, const std::string& b, const Vector3d& oa, const Vector3d& ob) const {
        const Solid &sa = solids.at(a), &sb = solids.at(b);
        const Vector3d lo = (sa.lo + oa).cwiseMax(sb.lo + ob), hi = (sa.hi + oa).cwiseMin(sb.hi + ob);
        if ((hi - lo).minCoeff() <= 0.1) return 0;
        int count = 0;
        constexpr int kN = 22;
        for (int i = 0; i < kN * kN * kN; ++i) {
            const Vector3d f((i % kN + 0.5) / kN, (i / kN % kN + 0.5) / kN, (i / kN / kN + 0.5) / kN);
            const Vector3d p = lo + f.cwiseProduct(hi - lo);
            bool deep = true;
            for (int k = 0; k < 7 && deep; ++k) {
                Vector3d q = p;
                if (k) q[(k - 1) / 2] += k % 2 ? 0.1 : -0.1;
                deep = sa.inside(q - oa) && sb.inside(q - ob);
            }
            count += deep;
        }
        return count;
    }
    void check_never_meet(const ExplodePlan& plan, const std::string& except = "") const {
        const int steps = plan.stages * 6;
        for (int s = 0; s <= steps; ++s) {
            const double f = static_cast<double>(s) / steps;
            for (auto a = solids.begin(); a != solids.end(); ++a)
                for (auto b = std::next(a); b != solids.end(); ++b) {
                    if (a->first == except || b->first == except) continue;
                    CAPTURE(f);
                    CAPTURE(a->first);
                    CAPTURE(b->first);
                    CHECK(overlap(a->first, b->first, plan.offset(a->first, f), plan.offset(b->first, f)) == 0);
                }
        }
    }
};

const double kHoles[4][2] = {{15, 15}, {85, 15}, {15, 85}, {85, 85}};

// A plate 100 x 100 with four round holes, from tiles.
Solid plate(double r, double z0, double z1) {
    Solid s;
    for (const auto& h : kHoles) s.tile(h[0], h[1], 15, r, z0, z1);
    s.box({30, 0, z0}, {70, 100, z1}).box({0, 30, z0}, {30, 70, z1}).box({70, 30, z0}, {100, 70, z1});
    return s;
}

}  // namespace

TEST_CASE("screws leave together, then the cover carries them off the base") {
    Rig rig;
    rig.add("base", plate(3.0, 0, 30));
    rig.add("cover", plate(3.0, 30, 36));
    for (int i = 0; i < 4; ++i)
        rig.add("screw" + std::to_string(i), screw({kHoles[i][0], kHoles[i][1], 36}, {0, 0, 1}, 3.0, 25), "screw");
    const ExplodePlan plan = plan_explode(rig.inputs);
    CHECK(plan.stages == 2);
    CHECK(plan.stuck.empty());
    CHECK(plan.tight.empty());
    CHECK(plan.parts.count("base") == 0);
    const auto& parents = plan.parents;
    const Vector3d first = plan.offset("screw0", 1.0);
    for (int i = 0; i < 4; ++i) {
        const std::string id = "screw" + std::to_string(i);
        CHECK(plan.parts.at(id).size() == 2);
        CHECK(parents.at(id) == "cover");
        CHECK((plan.offset(id, 1.0) - first).norm() < 1e-9);  // the pattern stays a pattern
    }
    CHECK(parents.at("cover").empty());
    CHECK(plan.offset("cover", 1.0).z() > 1.0);
    // Halfway the screws are out and the cover has not moved yet.
    CHECK(plan.offset("cover", 0.5).norm() < 1e-9);
    CHECK(plan.offset("screw0", 0.5).z() > 25.0);
    rig.check_never_meet(plan);

    // Wider spacing leaves more air, never less than it takes to clear.
    const ExplodePlan wide = plan_explode(rig.inputs, 3.0), tight = plan_explode(rig.inputs, 0.3);
    CHECK(wide.offset("cover", 1.0).z() > plan.offset("cover", 1.0).z() + 1.0);
    CHECK(tight.offset("cover", 1.0).z() < plan.offset("cover", 1.0).z());
    rig.check_never_meet(tight);
}

TEST_CASE("side screws come out sideways before the lid lifts off") {
    Rig rig;
    Solid box;
    box.box({0, 0, 0}, {80, 80, 5}).box({0, 0, 5}, {5, 80, 40}).box({75, 0, 5}, {80, 80, 40})
        .box({5, 0, 5}, {75, 5, 40}).box({5, 75, 5}, {75, 80, 40});
    rig.add("box", std::move(box));
    Solid lid;  // a cap over the outside of the box, held by two screws through its skirt
    lid.box({-3, -3, 40}, {83, 83, 43}).box({-3, -3, 20}, {0, 83, 40}).box({80, -3, 20}, {83, 83, 40});
    rig.add("lid", std::move(lid));
    Solid core;
    core.box({20, 20, 5}, {60, 60, 30});
    rig.add("core", std::move(core));
    rig.add("left", screw({-3, 40, 30}, {-1, 0, 0}, 1.5, 6), "screw");
    rig.add("right", screw({83, 40, 30}, {1, 0, 0}, 1.5, 6), "screw");
    const ExplodePlan plan = plan_explode(rig.inputs);
    CHECK(plan.stuck.empty());
    CHECK(plan.parts.at("left").front().vector.x() < -6.0);
    CHECK(plan.parts.at("right").front().vector.x() > 6.0);
    CHECK(plan.parts.at("left").front().stage == plan.parts.at("right").front().stage);
    CHECK(plan.parts.at("lid").front().stage > plan.parts.at("left").front().stage);
    CHECK(plan.parts.at("lid").front().vector.normalized().z() == doctest::Approx(1.0));
    // The core lifts out of the box, under the lid.
    CHECK(plan.offset("core", 1.0).z() > 35.0);
    CHECK(20.0 + plan.offset("lid", 1.0).z() > 30.0 + plan.offset("core", 1.0).z());
    CHECK(plan.parents.at("left") == "lid");
    // The screws are modelled through solid walls, so only the other parts can judge them.
    Rig solids = rig;
    solids.solids.erase("left");
    solids.solids.erase("right");
    solids.check_never_meet(plan);
    CHECK(rig.overlap("left", "lid", plan.offset("left", 1.0), plan.offset("lid", 1.0)) == 0);
    CHECK(rig.overlap("left", "box", plan.offset("left", 1.0), plan.offset("box", 1.0)) == 0);
}

TEST_CASE("an oblique pin follows its own bore") {
    Rig rig;
    const Vector3d d = Vector3d(1, 0, 2).normalized();
    Solid sleeve;
    sleeve.turned({0, 0, 0}, d, {{0, 40, 12, 4}});
    rig.add("sleeve", std::move(sleeve));
    Solid pin;
    pin.turned({0, 0, 0}, d, {{5, 50, 4, 0}});
    rig.add("pin", std::move(pin));
    const ExplodePlan plan = plan_explode(rig.inputs);
    REQUIRE(plan.parts.count("pin") == 1);
    CHECK(plan.offset("pin", 1.0).normalized().dot(d) == doctest::Approx(1.0));
    CHECK(plan.offset("pin", 1.0).norm() > 35.0);
    rig.check_never_meet(plan);
}

TEST_CASE("a captive part leaves with its holder and never passes through it") {
    Rig rig;
    Solid base;
    base.box({-60, -60, -20}, {60, 60, 0});
    rig.add("base", std::move(base));
    Solid spool, ring;
    spool.turned({0, 0, 0}, {0, 0, 1}, {{0, 5, 20, 0}, {5, 25, 6, 0}, {25, 30, 20, 0}});
    ring.turned({0, 0, 0}, {0, 0, 1}, {{10, 18, 14, 7}});
    rig.add("spool", std::move(spool));
    rig.add("ring", std::move(ring));
    const ExplodePlan plan = plan_explode(rig.inputs);
    CHECK(plan.stuck == std::vector<std::string>{"ring"});
    CHECK(plan.offset("spool", 1.0).z() > 1.0);
    CHECK((plan.offset("ring", 1.0) - plan.offset("spool", 1.0)).norm() < 1e-9);
    rig.check_never_meet(plan);
}

TEST_CASE("a modelled thread comes out along its axis and is reported") {
    Rig rig;
    Solid block, bolt;
    std::vector<std::array<double, 4>> bore, shank;
    for (int i = 0; i < 12; ++i) {  // ridges of the one sit in the grooves of the other
        bore.push_back({2.0 * i, 2.0 * i + 0.8, 20, 5.1});
        bore.push_back({2.0 * i + 0.8, 2.0 * i + 2.0, 20, 5.9});
        shank.push_back({2.0 * i, 2.0 * i + 1.0, 5.0, 0});
        shank.push_back({2.0 * i + 1.0, 2.0 * i + 1.8, 5.8, 0});
        shank.push_back({2.0 * i + 1.8, 2.0 * i + 2.0, 5.0, 0});
    }
    shank.push_back({24, 30, 10, 0});
    block.turned({0, 0, 0}, {0, 0, 1}, bore);
    bolt.turned({0, 0, 0}, {0, 0, 1}, shank);
    rig.add("block", std::move(block));
    rig.add("bolt", std::move(bolt));
    const ExplodePlan plan = plan_explode(rig.inputs);
    CHECK(plan.stuck.empty());
    CHECK(plan.tight == std::vector<std::string>{"bolt"});
    CHECK(plan.offset("bolt", 1.0).z() > 24.0);
    CHECK(rig.overlap("bolt", "block", plan.offset("bolt", 1.0), Vector3d::Zero()) == 0);
}

TEST_CASE("a long stack comes apart in a dozen steps, still without a touch") {
    Rig rig;
    for (int i = 0; i < 20; ++i) {
        const double z = 10.0 * i, w = 40.0 - i;
        Solid s;
        s.box({-w, -w, z}, {w, w, z + 10.0});
        rig.add("p" + std::to_string(i), s);
    }
    const ExplodePlan plan = plan_explode(rig.inputs);
    CHECK(plan.stuck.empty());
    CHECK(plan.parts.size() == 19);
    CHECK(plan.stages <= 12);
    rig.check_never_meet(plan);
}

TEST_CASE("a lone part and an empty assembly have nothing to explode") {
    CHECK(plan_explode({}).parts.empty());
    Rig rig;
    Solid only;
    only.box({0, 0, 0}, {1, 1, 1});
    rig.add("only", std::move(only));
    const ExplodePlan plan = plan_explode(rig.inputs);
    CHECK(plan.parts.empty());
    CHECK(plan.stages == 1);
}
