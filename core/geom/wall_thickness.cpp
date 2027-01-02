#include "geom/wall_thickness.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>
#include <numeric>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <utility>

#include "util/thread_pool.h"

namespace chudware::geom {

namespace {

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr double kPi = 3.14159265358979323846;

inline double dot3(const double a[3], const double b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// Whether a sample with normal m belongs to the other side of a wall at a point with this normal.
inline bool opposes(const float* m, const double normal[3], double cos_sep) {
    return normal[0] * m[0] + normal[1] * m[1] + normal[2] * m[2] <= cos_sep;
}

inline double distance2(const float* p, const double q[3]) {
    const double dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
    return dx * dx + dy * dy + dz * dz;
}

// What a search reads of a sample. The trees are made of these, so that whoever measures need not
// keep the samples a second time.
template <int Attr>
struct TreeRow {
    float pos[3], attr[Attr];
    uint32_t id;  // the place among the samples, which decides between equally near ones
    const float* at(const float*) const { return pos; }
};
template <>
struct TreeRow<0> {
    uint32_t id;
    const float* at(const float* pts) const { return pts + 3 * static_cast<std::size_t>(id); }
};
using WallRow = TreeRow<3>;  // the attribute is the normal

// Finds in one search where the shrinking ball of measure_wall_thickness() ends, which takes it
// about five.
//
// Every opposing sample has one ball that touches the surface at p and passes through the sample.
// The shrinking ball stops at a sample when no other one is inside that sample's ball by kInside.
// So it cannot stop where the sample with the smallest ball, `best`, is inside by that margin,
// which is every ball larger than `open`. If no other sample has a ball up to `open`, it must
// end at `best`. Otherwise several are about equally near, and the order of the steps decides;
// `near` then holds all that a step from a ball up to `reach` can find.
struct TouchingBall {
    // A sample has to sit this far (relative) inside the ball to shrink it. Without the margin
    // a ball inside a cylinder or sphere, which touches a whole ring of samples at once,
    // creeps down by float noise for dozens of steps; 1e-4 caps the error at 0.02%.
    static constexpr double kInside = 1.0 - 1e-4;
    static constexpr std::size_t kMostNear = 32;
    struct Near {
        const WallRow* wall;
        std::size_t bin;
        double radius;
    };

    const double* p;
    const double* normal;
    double start;
    std::vector<Near>& close;
    double center[3] = {}, radius2 = 0;
    double reach = 0;
    const WallRow* best = nullptr;
    std::size_t best_bin = 0;
    double best_radius = std::numeric_limits<double>::infinity();
    double open = std::numeric_limits<double>::infinity();

    TouchingBall(const double* point, const double* n, double r, std::vector<Near>& found)
        : p(point), normal(n), start(r), close(found) {
        close.clear();
        shrink(start);
    }

    void shrink(double r) {
        reach = r;
        radius2 = r * r;
        for (int k = 0; k < 3; ++k) center[k] = p[k] - normal[k] * r;
    }

    void offer(const WallRow& wall, std::size_t bin) {
        const float* q = wall.pos;
        const double d[3] = {p[0] - q[0], p[1] - q[1], p[2] - q[2]};
        const double nd = dot3(normal, d);
        if (&wall == best || !(nd > 1e-12)) return;
        const double r = dot3(d, d) / (2.0 * nd);
        if (r > reach) return;
        if (close.size() == kMostNear) {
            close.erase(std::remove_if(close.begin(), close.end(), [&](const Near& sample) {
                return sample.radius > reach;
            }), close.end());
            if (close.size() > kMostNear / 2) return give_up();
        }
        close.push_back({&wall, bin, r});
        if (r >= best_radius) return;
        best = &wall;
        best_bin = bin;
        best_radius = r;
        // The sample is not inside by the margin in the ball of radius R when
        // R - a R^2 <= r. That holds up to the smaller root, and again beyond the larger one.
        const double a = (1.0 - kInside * kInside) / (2.0 * nd);
        open = a * start < 0.5 && 4.0 * a * r < 1.0
            ? 2.0 * r / (1.0 + std::sqrt(1.0 - 4.0 * a * r)) * (1.0 + 1e-7)
            : std::numeric_limits<double>::infinity();
        if (open < reach) shrink(open);
    }

    // In a round wall a whole ring or sphere of samples is equally near. Only the shrinking ball,
    // step by step, tells them apart.
    void give_up() {
        reach = 0;
        radius2 = -1;  // nothing is inside any more
    }

    // Whether the shrinking ball ends at `best`.
    bool certain() const {
        return open <= reach && std::count_if(close.begin(), close.end(), [&](const Near& sample) {
            return sample.radius <= open;
        }) == 1;
    }
};

// Median-split kd-tree over samples. Only their order changes. For the wall and coverage passes
// each node also bounds the normals or ball radii it contains.
template <int Attr = 0>
class PointTree {
public:
    using Row = TreeRow<Attr>;
    // A tree of this many points spreads its own construction over the threads.
    static constexpr uint32_t kParallel = 1u << 18;

    explicit PointTree(std::vector<Row> rows, const float* pts = nullptr)
        : pts_(pts), rows_(std::move(rows)) {
        const auto n = static_cast<uint32_t>(rows_.size());
        if (n == 0) return;
        // Reserve for median splits. A local split between opposing skins
        // can add a few more leaves.
        std::size_t leaves = 1;
        while (n / leaves > kLeaf) leaves *= 2;
        if (n > kLeaf * leaves) leaves += n - kLeaf * leaves;
        nodes_.reserve(2 * leaves - 1);
        if (n < kParallel) build(nodes_, shells_, 0, n);
        else build_parallel(n);
    }

    double root_distance2(const double q[3]) const {
        return box_d2(nodes_.front(), q);
    }

    // The visitor can tighten the search limit or leave it unchanged for a
    // sample excluded by its normal cone.
    template <class Visit>
    void nearest(const double q[3], double& best2, const double normal[3],
                 double cos_sep, const Visit& visit) const {
        static_assert(Attr == 3);
        if (!nodes_.empty() && root_distance2(q) < best2)
            nearest_rec(0, q, best2, normal, cos_sep, visit);
    }

    // Visit the opposing samples inside the ball, which the visitor can shrink.
    template <class Visit>
    void touching(const TouchingBall& ball, double cos_sep, const Visit& visit) const {
        static_assert(Attr == 3);
        if (!nodes_.empty() && root_distance2(ball.center) < ball.radius2)
            touching_rec(0, ball, cos_sep, visit);
    }

    // Flood filling only needs each point once. Remove neighbours as soon as
    // they are queued, so dense patches never enumerate all pairs of samples.
    void extract_near(uint32_t seed, double r2, std::vector<uint32_t>& pending) {
        static_assert(Attr == 0);
        const float* p = Row{seed}.at(pts_);
        const double q[3] = {p[0], p[1], p[2]};
        extract_rec(0, q, r2, seed, pending);
    }

    // A smaller covering ball can only come from a node whose minimum beats best.
    // The largest possible candidate in the node bounds how far we need to search.
    const Row* covering(const double q[3], double best, double tol, const Row* hint) const {
        static_assert(Attr == 1);
        const Row* pick = nullptr;
        if (hint) {  // a ball that covers the point already bounds the search
            const double r = hint->attr[0];
            if (r < best && distance2(hint->pos, q) <= (r + tol) * (r + tol)) {
                best = r;
                pick = hint;
            }
        }
        cover_rec(0, q, best, tol, pick);
        return pick;
    }

private:
    static constexpr uint32_t kLeaf = 12;
    struct Node {
        float lo[3 + Attr], hi[3 + Attr];
        // Only leaves use begin in a normal tree. Keep its nodes at 64 bytes.
        union { uint32_t begin = 0; uint32_t shell; };
        uint32_t end = 0;
        int32_t left = -1, right = -1;
    };

    // Near the center of a curved wall, nearly every axis-aligned box can
    // overlap the query ball. Also bound a patch by the empty ball inside it.
    struct Shell {
        double center[3];
        double radius2;

        bool outside(const Node& node, const double q[3], double limit) const {
            // For a sample p and d = q - center, expand |p-q|^2. The nearest
            // measured radius bounds the first term, and a box corner
            // maximizes dot(d, p-center). Round toward visiting borderline nodes.
            double lower = radius2, scale = radius2;
            for (int k = 0; k < 3; ++k) {
                const double d = q[k] - center[k];
                const double edge = (d > 0 ? node.hi[k] : node.lo[k]) - center[k];
                lower += d * (d - 2 * edge);
                scale += d * d;
            }
            return lower > limit + 1e-12 * scale;
        }
    };
    std::vector<Shell> shells_;

    uint32_t shell_bound(std::vector<Shell>& shells, const Node& node, uint32_t b, uint32_t e) {
        // Fit only a few intermediate levels and skip flat and axial patches.
        if (e - b < 8 * kLeaf || e - b > 256 * kLeaf) return 0;
        for (int k = 0; k < 6; ++k)
            if (node.hi[k] <= node.lo[k]) return 0;

        // Pick a useful center by solving dot(x, center) = |x|^2 / 2 in least
        // squares, using offsets x from a sample for translation stability.
        // The fit only chooses a center. The bound uses all actual positions.
        const auto* ref = rows_[b].at(pts_);
        double xx = 0, yy = 0, zz = 0, xy = 0, xz = 0, yz = 0;
        double u = 0, v = 0, w = 0;
        for (uint32_t i = b + 1; i < e; ++i) {
            const auto* pt = rows_[i].at(pts_);
            const double x = static_cast<double>(pt[0]) - ref[0];
            const double y = static_cast<double>(pt[1]) - ref[1];
            const double z = static_cast<double>(pt[2]) - ref[2];
            const double h = 0.5 * (x * x + y * y + z * z);
            xx += x * x; yy += y * y; zz += z * z;
            xy += x * y; xz += x * z; yz += y * z;
            u += x * h; v += y * h; w += z * h;
        }
        // Cofactors of the symmetric normal matrix. A nearly planar patch
        // simply uses the ordinary box test.
        const double cxx = yy * zz - yz * yz;
        const double cxy = xz * yz - xy * zz;
        const double cxz = xy * yz - xz * yy;
        const double det = xx * cxx + xy * cxy + xz * cxz;
        const double trace = xx + yy + zz;
        if (!(det > 1e-10 * trace * trace * trace)) return 0;
        const double cyy = xx * zz - xz * xz;
        const double cyz = xy * xz - xx * yz;
        const double czz = xx * yy - xy * xy;
        Shell shell{{ref[0] + (u * cxx + v * cxy + w * cxz) / det,
                     ref[1] + (u * cxy + v * cyy + w * cyz) / det,
                     ref[2] + (u * cxz + v * cyz + w * czz) / det},
                    std::numeric_limits<double>::infinity()};
        double farthest = 0;
        for (uint32_t i = b; i < e; ++i) {
            const double r2 = distance2(rows_[i].at(pts_), shell.center);
            shell.radius2 = std::min(shell.radius2, r2);
            farthest = std::max(farthest, r2);
            if (shell.radius2 < farthest * 0.98) return 0;
        }
        if (!(shell.radius2 > 0 && std::isfinite(farthest))) return 0;
        shells.push_back(shell);
        return static_cast<uint32_t>(shells.size());
    }

    // Local patches of a thin shell can contain both skins. Separate opposing
    // normals before the next median split so the normal bounds stay useful.
    // A path can split on each sign at most once. Within one cube-map cell
    // every component has a fixed sign, preserving the original median order.
    uint32_t separate_skins(uint32_t b, uint32_t e) {
        if (e - b > 32 * kLeaf) return b;
        float lo[3] = {}, hi[3] = {};
        for (uint32_t i = b; i < e; ++i) {
            const auto* m = rows_[i].attr;
            for (int k = 0; k < 3; ++k) {
                lo[k] = std::min(lo[k], m[k]);
                hi[k] = std::max(hi[k], m[k]);
            }
        }
        int axis = -1;
        for (int k = 0; k < 3; ++k)
            if (lo[k] < -0.5f && hi[k] > 0.5f &&
                (axis < 0 || hi[k] - lo[k] > hi[axis] - lo[axis]))
                axis = k;
        if (axis < 0) return b;
        const auto at = std::partition(rows_.begin() + b, rows_.begin() + e,
                                       [&](const Row& row) { return row.attr[axis] < 0; });
        return static_cast<uint32_t>(at - rows_.begin());
    }

    Node bounds(uint32_t b, uint32_t e) const {
        Node node;
        node.begin = b;
        node.end = e;
        for (int k = 0; k < 3 + Attr; ++k) {
            node.lo[k] = std::numeric_limits<float>::infinity();
            node.hi[k] = -std::numeric_limits<float>::infinity();
        }
        for (uint32_t i = b; i < e; ++i)
            for (int k = 0; k < 3; ++k) {
                const float v = rows_[i].at(pts_)[k];
                node.lo[k] = std::min(node.lo[k], v);
                node.hi[k] = std::max(node.hi[k], v);
            }
        return node;
    }

    uint32_t split_median(const Node& node, uint32_t b, uint32_t e) {
        int axis = 0;
        for (int k = 1; k < 3; ++k)
            if (node.hi[k] - node.lo[k] > node.hi[axis] - node.lo[axis]) axis = k;
        const uint32_t mid = b + (e - b) / 2;
        std::nth_element(rows_.begin() + b, rows_.begin() + mid, rows_.begin() + e,
                         [&](const Row& x, const Row& y) { return x.at(pts_)[axis] < y.at(pts_)[axis]; });
        return mid;
    }

    static void join(std::vector<Node>& nodes, int32_t id, int32_t l, int32_t r) {
        Node& parent = nodes[static_cast<std::size_t>(id)];
        parent.left = l;
        parent.right = r;
        const Node& left = nodes[static_cast<std::size_t>(l)];
        const Node& right = nodes[static_cast<std::size_t>(r)];
        for (int k = 3; k < 3 + Attr; ++k) {
            parent.lo[k] = std::min(left.lo[k], right.lo[k]);
            parent.hi[k] = std::max(left.hi[k], right.hi[k]);
        }
    }

    // The tree build() makes, node for node: the top levels are split level by level,
    // then every subtree below them is built on its own and appended in order. The top
    // nodes are too large for separate_skins and shell_bound.
    void build_parallel(uint32_t n) {
        constexpr int kLevels = 5, kTop = (1 << kLevels) - 1, kParts = 1 << kLevels;
        static_assert((kParallel >> kLevels) > 256 * kLeaf);
        Node top[kTop];
        uint32_t begin[kTop + kParts], end[kTop + kParts];
        begin[0] = 0;
        end[0] = n;
        for (int level = 0; level < kLevels; ++level)
            chudware::pool::shared().parallel_for(1 << level, [&](int i) {
                const int at = (1 << level) - 1 + i;
                top[at] = bounds(begin[at], end[at]);
                const uint32_t mid = split_median(top[at], begin[at], end[at]);
                begin[2 * at + 1] = begin[at];
                end[2 * at + 1] = begin[2 * at + 2] = mid;
                end[2 * at + 2] = end[at];
            });
        std::vector<Node> nodes[kParts];
        std::vector<Shell> shells[kParts];
        chudware::pool::shared().parallel_for(kParts, [&](int i) {
            build(nodes[i], shells[i], begin[kTop + i], end[kTop + i]);
        });
        const auto append = [&](const auto& self, int at) -> int32_t {
            const auto id = static_cast<int32_t>(nodes_.size());
            if (at < kTop) {
                nodes_.push_back(top[at]);
                const int32_t l = self(self, 2 * at + 1);
                const int32_t r = self(self, 2 * at + 2);
                join(nodes_, id, l, r);
                if (Attr == 3) nodes_[static_cast<std::size_t>(id)].shell = 0;
                return id;
            }
            const auto shell_base = static_cast<uint32_t>(shells_.size());
            for (Node node : nodes[at - kTop]) {
                if (node.left >= 0) {
                    node.left += id;
                    node.right += id;
                    if (Attr == 3 && node.shell) node.shell += shell_base;
                }
                nodes_.push_back(node);
            }
            shells_.insert(shells_.end(), shells[at - kTop].begin(), shells[at - kTop].end());
            return id;
        };
        append(append, 0);
    }

    int32_t build(std::vector<Node>& nodes, std::vector<Shell>& shells, uint32_t b, uint32_t e) {
        const auto id = static_cast<int32_t>(nodes.size());
        nodes.push_back(bounds(b, e));
        if (e - b > kLeaf) {
            uint32_t mid = b;
            if constexpr (Attr == 3) mid = separate_skins(b, e);
            if (mid == b) mid = split_median(nodes.back(), b, e);
            const int32_t l = build(nodes, shells, b, mid);
            const int32_t r = build(nodes, shells, mid, e);
            join(nodes, id, l, r);
            if constexpr (Attr == 3) {
                Node& parent = nodes[static_cast<std::size_t>(id)];
                parent.shell = shell_bound(shells, parent, b, e);
            }
        } else {
            Node& leaf = nodes[static_cast<std::size_t>(id)];
            if constexpr (Attr > 0) for (uint32_t i = b; i < e; ++i)
                for (int k = 0; k < Attr; ++k) {
                    const float v = rows_[i].attr[k];
                    leaf.lo[3 + k] = std::min(leaf.lo[3 + k], v);
                    leaf.hi[3 + k] = std::max(leaf.hi[3 + k], v);
                }
        }
        return id;
    }

    static double box_d2(const Node& n, const double q[3]) {
        double d2 = 0.0;
        for (int k = 0; k < 3; ++k) {
            const double d = q[k] < n.lo[k] ? n.lo[k] - q[k] : (q[k] > n.hi[k] ? q[k] - n.hi[k] : 0.0);
            d2 += d * d;
        }
        return d2;
    }

    // The corner minimizing the dot product is a lower bound for every normal in the node.
    static double min_dot(const Node& n, const double normal[3]) {
        double out = 0;
        for (int k = 0; k < 3; ++k)
            out += normal[k] * (normal[k] >= 0 ? n.lo[k + 3] : n.hi[k + 3]);
        return out;
    }

    template <class Visit>
    void touching_rec(int32_t id, const TouchingBall& ball, double cos_sep, const Visit& visit) const {
        const Node& n = nodes_[static_cast<std::size_t>(id)];
        if (min_dot(n, ball.normal) > cos_sep) return;
        if (n.left < 0) {
            for (uint32_t i = n.begin; i < n.end; ++i)
                if (distance2(rows_[i].pos, ball.center) < ball.radius2 && opposes(rows_[i].attr, ball.normal, cos_sep))
                    visit(rows_[i]);
            return;
        }
        if (n.shell && shells_[n.shell - 1].outside(n, ball.center, ball.radius2)) return;
        const Node& left = nodes_[static_cast<std::size_t>(n.left)];
        const Node& right = nodes_[static_cast<std::size_t>(n.right)];
        const double dl = box_d2(left, ball.center), dr = box_d2(right, ball.center);
        const bool swap = dr < dl;
        if (std::min(dl, dr) < ball.radius2)
            touching_rec(swap ? n.right : n.left, ball, cos_sep, visit);
        // The ball can have moved meanwhile.
        if (box_d2(swap ? left : right, ball.center) < ball.radius2)
            touching_rec(swap ? n.left : n.right, ball, cos_sep, visit);
    }

    template <class Visit>
    void nearest_rec(int32_t id, const double q[3], double& best2, const double normal[3],
                     double cos_sep, const Visit& visit) const {
        const Node& n = nodes_[static_cast<std::size_t>(id)];
        // Keep equality and the original child order for distance ties.
        if (min_dot(n, normal) > cos_sep) return;
        if (n.left < 0) {
            for (uint32_t i = n.begin; i < n.end; ++i) {
                const double d2 = distance2(rows_[i].pos, q);
                if (d2 < best2 && opposes(rows_[i].attr, normal, cos_sep)) visit(rows_[i], d2);
            }
            return;
        }
        if (n.shell && shells_[n.shell - 1].outside(n, q, best2)) return;
        const double dl = box_d2(nodes_[static_cast<std::size_t>(n.left)], q);
        const double dr = box_d2(nodes_[static_cast<std::size_t>(n.right)], q);
        if (dl <= dr) {
            if (dl < best2) nearest_rec(n.left, q, best2, normal, cos_sep, visit);
            if (dr < best2) nearest_rec(n.right, q, best2, normal, cos_sep, visit);
        } else {
            if (dr < best2) nearest_rec(n.right, q, best2, normal, cos_sep, visit);
            if (dl < best2) nearest_rec(n.left, q, best2, normal, cos_sep, visit);
        }
    }

    void cover_rec(int32_t id, const double q[3], double& best, double tol, const Row*& pick) const {
        const Node& n = nodes_[static_cast<std::size_t>(id)];
        // Equal radii go to the lower sample index, as long as one ball covers.
        if (n.lo[3] > best || (n.lo[3] == best && !pick)) return;
        const double reach = std::min(best, static_cast<double>(n.hi[3])) + tol;
        if (box_d2(n, q) > reach * reach) return;
        if (n.left < 0) {
            for (uint32_t i = n.begin; i < n.end; ++i) {
                const Row& row = rows_[i];
                const double r = row.attr[0];
                if ((r < best || (r == best && pick && row.id < pick->id)) &&
                    distance2(row.pos, q) <= (r + tol) * (r + tol)) {
                    best = r;
                    pick = &row;
                }
            }
            return;
        }
        cover_rec(n.left, q, best, tol, pick);
        cover_rec(n.right, q, best, tol, pick);
    }

    void extract_rec(int32_t id, const double q[3], double r2, uint32_t seed,
                     std::vector<uint32_t>& pending) {
        Node& n = nodes_[static_cast<std::size_t>(id)];
        if (n.begin == n.end || box_d2(n, q) > r2) return;
        if (n.left < 0) {
            for (uint32_t i = n.begin; i < n.end;) {
                const uint32_t k = rows_[i].id;
                if (k == seed || distance2(rows_[i].at(pts_), q) <= r2) {
                    if (k != seed) pending.push_back(k);
                    rows_[i] = rows_[--n.end];
                } else {
                    ++i;
                }
            }
            return;
        }
        extract_rec(n.left, q, r2, seed, pending);
        extract_rec(n.right, q, r2, seed, pending);
        const Node& l = nodes_[static_cast<std::size_t>(n.left)];
        const Node& r = nodes_[static_cast<std::size_t>(n.right)];
        if (l.begin == l.end && r.begin == r.end) n.end = n.begin;
    }

    const float* pts_;
    std::vector<Row> rows_;
    std::vector<Node> nodes_;
};

// Partition normals into cube-map cells. Plates and cylinders need only a
// few cells. On rounded parts the same query can otherwise walk dozens of
// overlapping trees, so use one spatial index with the same angular filter.
class NormalBins {
    static constexpr int kCells = 4;
    static constexpr int kBins = 6 * kCells * kCells;

public:
    using Cells = std::array<bool, kBins>;

    // `walls(offer)` calls offer(position, normal) for every sample in order, each time it is
    // called. `read` runs once the samples have been taken over.
    template <class Walls, class Read>
    NormalBins(const Walls& walls, double separation, const Read& read) {
        std::array<uint32_t, kBins> counts{};
        walls([&](const float*, const float* nrm) { ++counts[bin_of(nrm)]; });
        std::array<uint8_t, kBins> place{};
        std::size_t used = 0;
        uint32_t total = 0;
        for (std::size_t b = 0; b < counts.size(); ++b) {
            total += counts[b];
            if (counts[b]) place[b] = static_cast<uint8_t>(used++);
        }
        const bool combined = used > kBins / 4;
        bins_.resize(used);
        std::vector<std::vector<WallRow>> members(combined ? 1 : used);
        if (combined) {
            members[0].reserve(total);
            membership_.reserve(total);
        } else {
            for (std::size_t b = 0; b < counts.size(); ++b)
                if (counts[b]) members[place[b]].reserve(counts[b]);
        }
        const auto length = [](const double v[3]) { return std::sqrt(dot3(v, v)); };
        uint32_t id = 0;
        walls([&](const float* pos, const float* nrm) {
            const uint8_t b = place[bin_of(nrm)];
            WallRow row;
            std::copy_n(pos, 3, row.pos);
            std::copy_n(nrm, 3, row.attr);
            row.id = id++;
            for (int k = 0; k < 3; ++k) bins_[b].axis[k] += nrm[k];
            if (combined) membership_.push_back(b);
            members[combined ? 0 : b].push_back(row);
        });
        read();
        std::vector<double> min_cos(used, 1.0);
        for (Bin& bin : bins_) {
            const double len = length(bin.axis);
            for (double& c : bin.axis) c = len > 0 ? c / len : 0.0;
        }
        const auto widen = [&](const WallRow& row, std::size_t b) {
            const double n[3] = {row.attr[0], row.attr[1], row.attr[2]};
            min_cos[b] = std::min(min_cos[b], dot3(n, bins_[b].axis));
        };
        const auto finish = [&](std::size_t b) {
            bins_[b].spread = std::acos(std::clamp(min_cos[b], -1.0, 1.0));
            bins_[b].cos_limit = std::cos(std::clamp(separation - 1e-9 - bins_[b].spread, 0.0, kPi));
        };
        if (combined) {
            for (const WallRow& row : members[0]) widen(row, membership_[row.id]);
            for (std::size_t b = 0; b < used; ++b) finish(b);
            space_.emplace(std::move(members[0]));
            return;
        }
        trees_.resize(used);
        const auto fill = [&](std::size_t b) {
            for (const WallRow& row : members[b]) widen(row, b);
            finish(b);
            trees_[b].emplace(std::move(members[b]));
        };
        // The small trees share the threads, a large one takes them all.
        std::vector<std::size_t> small_trees, large_trees;
        for (std::size_t b = 0; b < used; ++b)
            (members[b].size() < PointTree<3>::kParallel ? small_trees : large_trees).push_back(b);
        chudware::pool::shared().parallel_for(static_cast<int>(small_trees.size()),
                                              [&](int i) { fill(small_trees[static_cast<std::size_t>(i)]); });
        for (const std::size_t b : large_trees) fill(b);
    }

    // Cells that may hold a sample q with angle(n, n_q) >= separation (radians).
    void candidates(const double n[3], double separation, Cells& out) const {
        for (std::size_t b = 0; b < bins_.size(); ++b) {
            const double d = std::clamp(dot3(n, bins_[b].axis), -1.0, 1.0);
            // Avoid acos per point and cell except on the angular boundary.
            const double limit = bins_[b].cos_limit;
            out[b] = std::abs(d - limit) <= 1e-12
                ? std::acos(d) + bins_[b].spread >= separation - 1e-9
                : d < limit;
        }
    }

    struct Wall {
        const WallRow* row = nullptr;
        std::size_t bin = 0;
    };

    // `hint` is any sample, or none. A near one saves work and does not change the result.
    Wall nearest(const double q[3], double best2, const Cells& cells,
                 const double normal[3], double cos_sep, const Wall& hint) const {
        // Exact ties go to the earliest cell, then to the lowest sample index.
        // Once a sample is found, the trees also visit samples at its distance.
        Wall best;
        double bound = best2;
        const auto offer = [&](const WallRow& row, double d, std::size_t b) {
            if (d < best2 || (d == best2 && best.row && before(row, b, best))) {
                best2 = d;
                best = {&row, b};
                bound = std::nextafter(d, std::numeric_limits<double>::infinity());
            }
        };
        if (hint.row) {
            const double d = distance2(hint.row->pos, q);
            if (d < best2 && cells[hint.bin] && opposes(hint.row->attr, normal, cos_sep))
                offer(*hint.row, d, hint.bin);
        }
        if (!space_) {
            // Try the closest box first, then the other cells in order.
            std::size_t first = bins_.size();
            double closest = bound;
            for (std::size_t b = 0; b < bins_.size(); ++b) {
                if (!cells[b]) continue;
                const double d = trees_[b]->root_distance2(q);
                if (d < closest) {
                    first = b;
                    closest = d;
                }
            }
            if (first == bins_.size()) return best;
            const auto search = [&](std::size_t b) {
                trees_[b]->nearest(q, bound, normal, cos_sep,
                                   [&](const WallRow& row, double d) { offer(row, d, b); });
            };
            search(first);
            for (std::size_t b = 0; b < bins_.size(); ++b)
                if (b != first && cells[b]) search(b);
            return best;
        }
        space_->nearest(q, bound, normal, cos_sep, [&](const WallRow& row, double d) {
            const std::size_t b = membership_[row.id];
            if (cells[b]) offer(row, d, b);
        });
        return best;
    }

    // Offer the ball every opposing sample inside it. `hint` is any sample, or none, as above.
    void touching(TouchingBall& ball, const Cells& cells, double cos_sep, const Wall& hint) const {
        if (hint.row && cells[hint.bin] && opposes(hint.row->attr, ball.normal, cos_sep))
            ball.offer(*hint.row, hint.bin);
        if (space_)
            return space_->touching(ball, cos_sep, [&](const WallRow& row) {
                const std::size_t b = membership_[row.id];
                if (cells[b]) ball.offer(row, b);
            });
        for (std::size_t b = 0; b < bins_.size(); ++b)
            if (cells[b]) trees_[b]->touching(ball, cos_sep, [&](const WallRow& row) { ball.offer(row, b); });
    }

    // nearest() among the samples that touching() found.
    static Wall nearest_of(const std::vector<TouchingBall::Near>& close, const double q[3], double best2) {
        Wall best;
        for (const auto& sample : close) {
            const double d = distance2(sample.wall->pos, q);
            if (d < best2 || (d == best2 && best.row && before(*sample.wall, sample.bin, best))) {
                best2 = d;
                best = {sample.wall, sample.bin};
            }
        }
        return best;
    }

private:
    static bool before(const WallRow& row, std::size_t bin, const Wall& other) {
        return bin < other.bin || (bin == other.bin && row.id < other.row->id);
    }

    struct Bin {
        double axis[3] = {0, 0, 0};
        double cos_limit = 0.0;
        double spread = 0.0;  // largest angle (radians) from axis to a member normal
    };

    static std::size_t bin_of(const float* n) {
        int axis = 0;
        for (int k = 1; k < 3; ++k)
            if (std::abs(n[k]) > std::abs(n[axis])) axis = k;
        const float m = std::abs(n[axis]);
        if (!(m > 0.0f)) return 0;
        const int face = 2 * axis + (n[axis] < 0.0f ? 1 : 0);
        const auto cell = [&](float c) {
            const int i = static_cast<int>((c / m + 1.0f) * 0.5f * kCells);
            return std::clamp(i, 0, kCells - 1);
        };
        return static_cast<std::size_t>(face * kCells * kCells + cell(n[(axis + 1) % 3]) * kCells +
                                        cell(n[(axis + 2) % 3]));
    }

    std::vector<uint8_t> membership_;  // by sample; only for space_, whose samples are of all bins
    std::optional<PointTree<3>> space_;
    std::vector<Bin> bins_;
    std::vector<std::optional<PointTree<3>>> trees_;
};

// parallel_for over [0, n) in fixed-size chunks. A chunk can carry a State from each index to the next.
template <class State = int, class Fn>
void for_chunks(std::size_t n, const Fn& fn) {
    constexpr std::size_t kChunk = 512;
    const auto chunks = static_cast<int>((n + kChunk - 1) / kChunk);
    chudware::pool::shared().parallel_for(chunks, [&](int c) {
        const std::size_t b = static_cast<std::size_t>(c) * kChunk;
        const std::size_t e = std::min(n, b + kChunk);
        [[maybe_unused]] State state{};
        for (std::size_t i = b; i < e; ++i) {
            if constexpr (std::is_invocable_v<Fn, std::size_t, State&>) fn(i, state);
            else fn(i);
        }
    });
}

ThicknessResult unmeasured(std::size_t queries) {
    ThicknessResult res;
    res.thickness.assign(queries, kNaN);
    res.opposing_cos.assign(queries, kNaN);
    res.opposite.assign(3 * queries, kNaN);
    res.center.assign(3 * queries, kNaN);
    return res;
}

// The samples along a space-filling curve, so that most are followed by a neighbour.
std::vector<uint32_t> spatial_order(const std::vector<float>& pos, const double lo[3], double size) {
    std::vector<uint64_t> keys(pos.size() / 3);
    for_chunks(keys.size(), [&](std::size_t i) {
        uint32_t cell[3];
        for (int k = 0; k < 3; ++k) {
            const double at = (pos[3 * i + k] - lo[k]) / size * 1023.0;
            cell[k] = at > 0.0 ? static_cast<uint32_t>(std::min(at, 1023.0)) : 0u;
        }
        uint64_t key = 0;
        for (int bit = 9; bit >= 0; --bit)
            for (const uint32_t c : cell) key = key << 1 | (c >> bit & 1u);
        keys[i] = key << 32 | i;
    });
    std::sort(keys.begin(), keys.end());
    return {keys.begin(), keys.end()};  // the low half is the sample
}

}  // namespace

namespace {

// A third of the area of a triangle.
double corner_area(const float* a, const float* b, const float* c) {
    double e1[3], e2[3];
    for (int k = 0; k < 3; ++k) {
        e1[k] = static_cast<double>(b[k]) - a[k];
        e2[k] = static_cast<double>(c[k]) - a[k];
    }
    const double cx = e1[1] * e2[2] - e1[2] * e2[1];
    const double cy = e1[2] * e2[0] - e1[0] * e2[2];
    const double cz = e1[0] * e2[1] - e1[1] * e2[0];
    return std::sqrt(cx * cx + cy * cy + cz * cz) / 6.0;
}

}  // namespace

double mesh_area(const ThicknessMesh& mesh) {
    double area = 0.0;
    for (const double a : vertex_areas(mesh)) area += a;
    return area;
}

std::vector<double> vertex_areas(const ThicknessMesh& mesh) {
    std::vector<double> thirds(mesh.n_tris());
    for_chunks(thirds.size(), [&](std::size_t t) {
        const uint32_t* v = &mesh.idx[3 * t];
        thirds[t] = corner_area(&mesh.pos[3 * v[0]], &mesh.pos[3 * v[1]], &mesh.pos[3 * v[2]]);
    });
    std::vector<double> areas(mesh.n_verts(), 0.0);
    for (std::size_t t = 0; t < thirds.size(); ++t)
        for (int k = 0; k < 3; ++k) areas[mesh.idx[3 * t + k]] += thirds[t];
    return areas;
}

namespace {

struct Sample {
    float p[3], n[3];
};

Sample sample(const ThicknessMesh& mesh, uint32_t id) {
    Sample v;
    for (int k = 0; k < 3; ++k) {
        v.p[k] = mesh.pos[3 * id + k];
        v.n[k] = mesh.nrm[3 * id + k];
    }
    return v;
}

uint64_t edge_key(uint32_t a, uint32_t b) {
    return (static_cast<uint64_t>(std::min(a, b)) << 32) | std::max(a, b);
}

double edge_length2(const float* a, const float* b) {
    double sum = 0.0;
    for (int k = 0; k < 3; ++k) {
        const double d = static_cast<double>(b[k]) - a[k];
        sum += d * d;
    }
    return sum;
}

double longest_edge2(const float* a, const float* b, const float* c) {
    return std::max({edge_length2(a, b), edge_length2(b, c), edge_length2(c, a)});
}

std::vector<double> longest_edges2(const ThicknessMesh& mesh) {
    std::vector<double> out(mesh.n_tris());
    for_chunks(out.size(), [&](std::size_t t) {
        const auto* v = &mesh.idx[3 * t];
        out[t] = longest_edge2(&mesh.pos[3 * v[0]], &mesh.pos[3 * v[1]], &mesh.pos[3 * v[2]]);
    });
    return out;
}

int split_edge(const float* a, const float* b, const float* c, double h2) {
    const double ab = edge_length2(a, b), bc = edge_length2(b, c), ca = edge_length2(c, a);
    if (ab <= h2 && bc <= h2 && ca <= h2) return -1;
    if (ab >= bc && ab >= ca) return 0;
    return bc >= ca ? 1 : 2;
}

Sample lifted_midpoint(const Sample& a, const Sample& b) {
    double pa[3], pb[3], na[3], nb[3], nm[3];
    for (int k = 0; k < 3; ++k) {
        pa[k] = a.p[k];
        pb[k] = b.p[k];
        na[k] = a.n[k];
        nb[k] = b.n[k];
        nm[k] = na[k] + nb[k];
    }
    double len = std::sqrt(dot3(nm, nm));
    if (len < 1e-12) {
        for (int k = 0; k < 3; ++k) nm[k] = na[k];
        len = 1.0;
    }
    for (double& c : nm) c /= len;
    double dn[3], dp[3];
    for (int k = 0; k < 3; ++k) {
        dn[k] = nb[k] - na[k];
        dp[k] = pb[k] - pa[k];
    }
    const double lift = dot3(dn, dp) / 8.0;
    Sample m;
    for (int k = 0; k < 3; ++k) {
        m.p[k] = static_cast<float>(0.5 * (pa[k] + pb[k]) + lift * nm[k]);
        m.n[k] = static_cast<float>(nm[k]);
    }
    return m;
}

// A set of edges of a mesh with room for a known number of them. An edge is stored as one of its
// corners in `idx`, in half the memory of its key.
class EdgeSet {
public:
    EdgeSet(const std::vector<uint32_t>& idx, std::size_t capacity)
        : idx_(idx), slots_(capacity + capacity / 2 + 1, kEmpty) {}
    // True when the edge from this corner to the next one was not in the set yet.
    bool insert(std::size_t corner) {
        const uint64_t key = key_of(corner);
        // The upper half of the hash as a fraction of the table.
        auto at = static_cast<std::size_t>(((key * 0x9E3779B97F4A7C15ull) >> 32) * slots_.size() >> 32);
        while (slots_[at] != kEmpty) {
            if (key_of(slots_[at]) == key) return false;
            if (++at == slots_.size()) at = 0;
        }
        slots_[at] = static_cast<uint32_t>(corner);
        return true;
    }

private:
    uint64_t key_of(std::size_t corner) const {
        return edge_key(idx_[corner], idx_[corner % 3 == 2 ? corner - 2 : corner + 1]);
    }
    static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();
    const std::vector<uint32_t>& idx_;
    std::vector<uint32_t> slots_;
};

// Count a trial subdivision depth first without retaining its generated mesh.
// Each shared edge has a single owner. Its halves inherit ownership, and only
// one of the two children owns their new common edge. Once the owners are known
// the triangles count independently, so they are counted at the same time.
std::size_t count_refined(const ThicknessMesh& mesh, const std::vector<double>& longest2,
                          double h, std::size_t limit) {
    if (!(h > 0) || mesh.n_verts() >= limit) return mesh.n_verts();
    const double h2 = h * h;
    const double max_span = h * static_cast<double>(limit);
    struct Trial {
        uint32_t triangle;
        bool own[3];
    };
    std::vector<Trial> trials;
    std::size_t long_triangles = 0;
    for (const double d2 : longest2) {
        // Even a straight chain of 'limit' segments could not span this edge.
        // Skip the recursive trial for extreme aspect ratios or tiny spacings.
        if (d2 > max_span * max_span) return limit;
        long_triangles += d2 > h2;
    }
    trials.reserve(long_triangles);
    EdgeSet seen(mesh.idx, 3 * long_triangles);
    for (std::size_t i = 0; i < mesh.n_tris(); ++i) {
        if (longest2[i] <= h2) continue;
        const auto* v = &mesh.idx[3 * i];
        Trial trial{static_cast<uint32_t>(i), {}};
        for (int k = 0; k < 3; ++k) {
            const uint32_t a = v[k], b = v[(k + 1) % 3];
            trial.own[k] = edge_length2(&mesh.pos[3 * a], &mesh.pos[3 * b]) > h2 &&
                           seen.insert(3 * i + k);
        }
        trials.push_back(trial);
    }
    std::atomic<std::size_t> count{mesh.n_verts()}, visits{0};
    // Also bound work for degenerate or non-manifold faces that share a
    // long edge without owning its many subdivisions.
    const auto spent = [&] { return count.load() >= limit || visits.load() > 4 * limit; };
    constexpr std::size_t kChunk = 16;
    chudware::pool::shared().parallel_for(
        static_cast<int>((trials.size() + kChunk - 1) / kChunk), [&](int chunk) {
            const std::size_t first = static_cast<std::size_t>(chunk) * kChunk;
            const std::size_t last = std::min(trials.size(), first + kChunk);
            for (std::size_t t = first; t < last; ++t) {
                if (spent()) return;
                std::size_t added = 0, visited = 0;
                const auto visit = [&](auto&& self, const Sample& x, const Sample& y,
                                       const Sample& z, bool xy, bool yz, bool zx,
                                       int depth) -> void {
                    if (added >= limit || visited > 4 * limit || depth == 256) return;
                    ++visited;
                    const int k = split_edge(x.p, y.p, z.p, h2);
                    if (k < 0) return;
                    const Sample* v[] = {&x, &y, &z};
                    const bool own[] = {xy, yz, zx};
                    const int j = (k + 1) % 3, l = (k + 2) % 3;
                    if (own[k]) ++added;
                    const auto mid = lifted_midpoint(*v[k], *v[j]);
                    self(self, *v[k], mid, *v[l], own[k], true, own[l], depth + 1);
                    self(self, mid, *v[j], *v[l], own[k], own[j], false, depth + 1);
                };
                const auto* v = &mesh.idx[3 * static_cast<std::size_t>(trials[t].triangle)];
                const bool* own = trials[t].own;
                visit(visit, sample(mesh, v[0]), sample(mesh, v[1]), sample(mesh, v[2]),
                      own[0], own[1], own[2], 0);
                count += added;
                visits += visited;
            }
        });
    return spent() ? limit : count.load();
}

// Refines `mesh` in place and returns how many vertices that takes, 0 for more than `max_vertices`.
// With more than `wanted` the mesh stays as it was. `expected` is the number as far as it is known.
// `passes` gets the number of vertices after each pass over the triangles.
std::size_t refine_limited(ThicknessMesh& mesh, double spacing, std::size_t max_vertices,
                           double wanted, std::size_t expected = 0,
                           std::vector<std::size_t>* passes = nullptr) {
    const std::size_t before = mesh.pos.size();
    for (std::vector<float>* values : {&mesh.pos, &mesh.nrm}) values->reserve(3 * expected);
    const auto give_up = [&] {
        mesh.pos.resize(before);
        mesh.nrm.resize(before);
        return std::size_t{0};
    };
    struct Tri {
        uint32_t v[3];
        uint32_t source;       // the triangle of `mesh` it is a piece of
        bool settled = false;  // short enough: no later pass splits it
    };
    std::vector<Tri> tris, next;  // the pieces, in order; a triangle that is not split stays in `mesh`
    if (spacing > 0.0) {
        // On a manifold a midpoint adds at most two triangles. Repeated or
        // non-manifold faces can share the midpoint many more times, so
        // bound the triangle buffers independently of the vertex guard.
        const auto extra = max_vertices - std::min(max_vertices, mesh.n_verts());
        std::size_t remaining_splits = 2 * std::min(extra, (tris.max_size() - mesh.n_tris()) / 2);
        const double h2 = spacing * spacing;
        std::unordered_map<uint64_t, uint32_t> mids;
        const auto midpoint = [&](uint32_t a, uint32_t b) {
            const auto [it, fresh] = mids.try_emplace(edge_key(a, b), 0u);
            if (!fresh) return it->second;
            const auto m = lifted_midpoint(sample(mesh, a), sample(mesh, b));
            const auto id = static_cast<uint32_t>(mesh.pos.size() / 3);
            for (int k = 0; k < 3; ++k) {
                mesh.pos.push_back(m.p[k]);
                mesh.nrm.push_back(m.n[k]);
            }
            it->second = id;
            return id;
        };
        enum class Step { kept, split, too_many };
        // Midpoints are created only for edges longer than h. A neighbour sharing
        // such an edge necessarily exceeds h too, so no lookup is needed to decide
        // whether to split. Replacing parents in order keeps face runs contiguous.
        const auto split = [&](const uint32_t v[3], uint32_t source) {
            const int k = split_edge(&mesh.pos[3 * v[0]], &mesh.pos[3 * v[1]], &mesh.pos[3 * v[2]], h2);
            if (k < 0) return Step::kept;
            if (!remaining_splits) return Step::too_many;
            --remaining_splits;
            const uint32_t a = v[k], b = v[(k + 1) % 3], c = v[(k + 2) % 3];
            const uint32_t m = midpoint(a, b);
            if (mesh.n_verts() > max_vertices) return Step::too_many;
            next.push_back(Tri{{a, m, c}, source});
            next.push_back(Tri{{m, b, c}, source});
            return Step::split;
        };
        for (std::size_t t = 0; t < mesh.n_tris(); ++t)
            if (split(&mesh.idx[3 * t], static_cast<uint32_t>(t)) == Step::too_many) return give_up();
        bool changed = !next.empty();
        for (int pass = 1; changed; ++pass) {
            tris.swap(next);
            if (passes) passes->push_back(mesh.n_verts());
            if (pass == 256) break;
            changed = false;
            next.clear();
            next.reserve(tris.size() + tris.size() / 2);
            for (const Tri& t : tris) {
                const Step step = t.settled ? Step::kept : split(t.v, t.source);
                if (step == Step::too_many) return give_up();
                if (step == Step::split) {
                    changed = true;
                } else {
                    next.push_back(t);
                    next.back().settled = true;
                }
            }
        }
    }
    const std::size_t count = mesh.n_verts();
    if (static_cast<double>(count) > wanted) {
        give_up();
        return count;
    }
    // Put the pieces in place of their triangles, from the last one on.
    std::size_t from = mesh.n_tris(), split_triangles = 0;
    for (std::size_t i = 0; i < tris.size(); ++i)
        split_triangles += i == 0 || tris[i].source != tris[i - 1].source;
    std::size_t to = from - split_triangles + tris.size();
    mesh.idx.reserve(3 * to);
    mesh.tri_group.reserve(to);
    mesh.idx.resize(3 * to);
    mesh.tri_group.resize(to);
    for (std::size_t piece = tris.size(); piece > 0;) {
        const std::size_t source = tris[piece - 1].source;
        while (from > source + 1) {
            --from, --to;
            std::copy_n(&mesh.idx[3 * from], 3, &mesh.idx[3 * to]);
            mesh.tri_group[to] = mesh.tri_group[from];
        }
        --from;
        const uint32_t group = mesh.tri_group[from];
        for (; piece > 0 && tris[piece - 1].source == source; --piece) {
            --to;
            std::copy_n(tris[piece - 1].v, 3, &mesh.idx[3 * to]);
            mesh.tri_group[to] = group;
        }
    }
    return count;
}

}  // namespace

ThicknessMesh refine_mesh(const ThicknessMesh& mesh, double spacing) {
    ThicknessMesh refined = mesh;
    refine_limited(refined, spacing, std::numeric_limits<uint32_t>::max(),
                   std::numeric_limits<double>::infinity());
    return refined;
}

namespace {

// Refines `mesh` to the requested spacing, or to one that gives a good number of samples, and
// returns it. `mesh` counts and refines; see WholeMesh.
template <class Mesh>
double refine_within_budget(Mesh& mesh, double area, double requested) {
    // Keep the same spacing rule as the materialized trials. A long sliver can
    // generate millions of vertices despite having very little surface area.
    constexpr std::size_t kMaxSamples = 600000;
    const bool auto_spacing = !(requested > 0.0);
    const double target = auto_spacing ? 150000.0 : static_cast<double>(kMaxSamples);
    double h = auto_spacing ? std::sqrt(4.0 * area / target) : requested;
    h = std::max(h, std::sqrt(6.0 * area / (2.0 * kMaxSamples)));
    const std::size_t before = mesh.n_verts();
    const double keep = std::max((auto_spacing ? 1.5 : 1.0) * target,
                                 1.05 * static_cast<double>(before));
    const auto limit = std::max(2 * kMaxSamples, before + before / 20);
    for (int attempt = 0; attempt <= 4; ++attempt) {
        auto count = mesh.count(h, 16 * kMaxSamples);
        if (count == before) return h;
        if (count <= limit && (static_cast<double>(count) <= keep || attempt == 4)) {
            const double wanted = attempt == 4 ? std::numeric_limits<double>::infinity() : keep;
            const auto refined = mesh.refine(h, limit, wanted, count);
            if (refined > 0 && static_cast<double>(refined) <= wanted) return h;
            count = refined > 0 ? refined : limit;
        }
        h *= 1.05 * std::sqrt(static_cast<double>(count) / target);
    }

    // An extreme request may still exceed the hard limit after the retries.
    // Return the input tessellation and report the spacing it actually supports.
    return std::sqrt(mesh.longest2());
}

struct WholeMesh {
    ThicknessMesh& mesh;
    std::vector<double> edges2 = longest_edges2(mesh);

