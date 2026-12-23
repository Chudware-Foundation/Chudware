#pragma once

#include "mechanical/composite_input.h"
#include <Eigen/Core>
#include <array>
#include <vector>

namespace chudware::sim::composite {
using mechanical::MechError;
using nlohmann::json;
using Vec = Eigen::Vector3d;
using Tri = std::array<int, 3>;
using Tet = std::array<int, 4>;

// Straight-sided quadratic elements. Each mid node sits halfway along its edge.
constexpr int tet_edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {0, 3}, {1, 3}, {2, 3}};

struct Solid {
    Tet nodes;
    int ply;
    Vec normal;
    std::array<int, 6> mids{};  // in tet_edges order
};

struct Facet {
    Tri nodes;
    int ply;
    Vec normal;
    double area;
    Tri mids{};  // edges 0-1, 1-2, 2-0
};

struct Joint {
    Facet lower;
    Facet upper;
};

struct Mesh {
    std::vector<Vec> points;
    std::vector<int> node_ply;
    std::vector<Solid> solids;
    std::vector<Facet> exterior;
    std::vector<Joint> joints;
};

Vec vector3(const json& a);
int integer(const json& v, int lo, int hi);
Mesh make_mesh(const json& input, const json& plies);
}  // namespace chudware::sim::composite
