#include "geom/sweep_triangulate.h"

#include <algorithm>
#include <deque>
#include <iterator>
#include <list>
#include <numeric>
#include <set>

namespace geom {
namespace {

using Point = std::array<double, 2>;

double cross(const Point& a, const Point& b, const Point& c) {
    return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
}

// Hertel and Mehlhorn's sweep, upwards. Between the corners seen so far, the region at the
// sweep line is a row of intervals, each bounded by one edge on either side. The part of an
// interval below the line that has no triangles yet lies above a chain of corners running from
// its left edge to its right one. The chain only bends away from the region, except at the
// corner added last, so that corner is always in view of the next one.
class Sweep {
public:
    explicit Sweep(const std::vector<std::vector<Point>>& rings) {
        for (const auto& ring : rings) {
            const int first = static_cast<int>(pts_.size()), n = static_cast<int>(ring.size());
            double area = 0.0;
            for (int i = 0; i < n; ++i) {
                const Point &p = ring[i], &q = ring[(i + 1) % n];
                area += p[0] * q[1] - q[0] * p[1];
            }
            // the region lies to the left: outer ring counter-clockwise, holes clockwise
            const int step = (area > 0.0) == (first == 0) ? 1 : n - 1;
            for (int i = 0; i < n; ++i) {
                pts_.push_back(ring[i]);
                next_.push_back(first + (i + step) % n);
                prev_.push_back(first + (i + n - step) % n);
            }
        }
    }

    std::vector<uint32_t> run() {
        const int n = static_cast<int>(pts_.size());
        std::vector<int> order(n);
        std::iota(order.begin(), order.end(), 0);
        std::sort(order.begin(), order.end(), [&](int a, int b) { return below(a, b); });
        left_of_.assign(n, intervals_.end());
        right_of_.assign(n, intervals_.end());
        tris_.reserve(3 * static_cast<std::size_t>(n));
        for (const int p : order)
            if (!visit(p)) return {};
        return intervals_.empty() ? std::move(tris_) : std::vector<uint32_t>();
    }

private:
    struct Interval {
        int left, right;        // the edges beside it, each named by the corner it starts from
        int last;               // the corner added last
        std::deque<int> chain;  // left to right
    };
    using Ref = std::list<Interval>::iterator;

    // Edges are named by their starting corner; a left edge runs down, a right edge up.
    struct ByLeftEdge {
        using is_transparent = void;
        const Sweep* sweep;
        // How far left of the (upward) left edge of `in` the corner `p` lies.
        double left_of(const Ref& in, int p) const {
            const auto& pts = sweep->pts_;
            return cross(pts[sweep->next_[in->left]], pts[in->left], pts[p]);
        }
        bool operator()(const Ref& a, const Ref& b) const {
            // compare where the later of the two edges starts
            const int a_low = sweep->next_[a->left], b_low = sweep->next_[b->left];
            return sweep->below(a_low, b_low) ? left_of(a, b_low) < 0.0 : left_of(b, a_low) > 0.0;
        }
        bool operator()(const Ref& a, int p) const { return left_of(a, p) < 0.0; }
        bool operator()(int p, const Ref& b) const { return left_of(b, p) > 0.0; }
    };

    bool below(int a, int b) const {
        const Point &p = pts_[a], &q = pts_[b];
        if (p[1] != q[1]) return p[1] < q[1];
        if (p[0] != q[0]) return p[0] < q[0];
        return a < b;
    }

    void emit(int a, int b, int c) {
        for (const int v : {a, b, c}) tris_.push_back(static_cast<uint32_t>(v));
    }

    void add_right(Interval& in, int p) {
        auto& c = in.chain;
        while (c.size() > 1 && cross(pts_[c[c.size() - 2]], pts_[c.back()], pts_[p]) > 0.0) {
            emit(c[c.size() - 2], c.back(), p);
            c.pop_back();
        }
        c.push_back(p);
        in.last = p;
    }
    void add_left(Interval& in, int p) {
        auto& c = in.chain;
        while (c.size() > 1 && cross(pts_[p], pts_[c[0]], pts_[c[1]]) > 0.0) {
            emit(p, c[0], c[1]);
            c.pop_front();
        }
        c.push_front(p);
        in.last = p;
    }

    bool insert(Interval&& in) {
        intervals_.push_back(std::move(in));
        const Ref ref = std::prev(intervals_.end());
        left_of_[ref->right] = right_of_[ref->left] = ref;
        return by_left_.insert(ref).second;
    }

    bool visit(int p) {
        const int a = prev_[p], b = next_[p];
        const bool from_below = below(a, p), to_below = below(b, p);
        if (!from_below && !to_below) {
            const double turn = cross(pts_[a], pts_[p], pts_[b]);
            if (turn == 0.0) return false;
            if (turn > 0.0) return insert({a, p, p, {p}});  // the region begins here
            // the region splits around the lowest corner of a hole or of a notch
            auto at = by_left_.lower_bound(p);
            if (at == by_left_.begin()) return false;
            Interval& in = **--at;
            if (!(cross(pts_[in.right], pts_[next_[in.right]], pts_[p]) > 0.0)) return false;
            const auto seen = std::find(in.chain.begin(), in.chain.end(), in.last);
            Interval right{a, in.right, p, std::deque<int>(seen, in.chain.end())};
            in.chain.erase(std::next(seen), in.chain.end());
            in.right = p;
            left_of_[p] = *at;
            add_right(in, p);
            add_left(right, p);
            return insert(std::move(right));
        }
        if (from_below && to_below) {
            const Ref left = left_of_[a], right = right_of_[p];
            if (left == intervals_.end() || right == intervals_.end()) return false;
            if (left == right) {  // the region ends here
                for (std::size_t i = 0; i + 1 < left->chain.size(); ++i)
                    emit(left->chain[i], left->chain[i + 1], p);
            } else {  // two intervals join above a hole or a notch
                add_right(*left, p);
                add_left(*right, p);
                left->chain.insert(left->chain.end(), std::next(right->chain.begin()),
                                   right->chain.end());
                left->right = right->right;
                left_of_[left->right] = left;
            }
            by_left_.erase(right);
            intervals_.erase(right);
            return true;
        }
        const Ref in = from_below ? left_of_[a] : right_of_[p];
        if (in == intervals_.end()) return false;
        if (from_below) {
            add_right(*in, p);
            in->right = p;
            left_of_[p] = in;
        } else {
            add_left(*in, p);
            in->left = a;
            right_of_[a] = in;
        }
        return true;
    }

    std::vector<Point> pts_;
    std::vector<int> next_, prev_;
    std::list<Interval> intervals_;
    std::set<Ref, ByLeftEdge> by_left_{ByLeftEdge{this}};
    std::vector<Ref> left_of_, right_of_;  // by edge: the interval on that side of it
    std::vector<uint32_t> tris_;
};

}  // namespace

std::vector<uint32_t> sweep_triangulate(const std::vector<std::vector<Point>>& rings) {
    return Sweep(rings).run();
}

}  // namespace geom
