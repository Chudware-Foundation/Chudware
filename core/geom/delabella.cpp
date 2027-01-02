// DELABELLA - Delaunay triangulation library
// Copyright (C) 2018 GUMIX - Marcin Sokalski
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
//
// Changed for Chudware from the copy in OCCT 7.9.3 (src/BRepMesh/delabella.cpp). The arithmetic
// and the order of every step are the same, and so are the triangles. New are the checks that end
// the work when the hull is no longer closed. OCCT's copy goes on with pointers that were never
// set: it crashes, or follows them in a circle without end. Interfaces nobody here uses are gone.
#include "geom/delabella.h"

#include <algorithm>
#include <cstddef>

namespace geom {
namespace {

struct Norm {
    long double x, y, z;
};

struct Vect {
    double x, y;
    long double z;

    Norm cross(const Vect& v) const {
        Norm n;
        n.x = (long double)y * v.z - (long double)z * v.y;
        n.y = (long double)z * v.x - (long double)x * v.z;
        n.z = (long double)x * v.y - (long double)y * v.x;
        return n;
    }
};

struct Face;

// A point, lifted onto the paraboloid z = x^2 + y^2.
struct Vert {
    int i;
    double x, y;
    Vert* next;  // along the outline of the faces a new point sees
    long double z;
    Face* sew;  // the new face on the outline's edge from here to `next`

    Vect operator-(const Vert& v) const { return {x - v.x, y - v.y, z - v.z}; }
    bool same_place(const Vert& v) const { return x == v.x && y == v.y; }
    bool operator<(const Vert& v) const {
        if (z != v.z) return z < v.z;
        if (y != v.y) return y < v.y;
        if (x != v.x) return x < v.x;
        return i < v.i;
    }
};

// A face of the convex hull of the lifted points. f[k] is the face across from v[k].
struct Face {
    Vert* v[3];
    Face* f[3];
    Face* next;  // in the list of free faces, or of visible ones
    Norm n;

