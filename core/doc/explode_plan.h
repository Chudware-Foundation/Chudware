// Exploded-view planner: takes an assembly apart the way it could really come apart.
//
// Parts leave one after another along straight lines (their shared bores, their contact
// faces, the world axes), each slide checked against the triangles of every other part, so
// no part passes through another at any point of the slider. Parts already off ride along
// with what they were fitted to (a cover carries its screws), and loose parts standing in
// the way are pushed ahead at a distance. A part with no straight way out stays where it is.
//
// Mesh-only (no OCCT), so it is testable on its own; assembly.cpp supplies the geometry.
#pragma once

#include <Eigen/Dense>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace chudware::doc {

// One leg of a component's way out. Stage k of n runs over the factors [k/n, (k+1)/n].
struct ExplodeLeg {
    int stage = 0;
    Eigen::Vector3d vector{0, 0, 0};  // world mm
};

struct ExplodePlan {
    int stages = 1;
    std::map<std::string, std::vector<ExplodeLeg>> parts;  // moving components only
    std::vector<std::string> stuck;  // stayed put: no straight way out was found
    std::vector<std::string> tight;  // only came out past a thread, a snap lip or the like
    // The component each one was fitted to. "" when it left a part that stays put.
    std::map<std::string, std::string> parents;

    Eigen::Vector3d offset(const std::string& id, double factor) const;
    std::map<std::string, Eigen::Vector3d> offsets(double factor) const;
};

// Parents read off the motion: the component whose whole motion each one shares before adding
// its own.
std::map<std::string, std::string> explode_parents(
    const std::map<std::string, std::vector<ExplodeLeg>>& parts);

// A mesh in its own frame, and where it sits in the world.
struct ExplodePiece {
    std::shared_ptr<const std::vector<float>> pos;     // 3 per vertex
    std::shared_ptr<const std::vector<uint32_t>> idx;  // 3 per triangle, outward winding
    Eigen::Matrix3d linear = Eigen::Matrix3d::Identity();
    Eigen::Vector3d origin{0, 0, 0};
};

// A direction the part's own faces suggest, in world space.
struct ExplodeGuide {
    Eigen::Vector3d point{0, 0, 0}, direction{0, 0, 1};
    double radius = 0.0;  // > 0: a round face's axis; 0: a flat face's outward normal
};

struct ExplodeInput {
    std::string id;
    std::string kind;  // equal for copies of one part, which leave together
    std::vector<ExplodePiece> pieces;
    std::vector<ExplodeGuide> guides;
    bool fixed = false;
};

using ExplodeParallel = std::function<void(int, const std::function<void(int)>&)>;

// `spacing` scales the free gaps left between parts, not the distances needed to clear them.
ExplodePlan plan_explode(const std::vector<ExplodeInput>& inputs, double spacing = 1.0,
                         const ExplodeParallel& parallel = {});

}  // namespace chudware::doc
