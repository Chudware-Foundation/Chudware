#include "sim/composite_mesh.h"
#include "util/resource_governor.h"

#include <Eigen/Geometry>
#include <map>
#include <set>
#include <numeric>

namespace chudware::sim::composite {
using namespace mechanical::composite_input;

int integer(const json& v, int lo, int hi) {
    if (!v.is_number_integer() || v < lo || v > hi)
        throw MechError("Expected integer in [" + std::to_string(lo) + "," + std::to_string(hi) + "]");
    return v.get<int>();
}

Vec vector3(const json& a) {
    if (!a.is_array() || a.size() != 3) throw MechError("Expected [x,y,z]");
    Vec v;
    for (int j = 0; j < 3; ++j) {
        if (!a[j].is_number()) throw MechError("Expected numeric [x,y,z]");
        v[j] = a[j].get<double>();
    }
    if (!v.allFinite()) throw MechError("Non-finite vector");
    return v;
}

namespace {
template <size_t N>
std::array<int, N> connectivity(const json& row, int count) {
    if (!row.is_array() || row.size() != N) throw MechError("Invalid element connectivity");
    std::array<int, N> out;
    for (size_t i = 0; i < N; ++i) out[i] = integer(row[i], 0, count - 1);
    return out;
}

void admit(size_t n) {
    // Includes expanded nodes, topology maps, element operators and assembly triplets.
    if (n == 0 || n > 100000 || n * 40960ULL > governor::budget_bytes())
        throw MechError(
            "Composite mesh outside memory or element budget (1..100000 tetrahedra). Adjust refinement.");
}

void refine(std::vector<Vec>& points, std::vector<Tri>& tris) {
    std::map<std::pair<int, int>, int> mids;
    auto mid = [&](int a, int b) {
        auto [it, fresh] = mids.emplace(std::minmax(a, b), static_cast<int>(points.size()));
        if (fresh) points.push_back(((points[a] + points[b]) / 2).eval());
        return it->second;
    };
    std::vector<Tri> next;
    std::set<std::pair<int, int>> edges;
    for (auto [a, b, c] : tris) {
        if (!edges.emplace(a, b).second || !edges.emplace(b, c).second || !edges.emplace(c, a).second)
            throw MechError("Inconsistent winding or non-manifold skin edge");
        int x = mid(a, b), y = mid(b, c), z = mid(c, a);
        next.insert(next.end(), {{a, x, z}, {x, b, y}, {z, y, c}, {x, y, z}});
    }
    tris.swap(next);
}

// Extrude a consistently wound tool surface. Each shared prism side uses the
// same diagonal (lower small id to upper large id), independent of traversal.
void sweep(const json& input, const json& plies, std::vector<Vec>& points, std::vector<Solid>& cells) {
    fields(input, {"points_mm", "triangles", "refinements", "inward", "layers_per_ply"});
    const auto& rows = input.at("triangles");
    if (!rows.is_array()) throw MechError("Expected triangles");
    const int levels = integer(input.value("refinements", json(0)), 0, 5);
    const int layers = integer(input.value("layers_per_ply", json(1)), 1, 16);
    admit(rows.size() * 3 * layers * plies.size() * (1ULL << (2 * levels)));
    std::vector<Tri> tris;
    for (const auto& row : rows) tris.push_back(connectivity<3>(row, static_cast<int>(points.size())));
    for (int i = 0; i < levels; ++i) refine(points, tris);

    const int n = static_cast<int>(points.size());
    std::vector<Vec> normals(n, Vec::Zero());
    const double sign = input.value("inward", false) ? -1 : 1;
    for (auto [a, b, c] : tris) {
        Vec normal = sign * (points[b] - points[a]).cross(points[c] - points[a]);
        if (!(normal.norm() > 1e-12)) throw MechError("Degenerate tool triangle");
        normal.normalize();
        // Corner-angle weights avoid bias at the diagonal of a triangulated quad.
        auto add = [&](int i, int j, int k) {
            Vec u = points[j] - points[i], v = points[k] - points[i];
            normals[i] += normal * std::atan2(u.cross(v).norm(), u.dot(v));
        };
        add(a, b, c);
        add(b, c, a);
        add(c, a, b);
    }
    for (auto& v : normals) {
        if (!(v.norm() > 1e-10)) throw MechError("Unused skin node or inconsistent tool normals");
        v.normalize();
    }
    double h = 0;
    for (int layer = 0; layer < layers * static_cast<int>(plies.size()); ++layer) {
        int p = layer / layers;
        h += positive(plies[p], "thickness_mm") / layers;
        for (int i = 0; i < n; ++i) points.push_back((points[i] + h * normals[i]).eval());
        for (auto t : tris) {
            std::sort(t.begin(), t.end());
            const int a = t[0] + layer * n, b = t[1] + layer * n, c = t[2] + layer * n;
            const Vec normal = (normals[t[0]] + normals[t[1]] + normals[t[2]]).normalized();
            Vec base = (points[t[1]] - points[t[0]]).cross(points[t[2]] - points[t[0]]);
            double orientation = base.dot(normal);
            for (int v : t)
                if (normals[v].dot(normal) < 0.5 || base.dot(normals[v]) * orientation <= 0)
                    throw MechError("Folded tool patch. Split sharp corners or supply a volume mesh.");
            for (Tet tet : {Tet{a, b, c, c + n}, Tet{a, b, b + n, c + n}, Tet{a, a + n, b + n, c + n}}) {
                const auto [i, j, k, l] = tet;
                const double det =
                    (points[j] - points[i]).cross(points[k] - points[i]).dot(points[l] - points[i]);
                if (!(det * orientation * (k == b + n && j == b ? -1 : 1) > 0))
                    throw MechError("Inverted ply offset. Check thickness and surface curvature.");
                cells.push_back({tet, p, normal});
            }
        }
    }
}
}  // namespace

Mesh make_mesh(const json& input, const json& plies) {
    const auto& pts = input.at("points_mm");
    if (!pts.is_array() || pts.size() < 3 || pts.size() > 100000)
        throw MechError("Expected 3..100000 points_mm");
    std::vector<Vec> points;
    for (const auto& row : pts) points.push_back(vector3(row));
    std::vector<Solid> cells;
    if (input.contains("triangles"))
        sweep(input, plies, points, cells);
    else {
        fields(input, {"points_mm", "tets", "ply_ids"});
        const auto& tets = input.at("tets");
        const auto& ids = input.at("ply_ids");
        if (!tets.is_array() || !ids.is_array() || ids.size() != tets.size())
            throw MechError("Each tet needs a one-based ply id");
        admit(tets.size());
        for (size_t i = 0; i < tets.size(); ++i) {
            int p = integer(ids[i], 1, static_cast<int>(plies.size())) - 1;
            Vec normal = vector3(plies[p].at("normal"));
            if (!(normal.norm() > 0)) throw MechError("Missing ply normal");
            cells.push_back(
                {connectivity<4>(tets[i], static_cast<int>(points.size())), p, normal.normalized()});
        }
    }

    // Duplicate by (original node, ply). Only shared facets between different
    // regions get a traction law. Interior faces never receive external loads.
    Mesh mesh;
    std::map<std::pair<int, int>, int> indices;
    std::map<Tri, std::pair<Facet, size_t>> open;
    std::vector<size_t> parent(cells.size());
    std::iota(parent.begin(), parent.end(), 0);
    auto root = [&](size_t i) {
        while (parent[i] != i) {
            parent[i] = parent[parent[i]];
            i = parent[i];
        }
        return i;
    };
    std::set<Tri> closed;
    std::set<int> seen;
    for (const auto& cell : cells) {
        const int p = cell.ply;
        seen.insert(p);
        auto node = [&](int old) {
            auto [it, fresh] =
                indices.emplace(std::make_pair(old, p), static_cast<int>(mesh.points.size()));
            if (fresh) {
                mesh.points.push_back(points[old]);
                mesh.node_ply.push_back(p);
            }
            return it->second;
        };
        Tet local;
        for (int i = 0; i < 4; ++i) local[i] = node(cell.nodes[i]);
        const auto& x = mesh.points;
        const auto [a0, b0, c0, d0] = local;
        if ((x[b0] - x[a0]).cross(x[c0] - x[a0]).dot(x[d0] - x[a0]) < 0) std::swap(local[1], local[2]);
        const auto owner = mesh.solids.size();
        mesh.solids.push_back({local, p, cell.normal});
        for (int i = 0; i < 4; ++i) {
            Tri key;
            for (int j = 0; j < 3; ++j) key[j] = cell.nodes[(i + j + 1) % 4];
            std::sort(key.begin(), key.end());
            if (closed.count(key)) throw MechError("Non-manifold tetrahedral face");
            auto [a, b, c] = key;
            Vec n = (points[b] - points[a]).cross(points[c] - points[a]);
            if (n.dot(points[cell.nodes[i]] - points[a]) > 0) n = -n;
            if (!(n.norm() > 1e-12)) throw MechError("Degenerate tetrahedral face");
            Facet face{{node(a), node(b), node(c)}, p, n.normalized(), n.norm() / 2};
            auto [it, fresh] = open.emplace(key, std::make_pair(face, owner));
            if (fresh) continue;
            parent[root(owner)] = root(it->second.second);
            auto first = it->second.first;
            if (first.normal.dot(face.normal) > -0.999999)
                throw MechError("Overlapping or inverted tetrahedra");
            if (first.ply != p) {
                if (first.ply > p) std::swap(first, face);
                mesh.joints.push_back({first, face});
            }
            open.erase(it);
            closed.insert(key);
        }
    }
    if (seen.size() != plies.size()) throw MechError("Unused ply in solid mesh");
    for (size_t i = 1; i < cells.size(); ++i)
        if (root(i) != root(0)) throw MechError("Disconnected tetrahedra. Use one face-connected mesh.");
    for (const auto& item : open) mesh.exterior.push_back(item.second.first);

    // Nodes already belong to one ply, so an edge shared by two plies gets a mid node in each.
    std::map<std::pair<int, int>, int> mids;
    auto mid = [&](int a, int b) {
        auto [it, fresh] = mids.emplace(std::minmax(a, b), static_cast<int>(mesh.points.size()));
        if (fresh) {
            mesh.points.push_back(((mesh.points[a] + mesh.points[b]) / 2).eval());
            mesh.node_ply.push_back(mesh.node_ply[a]);
        }
        return it->second;
    };
    for (auto& s : mesh.solids)
        for (int e = 0; e < 6; ++e) s.mids[e] = mid(s.nodes[tet_edges[e][0]], s.nodes[tet_edges[e][1]]);
    auto raise = [&](Facet& f) {
        for (int e = 0; e < 3; ++e) f.mids[e] = mid(f.nodes[e], f.nodes[(e + 1) % 3]);
    };
    for (auto& f : mesh.exterior) raise(f);
    for (auto& j : mesh.joints) raise(j.lower), raise(j.upper);
    return mesh;
}
}  // namespace chudware::sim::composite