    std::size_t n_verts() const { return mesh.n_verts(); }
    std::size_t count(double h, std::size_t limit) const { return count_refined(mesh, edges2, h, limit); }
    std::size_t refine(double h, std::size_t limit, double wanted, std::size_t expected) {
        return refine_limited(mesh, h, limit, wanted, expected);
    }
    double longest2() const { return edges2.empty() ? 0.0 : *std::max_element(edges2.begin(), edges2.end()); }
};

// A raw mesh as the walls of a measurement. It shares vertices across creases, so each triangle
// offers its own corners, with its own normal: what a ThicknessMesh with three vertices for every
// triangle would hold, but the corners are read from the mesh as they are needed. Only the points
// that refinement adds are stored. No two triangles share an edge, so each refines on its own.
class MeshWalls {
public:
    MeshWalls(std::vector<float> vertices, std::vector<uint32_t> triangles)
        : pos_(std::move(vertices)), idx_(std::move(triangles)) {
        // A vertex with the normal it had in the last triangle blocks nothing new.
        std::vector<uint32_t> last(pos_.size() / 3, std::numeric_limits<uint32_t>::max());
        repeated_.reserve(idx_.size());
        for (std::size_t t = 0; t < n_tris(); ++t) {
            float n[3], m[3];
            if (!normal(t, n)) continue;
            const float* v[3];
            corners(t, v);
            const double third = corner_area(v[0], v[1], v[2]);
            for (int k = 0; k < 3; ++k) {
                uint32_t& before = last[idx_[3 * t + k]];
                repeated_.push_back(before != std::numeric_limits<uint32_t>::max() &&
                                    normal(before, m) && m[0] == n[0] && m[1] == n[1] && m[2] == n[2]);
                before = static_cast<uint32_t>(t);
                area_ += third;
            }
            longest2_ = std::max(longest2_, longest_edge2(v[0], v[1], v[2]));
        }
    }

