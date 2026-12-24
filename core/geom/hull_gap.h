// How far apart two shapes surely are, from their convex hulls.
#pragma once

#include <limits>
#include <vector>

#include <Bnd_Box.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <gp_XYZ.hxx>

namespace geom {

// What a shape's convex hull is made of: points, circular arcs, and parts of spheres and tori.
class Hull {
public:
    void add(const gp_XYZ& point, double pad = 0.0) { points_.push_back({point, pad}); }
    // Everything of `other`, widened by at least `pad`.
    void add(const Hull& other, double pad = 0.0);
    // `pieces`: boxes that together hold the edge, for a curve of no simpler kind.
    void add_edge(const TopoDS_Edge& edge, const std::vector<Bnd_Box>& pieces);
    // `edges`: the hulls of the edges of the face, `pad`: how far they may lie off its surface,
    // `box`: a box that holds the face. True when the edges alone would do: every point of a
    // flat, cylindrical, conical or extruded face lies on a line between two points of them.
    bool add_face(const TopoDS_Face& face, const Hull& edges, double pad, const Bnd_Box& box);
    // Whatever was added more than once costs time in every search.
    void remove_repeated();

    // False once something was added whose extent is not known. Such a hull bounds nothing.
    bool known() const { return known_ && !(points_.empty() && arcs_.empty() && patches_.empty()); }
    // Whether the hull holds more than what was added, because of control points or boxes.
    bool loose() const { return loose_; }
    // The point of the hull that lies furthest along `direction`.
    gp_XYZ farthest(const gp_XYZ& direction) const;

private:
    struct Point {
        gp_XYZ at;
        double pad;
    };
    // The angles within acos(`reach`) of the one whose cosine and sine are given.
    struct Angles {
        double cosine = 1.0, sine = 0.0, reach = -2.0;
        static Angles between(double first, double last);
        bool hold(double c, double s) const { return c * cosine + s * sine >= reach; }
    };
    // centre + x cos(t) + y sin(t); its ends are points of the hull.
    struct Arc {
        gp_XYZ centre, x, y;
        Angles angles;
        double pad;
    };
    // Part of a torus, or of a sphere (ring 0).
    struct Patch {
        gp_XYZ centre, x, y, z;
        double ring, radius;
        Angles around, across;
        double pad;
    };
    void add_box(const Bnd_Box& box);
    bool has(const Arc& arc) const;
    // An arc and its ends.
    void add_arc(const gp_XYZ& centre, const gp_XYZ& x, const gp_XYZ& y, double first,
                 double last, double pad);

    std::vector<Point> points_;
    std::vector<Arc> arcs_;
    std::vector<Patch> patches_;
    bool known_ = true;
    bool loose_ = false;
};

struct HullGap {
    double at_least = 0.0;  // no point of one hull is closer than this to one of the other
    double at_most = std::numeric_limits<double>::max();  // the distance of the points below
    gp_XYZ on_a, on_b;      // points of the two hulls
};

// The distance of two known hulls. The search ends when the bounds are within a nanometre or
// so, or as soon as they tell whether the distance reaches `enough`.
HullGap hull_gap(const Hull& a, const Hull& b,
                 double enough = std::numeric_limits<double>::max());

}  // namespace geom