    void span(Vert* a, Vert* b, Vert* c) {
        v[0] = a;
        v[1] = b;
        v[2] = c;
        n = (*v[1] - *v[0]).cross(*v[2] - *v[0]);
    }
    // The face after this one around `p`.
    Face* after(const Vert* p) const {
        return v[0] == p ? f[1] : v[1] == p ? f[2] : v[2] == p ? f[0] : nullptr;
    }
    long double dot(const Vert& p) const {
        const Vect d = p - *v[0];
        return n.x * d.x + n.y * d.y + n.z * d.z;
    }
    bool relink(const Face* from, Face* to) {
        for (Face*& face : f)
            if (face == from) {
                face = to;
                return true;
            }
        return false;
    }
};

Face* take(Face*& free) {
    Face* face = free;
    free = face->next;
    face->next = nullptr;
    return face;
}

bool same_sign(const Norm& a, const Norm& b) {
    const auto both = [](long double p, long double q) { return (p > 0 && q > 0) || (p < 0 && q < 0); };
    return both(a.x, b.x) || both(a.y, b.y) || both(a.z, b.z);
}

}  // namespace

bool delaunay_triangles(const std::vector<double>& xy,
                        const std::function<void(int, int, int)>& triangle) {
    std::vector<Vert> verts(xy.size() / 2);
    for (std::size_t i = 0; i < verts.size(); ++i) {
        Vert& v = verts[i];
        v.i = static_cast<int>(i);
        v.x = xy[2 * i];
        v.y = xy[2 * i + 1];
        v.z = (long double)v.x * v.x + (long double)v.y * v.y;
    }
    std::sort(verts.begin(), verts.end());
    verts.erase(std::unique(verts.begin(), verts.end(),
                            [](const Vert& a, const Vert& b) { return a.same_place(b); }),
                verts.end());
    const int points = static_cast<int>(verts.size());
    if (points < 3) return true;

    Face f{};
    f.span(&verts[0], &verts[1], &verts[2]);
    const bool colinear = f.n.z == 0;
    int i = 3;

    // While the points are in one plane, they grow a flat outline.
    Vert* head = f.v[0];
    Vert* tail = f.v[1];
    Vert* last = f.v[2];
    head->next = tail;
    tail->next = last;
    last->next = head;
    while (i < points && f.dot(verts[i]) == 0) {
        Vert* v = &verts[i];
        const bool on_head = same_sign(f.n, (*v - *last).cross(*head - *last));
        const bool on_tail = same_sign(f.n, (*v - *tail).cross(*last - *tail));
        if (on_head && !on_tail) {
            f.v[1] = last;
            f.v[2] = v;
            last->next = v;
            v->next = head;
            tail = last;
        } else if (on_tail && !on_head) {
            f.v[0] = last;
            f.v[2] = v;
            tail->next = v;
            v->next = last;
            head = last;
        } else {
            return false;
        }
        last = v;
        ++i;
    }
    if (i == points) {
        if (colinear) return true;
        if (points == 3) {
            if (f.n.z < 0)
                triangle(head->i, tail->i, last->i);
            else
                triangle(last->i, tail->i, head->i);
            return true;
        }
        // All on one circle. Take the last point back; it becomes the top of the cone below.
        last = head;
        head = head->next;
        --i;
    }

    std::vector<Face> faces(2 * static_cast<std::size_t>(points) - 4);
    for (std::size_t k = 1; k < faces.size(); ++k) faces[k - 1].next = &faces[k];
    Face* free = faces.data();
    Face* hull = nullptr;  // the face to look from for the next point

    // The first hull is a cone from the outline to the next point, on either side of it.
    {
        Vert* q = &verts[i];
        const int a = f.dot(*q) > 0 ? 0 : 1, b = 1 - a;
        const auto side_on = [&](Vert* p, Vert* n) {
            Face* side = take(free);
            side->span(a == 0 ? p : n, a == 0 ? n : p, q);
            return side;
        };
        Vert* p = last;
        Vert* n = p->next;
        Face* first_side = side_on(p, n);
        hull = first_side;
        p = n;
        n = n->next;
        Face* prev_side = first_side;
        Face* prev_base = nullptr;
        Face* first_base = nullptr;
        do {
            Face* base = take(free);
            base->span(a == 0 ? n : p, a == 0 ? p : n, last);
            Face* side = side_on(p, n);
            side->f[2] = base;
            base->f[2] = side;
            side->f[b] = prev_side;
            prev_side->f[a] = side;
            base->f[a] = prev_base;
            if (prev_base)
                prev_base->f[b] = base;
            else
                first_base = base;
            prev_base = base;
            prev_side = side;
            p = n;
            n = n->next;
        } while (n != last);
        Face* last_side = side_on(p, n);
        last_side->f[b] = prev_side;
        prev_side->f[a] = last_side;
        last_side->f[a] = first_side;
        first_side->f[b] = last_side;
        first_base->f[a] = first_side;
        first_side->f[2] = first_base;
        last_side->f[2] = prev_base;
        prev_base->f[b] = last_side;
        ++i;
    }

    // Every further point removes the faces it sees and joins their outline to itself. In a
    // closed hull those faces are one patch without a point inside, so its outline passes each
    // of its points once and has two edges more than the patch has faces. That is checked for
    // every point: then every pointer followed here was set in this step or in a checked one.
    for (; i < points; ++i) {
        Vert* q = &verts[i];
        const Vert* p = &verts[i - 1];
        Face* seen = hull;
        while (seen->dot(*q) <= 0) {
            seen = seen->after(p);
            if (!seen) return false;
            if (seen != hull) continue;
            // Not around the last point. Look through all faces.
            std::ptrdiff_t at = 2 * static_cast<std::ptrdiff_t>(i) - 4 - 1;
            while (at >= 0 && faces[at].dot(*q) <= 0) --at;
            if (at < 0) return false;
            seen = &faces[at];
            break;
        }

        int removed = 0, added = 0;
        Face* stack = seen;
        seen->next = seen;  // the end of the stack points to itself, so `next` marks what is on it
        while (stack) {
            seen = stack;
            stack = seen->next == seen ? nullptr : seen->next;
            Vert* const v[3] = {seen->v[0], seen->v[1], seen->v[2]};
            Face* const around[3] = {seen->f[0], seen->f[1], seen->f[2]};
            seen->next = free;
            free = seen;
            if (++removed > 2 * i - 4) return false;
            for (int e = 0; e < 3; ++e) {
                Face* n = around[e];
                if (!n || n->next) continue;
                if (n->dot(*q) <= 0) {
                    if (!free) return false;
                    Vert* a = v[(e + 1) % 3];
                    Vert* b = v[(e + 2) % 3];
                    Face* side = take(free);
                    side->span(a, b, q);
                    side->f[2] = n;
                    if (!n->relink(seen, side)) return false;
                    a->sew = side;
                    a->next = b;
                    ++added;
                } else {
                    if (!n->relink(seen, nullptr)) return false;
                    n->next = stack ? stack : n;
                    stack = n;
                }
            }
        }
        if (added != removed + 2) return false;

        hull = &faces[2 * static_cast<std::size_t>(i) - 4 + 1];
        Vert* const entry = hull->v[0];
        Vert* v = entry;
        do {
            Vert* n = v->next;
            v->sew->f[0] = n->sew;
            n->sew->f[1] = v->sew;
            v = n;
        } while (--added > 0 && v != entry);
        if (added != 0 || v != entry) return false;
    }

    for (const Face& face : faces)
        if (face.n.z < 0) triangle(face.v[0]->i, face.v[1]->i, face.v[2]->i);
    return true;
}

}  // namespace geom