    double area() const { return area_; }
    double longest2() const { return longest2_; }
    std::size_t n_verts() const { return repeated_.size(); }
    std::size_t n_samples() const {  // with the repeated corners and those that refinement added
        std::size_t n = n_verts();
        for (const Added& part : added_) n += part.pos.size() / 3;
        return n;
    }

    std::size_t count(double h, std::size_t limit) const {
        if (n_verts() >= limit) return n_verts();
        std::atomic<std::size_t> total{n_verts()};
        for_long_triangles(h, [&](std::size_t, ThicknessMesh part) {
            const std::size_t own = part.n_verts();
            total += count_refined(part, longest_edges2(part), h, limit) - own;
        });
        return std::min(total.load(), limit);
    }

    std::size_t refine(double h, std::size_t limit, double wanted, std::size_t) {
        const std::size_t extra = limit - std::min(limit, n_verts());
        std::atomic<std::size_t> added{0}, splits{0};
        std::atomic<bool> failed{false};
        added_.assign(n_chunks(), {});
        for_long_triangles(h, [&](std::size_t chunk, ThicknessMesh part) {
            if (failed) return;
            const std::size_t own = part.n_verts(), before = part.n_tris();
            Added& out = added_[chunk];
            out.passes.push_back(0);
            if (!refine_limited(part, h, own + extra, std::numeric_limits<double>::infinity(), 0, &out.passes)) {
                failed = true;
                return;
            }
            for (std::size_t p = 1; p < out.passes.size(); ++p) out.passes[p] -= own;
            out.pos.assign(part.pos.begin() + 3 * own, part.pos.end());
            out.nrm.assign(part.nrm.begin() + 3 * own, part.nrm.end());
            added += part.n_verts() - own;
            splits += part.n_tris() - before;
            if (added > extra || splits > 2 * extra) failed = true;
        });
        const std::size_t count = failed ? 0 : n_verts() + added;
        if (failed || static_cast<double>(count) > wanted) added_.clear();
        return count;
    }

