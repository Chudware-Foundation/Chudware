#pragma once
// The drawn shape of a result body: the solver's vertices moved by scale x displacement, with
// normals of that moved surface. The baked normals belong to the undeformed part; kept on a bent
// one they light it as if it were still straight.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace render {

struct ResultShape {
    std::vector<float> pos, nrm;
};

// The movement of points that run in ellipses, between the one `now` and the one a quarter of a swing `later`.
inline std::vector<float> posedMovement(const std::vector<float>& now, const std::vector<float>& later,
                                        float shape, float late) {
    std::vector<float> out(now.size());
    for (size_t i = 0; i < now.size() && i < later.size(); ++i) out[i] = shape * now[i] + late * later[i];
    return out;
}

// `idx` must index `base`. Vertices on sharp edges are already split per side (mesh_format.md
// section 7), so summing over each vertex's own triangles keeps edges sharp.
inline ResultShape deformedShape(const std::vector<float>& base, const std::vector<float>& disp,
                                 const std::vector<uint32_t>& idx, float scale) {
    ResultShape s;
    s.pos.resize(base.size());
    for (size_t i = 0; i < base.size(); ++i) s.pos[i] = base[i] + scale * disp[i];
    std::vector<double> sum(base.size(), 0.0);
    for (size_t t = 0; t + 2 < idx.size(); t += 3) {
        const float *a = &s.pos[size_t(idx[t]) * 3], *b = &s.pos[size_t(idx[t + 1]) * 3],
                    *c = &s.pos[size_t(idx[t + 2]) * 3];
        double u[3], v[3];
        for (int k = 0; k < 3; ++k) { u[k] = double(b[k]) - a[k]; v[k] = double(c[k]) - a[k]; }
        for (int k = 0; k < 3; ++k) {
            const double n = u[(k + 1) % 3] * v[(k + 2) % 3] - u[(k + 2) % 3] * v[(k + 1) % 3];
            for (int corner = 0; corner < 3; ++corner) sum[size_t(idx[t + corner]) * 3 + k] += n;
        }
    }
    s.nrm.assign(base.size(), 0.0f);
    for (size_t v = 0; v + 2 < sum.size(); v += 3) {
        const double n = std::sqrt(sum[v] * sum[v] + sum[v + 1] * sum[v + 1] + sum[v + 2] * sum[v + 2]);
        if (n > 0.0 && std::isfinite(n))
            for (int k = 0; k < 3; ++k) s.nrm[v + k] = float(sum[v + k] / n);
        else
            s.nrm[v + 2] = 1.0f;
    }
    return s;
}

}  // namespace render
