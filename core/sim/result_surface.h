// Shading and edge lines of a result surface (FEA boundary, optimised part): split the shared
// vertices where the surface folds, so a normal is never averaged across a real edge, and list
// the lines that outline the part. Header-only and OCCT-free, shared by overlay.cpp and
// topopt_surface.cpp. The geometry and the fields stay the solver's own: a split vertex is a copy of
// one node and shows that node's value.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "geom/aicm.h"

namespace chudware::sim {

// A fold sharper than this is an edge of the part. The mesher separates real edges from the
// facets of a curved face at the same angle.
inline constexpr double kCreaseAngleDeg = 40.0;

struct ResultEdges {
    std::vector<uint32_t> outline;  // vertex pairs: sharp and open edges
    std::vector<uint32_t> source;   // new vertex -> vertex index before the split
};

// `node[v]` names the mesh node of vertex v; vertices with the same node are welded first, so a
// triangle soup shades like a connected mesh. Rewrites pos, nrm and idx of `body`; triangles
// keep their order and winding. Normals are area-weighted over the triangles on one side of
// the folds. Empty `source` means malformed input.
inline ResultEdges finish_result_surface(aicm::AicmBody& body, const std::vector<uint32_t>& node) {
    ResultEdges out;
    const std::vector<float>& pos = body.pos;
    const std::vector<uint32_t>& idx = body.idx;
    const size_t nv = pos.size() / 3, corners = idx.size();
    if (!nv || !corners || corners % 3 || node.size() != nv) return out;
    for (uint32_t v : idx)
        if (v >= nv) return out;

    // Double cross products: large-but-finite float coordinates cannot overflow here.
    std::vector<double> normal(corners, 0.0), length(corners / 3, 0.0);
    for (size_t t = 0; t < corners; t += 3) {
        const float *a = &pos[size_t(idx[t]) * 3], *b = &pos[size_t(idx[t + 1]) * 3],
                    *c = &pos[size_t(idx[t + 2]) * 3];
        double u[3], v[3];
        for (int k = 0; k < 3; ++k) { u[k] = double(b[k]) - a[k]; v[k] = double(c[k]) - a[k]; }
        for (int k = 0; k < 3; ++k)
            normal[t + k] = u[(k + 1) % 3] * v[(k + 2) % 3] - u[(k + 2) % 3] * v[(k + 1) % 3];
        length[t / 3] = std::sqrt(normal[t] * normal[t] + normal[t + 1] * normal[t + 1] +
                                  normal[t + 2] * normal[t + 2]);
        if (!std::isfinite(length[t / 3])) return out;
    }

    std::vector<uint32_t> parent(corners);
    for (size_t i = 0; i < corners; ++i) parent[i] = uint32_t(i);
    auto find = [&](uint32_t i) {
        while (parent[i] != i) i = parent[i] = parent[parent[i]];
        return i;
    };
    auto join = [&](uint32_t a, uint32_t b) {
        a = find(a); b = find(b);
        if (a != b) parent[std::max(a, b)] = std::min(a, b);
    };

    // Half-edges sorted by their node pair: every triangle on one edge is a neighbour here.
    struct Half { uint32_t lo, hi, corner; };
    std::vector<Half> halves(corners);
    for (size_t i = 0; i < corners; ++i) {
        const uint32_t a = node[idx[i]], b = node[idx[i / 3 * 3 + (i + 1) % 3]];
        halves[i] = {std::min(a, b), std::max(a, b), uint32_t(i)};
    }
    std::sort(halves.begin(), halves.end(), [](const Half& a, const Half& b) {
        return a.lo != b.lo ? a.lo < b.lo : a.hi != b.hi ? a.hi < b.hi : a.corner < b.corner;
    });
    auto next = [](uint32_t c) { return c / 3 * 3 + (c + 1) % 3; };
    const double smooth = std::cos(kCreaseAngleDeg * 3.14159265358979323846 / 180.0);
    std::vector<uint32_t> outline;  // corners whose following edge is drawn
    for (size_t i = 0, j; i < corners; i = j) {
        for (j = i + 1; j < corners && halves[j].lo == halves[i].lo && halves[j].hi == halves[i].hi;)
            ++j;
        if (halves[i].lo == halves[i].hi) continue;
        const uint32_t p = halves[i].corner;
        if (j - i != 2) {  // an open edge, or sheets that touch along it
            outline.push_back(p);
            continue;
        }
        const uint32_t q = halves[i + 1].corner;
        const double lengths = length[p / 3] * length[q / 3];
        if (!(lengths > 0.0)) continue;  // a sliver has no direction to fold by
        double dot = 0.0;
        for (int k = 0; k < 3; ++k) dot += normal[p / 3 * 3 + k] * normal[q / 3 * 3 + k];
        const bool opposed = node[idx[p]] == node[idx[next(q)]];  // consistent winding
        if (opposed && dot >= smooth * lengths) {
            join(p, next(q));
            join(next(p), q);
        } else {
            outline.push_back(p);
        }
    }

    // One vertex per node and side. Slivers take the first vertex already made for their node.
    std::vector<uint32_t> vertex(corners, UINT32_MAX), of(corners);
    std::unordered_map<uint32_t, uint32_t> first;
    std::vector<float> pos2;
    std::vector<double> sum;
    for (int pass = 0; pass < 2; ++pass)
        for (size_t i = 0; i < corners; ++i) {
            if ((length[i / 3] > 0.0) == (pass == 1)) continue;
            const uint32_t root = find(uint32_t(i)), v = idx[i];
            uint32_t& id = vertex[root];
            if (id == UINT32_MAX) {
                const auto known = pass ? first.find(node[v]) : first.end();
                if (known != first.end()) {
                    id = known->second;
                } else {
                    id = uint32_t(out.source.size());
                    out.source.push_back(v);
                    pos2.insert(pos2.end(), {pos[size_t(v) * 3], pos[size_t(v) * 3 + 1],
                                             pos[size_t(v) * 3 + 2]});
                    sum.insert(sum.end(), {0.0, 0.0, 0.0});
                    first.emplace(node[v], id);
                }
            }
            of[i] = id;
            for (int k = 0; k < 3; ++k) sum[size_t(id) * 3 + k] += normal[i / 3 * 3 + k];
        }

    std::vector<float> nrm(pos2.size());
    std::vector<uint32_t> idx2(of.begin(), of.end());
    for (size_t v = 0; v < sum.size(); v += 3) {
        const double len = std::sqrt(sum[v] * sum[v] + sum[v + 1] * sum[v + 1] + sum[v + 2] * sum[v + 2]);
        if (len > 0.0 && std::isfinite(len))
            for (int k = 0; k < 3; ++k) nrm[v + k] = float(sum[v + k] / len);
        else
            nrm[v + 2] = 1.0f;  // only slivers meet here, and they draw nothing
    }
    out.outline.reserve(outline.size() * 2);
    for (uint32_t c : outline) {
        out.outline.push_back(of[c]);
        out.outline.push_back(of[next(c)]);
    }
    body.pos = std::move(pos2);
    body.nrm = std::move(nrm);
    body.idx = std::move(idx2);
    return out;
}

}  // namespace chudware::sim