    // Every wall sample in order: the corners, then what each pass of the refinement added.
    template <class Offer>
    void operator()(const Offer& offer) const {
        std::size_t corner = 0;
        for (std::size_t t = 0; t < n_tris(); ++t) {
            float n[3];
            if (!normal(t, n)) continue;
            const float* v[3];
            corners(t, v);
            for (int k = 0; k < 3; ++k)
                if (!repeated_[corner++]) offer(v[k], n);
        }
        bool more = true;
        for (std::size_t pass = 1; more; ++pass) {
            more = false;
            for (const Added& part : added_) {
                if (pass >= part.passes.size()) continue;
                more = true;
                for (std::size_t i = part.passes[pass - 1]; i < part.passes[pass]; ++i)
                    offer(&part.pos[3 * i], &part.nrm[3 * i]);
            }
        }
    }

    void release() { *this = MeshWalls(); }

private:
    struct Added {
        std::vector<float> pos, nrm;
        std::vector<std::size_t> passes;  // where the points of each pass end
    };
    static constexpr std::size_t kChunk = 4096;

    MeshWalls() = default;
    std::size_t n_tris() const { return idx_.size() / 3; }
    std::size_t n_chunks() const { return (n_tris() + kChunk - 1) / kChunk; }

    void corners(std::size_t t, const float* out[3]) const {
        for (int k = 0; k < 3; ++k) out[k] = &pos_[3 * static_cast<std::size_t>(idx_[3 * t + k])];
    }

