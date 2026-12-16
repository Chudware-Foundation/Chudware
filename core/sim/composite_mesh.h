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

struct Solid {
    Tet nodes;
    int ply;
    Vec normal;
};

struct Facet {
    Tri nodes;
    int ply;
    Vec normal;
    double area;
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
