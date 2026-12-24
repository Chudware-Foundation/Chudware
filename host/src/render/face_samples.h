#pragma once
// Points on one tessellated face, with the outward normal at each point. Boundary-condition
// glyphs stand on these: a face's single averaged normal says nothing about a curved face
// (the normals of a full bore cancel to rounding noise).
#include <array>
#include <cstdint>
#include <vector>

#include "aicm_loader.h"

namespace render {

struct FaceSample {
    std::array<float, 3> point{};
    std::array<float, 3> normal{};  // unit, outward
    float clearance = 0;  // free distance along the normal to the same body (FLT_MAX = open)
};

struct FaceSamples {
    std::vector<FaceSample> points;
    float spacing = 0;  // smallest gap between two points (0 for a single point)
};

// Evenly spread points that lie on the face's own triangles: a grid on a flat face, rings on a
// cylinder or cone, farthest-point picks on any other surface. Holes and trims stay empty.
// Deterministic; empty only when the body or face has no triangles.
FaceSamples sampleFace(const DocMesh& doc, uint32_t bodyId, uint32_t faceId);

// The face points of either body that lie within `gap` of the other one: where they meet. Empty
// when they do not.
FaceSamples touchingPoints(const DocMesh& doc, uint32_t bodyA, uint32_t bodyB, float gap);

}  // namespace render