    // False for a degenerate triangle, which has no wall to offer.
    bool normal(std::size_t t, float out[3]) const {
        const float* v[3];
        corners(t, v);
        double e1[3], e2[3];
        for (int k = 0; k < 3; ++k) {
            e1[k] = static_cast<double>(v[1][k]) - v[0][k];
            e2[k] = static_cast<double>(v[2][k]) - v[0][k];
        }
        const double c[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                             e1[0] * e2[1] - e1[1] * e2[0]};
        const double len = std::sqrt(dot3(c, c));
        for (int k = 0; k < 3; ++k) out[k] = static_cast<float>(c[k] / len);
        return len > 0.0;
    }

    // fn(chunk, the triangles of that part of the mesh with an edge longer than h)
    template <class Fn>
    void for_long_triangles(double h, const Fn& fn) const {
        const double h2 = h * h;
        chudware::pool::shared().parallel_for(static_cast<int>(n_chunks()), [&](int chunk) {
            const std::size_t first = static_cast<std::size_t>(chunk) * kChunk;
            ThicknessMesh part;
            for (std::size_t t = first; t < std::min(n_tris(), first + kChunk); ++t) {
                const float* v[3];
                float n[3];
                corners(t, v);
                if (!(longest_edge2(v[0], v[1], v[2]) > h2) || !normal(t, n)) continue;
                for (int k = 0; k < 3; ++k) {
                    part.idx.push_back(static_cast<uint32_t>(part.idx.size()));
                    part.pos.insert(part.pos.end(), v[k], v[k] + 3);
                    part.nrm.insert(part.nrm.end(), n, n + 3);
                }
                part.tri_group.push_back(0);
            }
            if (!part.idx.empty()) fn(static_cast<std::size_t>(chunk), std::move(part));
        });
    }

