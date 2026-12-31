// What a real part carries of the load at which a perfect elastic one buckles. Two things take from it: the metal yields
// before the full load of either limit is reached, and thin curved walls are never perfectly round.
// Theory and tests: SOLVER_VERIFICATION.md, P14, and benchmarks/measured/local_buckling.json.
#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace chudware::sim {

// A point of the part: the strain energy that a buckling shape puts there, and the von Mises stress of the reference load.
struct StrainedPoint {
    double energy = 0.0;
    double stress_mpa = 0.0;
};

// Every integration point of the mesh for one shape, three numbers per node. `displacement` is that of the reference load and
// `held_mpa` its heat (FeaMaterials::held_heat_mpa, may be empty).
std::vector<StrainedPoint> strained_points(const std::vector<double>& points, const std::vector<int>& tets, int nodes_per_elem, double E_mpa,
                                           double nu, const std::vector<double>& displacement, const std::vector<double>& held_mpa,
                                           const double* shape);

// The factor at which a part gives way that buckles elastically at `elastic`, when its metal softens on the way to `yield_mpa`. Under even
// stress this is Johnson's parabola. A peak of stress counts by how much the shape bends the part there.
double buckling_with_yielding(double elastic, double yield_mpa, const std::vector<StrainedPoint>& strained);

// The thin curved wall that a buckling shape dents, and the lowest share of the perfect load that tests of such walls gave.
struct CurvedWall {
    double radius_mm = 0.0;
    double thickness_mm = 0.0;
    double factor = 1.0;
    std::string rule;  // which tests: what presses the wall
    std::array<double, 3> at{};
};

class CurvedWalls {
public:
    // `displacement` is that of the reference load and `held_mpa` its heat (FeaMaterials::held_heat_mpa, may be empty).
    CurvedWalls(const std::vector<double>& points, const std::vector<int>& tets, int nodes_per_elem, double nu,
                const std::vector<double>& displacement, const std::vector<double>& held_mpa, double E_mpa);
    // Of one shape, three numbers per node. Empty when it bends the part as a whole, or dents a flat or a thick wall.
    std::optional<CurvedWall> dented_by(const double* shape) const;
    // The lowest `factor` that any shape could get here, from the walls alone. 1 without a thin curved one.
    double least_factor() const;

private:
    struct Place;  // the wall behind a facet
    struct Facet {
        std::array<int, 3> nodes;
        std::array<double, 3> normal;  // outward, of length 1
    };
    std::optional<Place> wall_at(const Facet& facet) const;  // empty when it is flat or thick
    const std::vector<double>& points_;
    const std::vector<int>& tets_;
    const std::vector<double>& displacement_;
    const std::vector<double>& held_mpa_;
    int nodes_per_elem_;
    double nu_, E_mpa_;
    std::vector<Facet> facets_;
};

}  // namespace chudware::sim
