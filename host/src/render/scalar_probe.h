#pragma once
// CPU hit test for scalar overlays. The CAD picking buffer has no B-rep faces on a result mesh.
#include "../vec_math.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace render {

struct ScalarHit {
    float distance = std::numeric_limits<float>::infinity();
    Vec3 point, displacement;
    float value = std::numeric_limits<float>::quiet_NaN();
};

// Test the deformed triangles used for display, interpolating the nodal field and the
// undeformed location with the same barycentric weights. Always keep the frontmost hit,
// even where the result is NaN: missing data must not expose a value on the far side.
template<class Visible>
void probeTriangles(const std::vector<float>& xyz, const std::vector<uint32_t>& indices,
                    const std::vector<float>& values, const std::vector<float>& disp, float scale,
                    Vec3 origin, Vec3 direction, Visible visible, ScalarHit& hit) {
    const size_t count = xyz.size() / 3;
    if (values.size() != count || (!disp.empty() && disp.size() != xyz.size())) return;
    auto vectorAt = [](const std::vector<float>& data, size_t i) {
        return Vec3{data[3*i], data[3*i+1], data[3*i+2]};
    };
    auto displayed = [&](size_t i) {
        const Vec3 p = vectorAt(xyz, i);
        return disp.empty() ? p : p + vectorAt(disp, i) * scale;
    };
    for (size_t i = 0; i + 2 < indices.size(); i += 3) {
        const size_t a = indices[i], b = indices[i+1], c = indices[i+2];
        if (a >= count || b >= count || c >= count) continue;
        const Vec3 p = displayed(a), e1 = displayed(b) - p, e2 = displayed(c) - p;
        const Vec3 h = cross(direction, e2);
        const float det = dot(e1, h);
        if (det * det <= 1e-14f * dot(e1, e1) * dot(e2, e2)) continue;
        const Vec3 s = origin - p;
        const float u = dot(s, h) / det;
        if (u < 0 || u > 1) continue;
        const Vec3 q = cross(s, e1);
        const float v = dot(direction, q) / det;
        if (v < 0 || u + v > 1) continue;
        const float t = dot(e2, q) / det;
        if (!(t >= 0 && t < hit.distance) || !visible(origin + direction * t)) continue;
        const float w = 1 - u - v;
        auto interpolate = [&](const std::vector<float>& data) {
            return vectorAt(data, a) * w + vectorAt(data, b) * u + vectorAt(data, c) * v;
        };
        hit.distance = t;
        hit.point = interpolate(xyz);
        hit.displacement = disp.empty() ? Vec3{} : interpolate(disp);
        hit.value = w * values[a] + u * values[b] + v * values[c];
    }
}

// Vertex with the highest (or lowest) value; missing values never win. false when none beats `best`.
inline bool extremeVertex(const std::vector<float>& values, bool lowest, float& best, size_t& at) {
    bool found = false;
    for (size_t i = 0; i < values.size(); ++i) {
        if (!std::isfinite(values[i])) continue;
        if (std::isfinite(best) && !(lowest ? values[i] < best : values[i] > best)) continue;
        best = values[i];
        at = i;
        found = true;
    }
    return found;
}

}  // namespace render