    std::vector<float> pos_;
    std::vector<uint32_t> idx_;
    std::vector<bool> repeated_;  // by corner, without the degenerate triangles
    std::vector<Added> added_;    // by chunk
    double area_ = 0.0, longest2_ = 0.0;
};

struct Bounds {
    double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
    void add(const float* p) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], static_cast<double>(p[k]));
            hi[k] = std::max(hi[k], static_cast<double>(p[k]));
        }
    }
    double diagonal() const {
        return std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                         (hi[2] - lo[2]) * (hi[2] - lo[2]));
    }
};

// `walls` and `read` as for NormalBins, `bounds` around the walls.
template <class Walls, class Read>
ThicknessResult measure(const Walls& walls, const Read& read, Bounds bounds,
                        const std::vector<float>& query_pos, const std::vector<float>& query_nrm,
                        const ThicknessOptions& options);

}  // namespace

ThicknessMesh refine_to_budget(ThicknessMesh base, double requested, double& h) {
    const double area = mesh_area(base);
    WholeMesh mesh{base};
    h = refine_within_budget(mesh, area, requested);
    return base;
}

MeshThickness measure_mesh_thickness(std::vector<float> vertices, std::vector<uint32_t> triangles,
                                     double spacing, const std::vector<float>& query_pos,
                                     const std::vector<float>& query_nrm) {
    MeshThickness out;
    MeshWalls walls(std::move(vertices), std::move(triangles));
    const double h = out.spacing = refine_within_budget(walls, walls.area(), spacing);
    Bounds bounds;
    std::size_t kept = 0;
    walls([&](const float* pos, const float*) {
        bounds.add(pos);
        ++kept;
    });
    out.n_blockers = walls.n_samples();
    // Coverage runs among the query samples, so its reach and tolerance follow their spacing.
    const std::size_t nq = query_pos.size() / 3;
    const double query_spacing = nq ? std::sqrt(walls.area() / static_cast<double>(nq)) : h;
    ThicknessOptions options;
    options.coverage_radius_mm = std::max(10.0 * query_spacing, kept ? 0.1 * bounds.diagonal() : 0.0);
    options.coverage_tolerance_mm = 0.1 * std::max(h, query_spacing);
    if (kept) out.field = measure(walls, [&] { walls.release(); }, bounds, query_pos, query_nrm, options);
    else out.field = unmeasured(nq);
    return out;
}

ThicknessResult measure_wall_thickness(const std::vector<float>& blocker_pos,
                                       const std::vector<float>& blocker_nrm,
                                       const std::vector<float>& query_pos,
                                       const std::vector<float>& query_nrm,
                                       const ThicknessOptions& options) {
    const std::size_t nq = query_pos.size() / 3, walls = blocker_pos.size() / 3;
    if (nq == 0 || walls == 0 || query_nrm.size() < 3 * nq || blocker_nrm.size() / 3 != walls)
        return unmeasured(nq);
    Bounds bounds;
    for (std::size_t i = 0; i < walls; ++i) bounds.add(&blocker_pos[3 * i]);
    return measure([&](const auto& offer) {
        for (std::size_t i = 0; i < walls; ++i) offer(&blocker_pos[3 * i], &blocker_nrm[3 * i]);
    }, [] {}, bounds, query_pos, query_nrm, options);
}

namespace {

template <class Walls, class Read>
ThicknessResult measure(const Walls& walls, const Read& read, Bounds bounds,
                        const std::vector<float>& query_pos, const std::vector<float>& query_nrm,
                        const ThicknessOptions& options) {
    const std::size_t nq = query_pos.size() / 3;
    ThicknessResult res = unmeasured(nq);

    // Starting radius: the diagonal of everything, so every ball starts out enclosing
    // whatever wall it can reach.
    for (std::size_t i = 0; i < nq; ++i) bounds.add(&query_pos[3 * i]);
    const double r0 = std::max(bounds.diagonal(), 1e-6);
    const double separation = options.wall_separation_deg * kPi / 180.0;
    const double cos_sep = std::cos(separation);
    constexpr double kInside = TouchingBall::kInside;

    const std::vector<uint32_t> order = spatial_order(query_pos, bounds.lo, r0);
    std::vector<float> radius(nq, kNaN);
    {
        const NormalBins blockers(walls, separation, read);
        struct Search {
            NormalBins::Wall wall;  // a sample across from the one before
            std::vector<TouchingBall::Near> close;
            int skip = 0;  // the samples around one in a round wall are in it too
        };
        for_chunks<Search>(nq, [&](std::size_t at, Search& last) {
            const std::size_t i = order[at];
            const double p[3] = {query_pos[3 * i], query_pos[3 * i + 1], query_pos[3 * i + 2]};
            double n[3] = {query_nrm[3 * i], query_nrm[3 * i + 1], query_nrm[3 * i + 2]};
            const double nl = std::sqrt(dot3(n, n));
            if (!(nl > 1e-12)) return;
            for (double& c : n) c /= nl;
            NormalBins::Cells cells;
            blockers.candidates(n, separation, cells);
            TouchingBall ball(p, n, r0, last.close);
            if (last.skip > 0) {
                --last.skip;
                ball.give_up();
            } else {
                blockers.touching(ball, cells, cos_sep, last.wall);
                last.wall = {ball.best, ball.best_bin};
                if (ball.reach == 0) last.skip = 7;
            }
            // Rounding must not use up the margins of the ball.
            const bool exact = ball.reach > 1e-6 * (1.0 + std::max({std::abs(p[0]), std::abs(p[1]), std::abs(p[2])}));
            const bool certain = exact && ball.certain();
            // Shrinking ball: shrink to the ball through p and the nearest opposing sample
            // inside, until none is inside.
            double r = certain ? ball.best_radius : r0;
            const WallRow* wall = certain ? ball.best : nullptr;
            for (int it = 0; it < 64 && !certain; ++it) {
                const double c[3] = {p[0] - n[0] * r, p[1] - n[1] * r, p[2] - n[2] * r};
                const double inside2 = r * r * kInside * kInside;
                const NormalBins::Wall found = exact && r <= ball.reach
                    ? blockers.nearest_of(ball.close, c, inside2)
                    : blockers.nearest(c, inside2, cells, n, cos_sep, last.wall);
                if (!found.row) break;
                const float* q = found.row->pos;
                const double d[3] = {p[0] - q[0], p[1] - q[1], p[2] - q[2]};
                const double nd = dot3(n, d);
                if (!(nd > 1e-12)) break;
                const double rn = dot3(d, d) / (2.0 * nd);
                if (!(rn < r)) break;
                r = rn;
                wall = found.row;
            }
            if (!wall) return;
            // The converged sample sits up to half a spacing off the true contact point, which
            // overstates r by ~s^2/2t. The ball tangent to the wall's tangent PLANE at that
            // sample is exact for flat walls and second-order for curved ones.
            const float* q = wall->pos;
            const float* m = wall->attr;
            const double nq_dot = n[0] * m[0] + n[1] * m[1] + n[2] * m[2];
            const double rp = ((q[0] - p[0]) * m[0] + (q[1] - p[1]) * m[1] + (q[2] - p[2]) * m[2]) /
                              (1.0 - nq_dot);
            if (std::isfinite(rp) && rp > 0.5 * r) r = std::min(r, rp);
            radius[i] = static_cast<float>(r);
            res.thickness[i] = static_cast<float>(2.0 * r);
            res.opposing_cos[i] = static_cast<float>(nq_dot);
            for (int k = 0; k < 3; ++k) {
                res.opposite[3 * i + k] = q[k];
                res.center[3 * i + k] = static_cast<float>(p[k] - n[k] * r);
            }
        });
    }

    if (options.coverage_radius_mm <= 0.0) return res;

    // Coverage: a point inside a smaller ball than its own sits in thinner material than
    // its own ball measured (rib tops, pin ends, the faces beside a thin web).
    static constexpr auto none = std::numeric_limits<uint32_t>::max();
    std::vector<uint32_t> cover(nq, none);
    {
        const auto small_ball = [&](float r) { return std::isfinite(r) && r <= options.coverage_radius_mm; };
        std::vector<TreeRow<1>> rows;
        rows.reserve(static_cast<std::size_t>(std::count_if(radius.begin(), radius.end(), small_ball)));
        for (std::size_t i = 0; i < nq; ++i)
            if (small_ball(radius[i]))
                rows.push_back({{res.center[3 * i], res.center[3 * i + 1], res.center[3 * i + 2]},
                                {radius[i]}, static_cast<uint32_t>(i)});
        if (rows.empty()) return res;
        const PointTree<1> balls(std::move(rows));
        const double tol = std::max(options.coverage_tolerance_mm, 0.0);
        struct Last { const TreeRow<1>* ball = nullptr; };
        for_chunks<Last>(nq, [&](std::size_t at, Last& last) {
            const std::size_t i = order[at];
            const double x[3] = {query_pos[3 * i], query_pos[3 * i + 1], query_pos[3 * i + 2]};
            const double best = std::isfinite(radius[i]) ? static_cast<double>(radius[i])
                                                         : std::numeric_limits<double>::infinity();
            if (const auto* ball = balls.covering(x, best, tol, last.ball)) {
                last.ball = ball;
                cover[i] = ball->id;
            }
        });
    }
    // Coverage is not transitive. If B covers C and A covers B, C must
    // still get B's original ball. Reuse the radius buffer to snapshot
    // one component at a time before writing any covered samples.
    if (std::none_of(cover.begin(), cover.end(), [](uint32_t ball) { return ball != none; })) return res;
    std::vector<float> original = std::move(radius);
    const auto apply = [&](std::vector<float>& values, std::size_t stride) {
        for (std::size_t k = 0; k < stride; ++k) {
            for (std::size_t i = 0; i < nq; ++i) original[i] = values[stride * i + k];
            for (std::size_t i = 0; i < nq; ++i)
                if (cover[i] != none) values[stride * i + k] = original[cover[i]];
        }
    };
    apply(res.thickness, 1);
    apply(res.opposing_cos, 1);
    apply(res.opposite, 3);
    apply(res.center, 3);
    return res;
}

}  // namespace

std::vector<ThinRegion> thin_regions(const ThicknessMesh& mesh,
                                     const std::vector<float>& thickness,
                                     const std::vector<double>& areas, double threshold,
                                     double link_mm) {
    return thin_regions(mesh.pos, mesh.idx, mesh.tri_group, thickness, areas, threshold, link_mm);
}

std::vector<ThinRegion> thin_regions(const std::vector<float>& pos,
                                     const std::vector<uint32_t>& idx,
                                     const std::vector<uint32_t>& tri_group,
                                     const std::vector<float>& thickness,
                                     const std::vector<double>& areas, double threshold,
                                     double link_mm) {
    std::vector<uint32_t> thin;
    for (std::size_t v = 0; v < thickness.size(); ++v)
        if (std::isfinite(thickness[v]) && thickness[v] < threshold)
            thin.push_back(static_cast<uint32_t>(v));
    if (thin.empty()) return {};

    constexpr auto unseen = std::numeric_limits<uint32_t>::max();
    std::vector<uint32_t> component(thickness.size(), unseen);
    std::vector<ThinRegion> regions;
    {
        std::vector<TreeRow<0>> rows;
        rows.reserve(thin.size());
        for (const uint32_t v : thin) rows.push_back({v});
        PointTree<> tree(std::move(rows), pos.data());
        const double link2 = link_mm * link_mm;
        std::vector<uint32_t> pending;
        for (const uint32_t v : thin) {
            if (component[v] != unseen) continue;
            const auto id = static_cast<uint32_t>(regions.size());
            ThinRegion r;
            r.min_thickness = std::numeric_limits<float>::infinity();
            for (int k = 0; k < 3; ++k) {
                r.lo[k] = std::numeric_limits<float>::infinity();
                r.hi[k] = -std::numeric_limits<float>::infinity();
            }
            regions.push_back(std::move(r));
            pending.push_back(v);
            while (!pending.empty()) {
                const uint32_t seed = pending.back();
                pending.pop_back();
                component[seed] = id;
                tree.extract_near(seed, link2, pending);
            }
        }
    }

    // Accumulate in vertex order, independent of the flood fill order.
    std::vector<uint32_t> group_of(pos.size() / 3, 0u);
    for (std::size_t t = 0; t < idx.size() / 3; ++t)
        for (int k = 0; k < 3; ++k) group_of[idx[3 * t + k]] = tri_group[t];
    for (const uint32_t v : thin) {
        ThinRegion& r = regions[component[v]];
        if (thickness[v] < r.min_thickness) {
            r.min_thickness = thickness[v];
            r.min_vertex = v;
        }
        const double a = areas[v];
        r.area += a;
        for (int k = 0; k < 3; ++k) {
            const float c = pos[3 * v + k];
            r.centroid[k] += a * c;
            r.lo[k] = std::min(r.lo[k], c);
            r.hi[k] = std::max(r.hi[k], c);
        }
        r.groups.push_back(group_of[v]);
    }
    for (ThinRegion& r : regions) {
        for (int k = 0; k < 3; ++k)
            r.centroid[k] = r.area > 0.0 ? r.centroid[k] / r.area
                                         : 0.5 * (static_cast<double>(r.lo[k]) + r.hi[k]);
        std::sort(r.groups.begin(), r.groups.end());
        r.groups.erase(std::unique(r.groups.begin(), r.groups.end()), r.groups.end());
    }
    std::sort(regions.begin(), regions.end(), [](const ThinRegion& a, const ThinRegion& b) {
        return a.min_thickness < b.min_thickness;
    });
    return regions;
}

}  // namespace chudware::geom
