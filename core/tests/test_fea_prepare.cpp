// Prepared-problem seam gates (sim/fea_prepare.h).
//
// prepare_fea_mesh, resolve_boundary_selection, resolve_mechanical_fixtures and
// resolve_mechanical_load_case are what an iterating solver (topology
// optimization) consumes INSTEAD of a study route, so every number a physics
// evaluator will trust is pinned here against closed forms on small inline tet
// meshes — OCCT-free and mesher-free:
//   - exact face areas, outward normals and consistent ∫N dA / ∫N n dA weights
//     (tet4 and straight-sided tet10);
//   - load resultants AND moments equal to the analytic patch integrals, with
//   no
//     force leaking onto a node off the loaded face;
//   - partial-DOF roller fixtures: which combinations leave rigid-body modes
//     free (refused) and which suppress all six;
//   - a planar selection with a face normal does not bleed through a thin plate
//     to the opposite surface, nor onto interior or orphan nodes;
//   - one conforming domain is accepted; disconnected/touching bodies, hanging
//     fragments, contact/interface/bond-gap declarations, malformed arrays and
//     all-zero load cases are refused.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "sim/fea_prepare.h"
#include "sim/fea_run.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using chudware::sim::BoundaryFacet;
using chudware::sim::BoundarySelection;
using chudware::sim::MechanicalFixtureSet;
using chudware::sim::MechanicalLoadVector;
using chudware::sim::PreparedMesh;
using chudware::sim::PrepareMeshOptions;
using nlohmann::json;
using Vec3 = std::array<double, 3>;

namespace {

constexpr double kTol = 1e-11;

// nx*ny*nz cubes of hx*hy*hz mm at `origin`, each split into six Kuhn tets
// around its 0-6 diagonal (conforming across cells; windings deliberately
// mixed).
struct Box {
  std::vector<double> points;
  std::vector<int> tets;
  int nx = 0, ny = 0, nz = 0;
  double lx = 0, ly = 0, lz = 0;
  int node(int i, int j, int k) const {
    return (k * (ny + 1) + j) * (nx + 1) + i;
  }
  std::size_t n_nodes() const { return points.size() / 3; }
};

Box make_box(int nx, int ny, int nz, double hx, double hy, double hz,
             Vec3 origin = {0.0, 0.0, 0.0}) {
  Box b;
  b.nx = nx;
  b.ny = ny;
  b.nz = nz;
  b.lx = nx * hx;
  b.ly = ny * hy;
  b.lz = nz * hz;
  for (int k = 0; k <= nz; ++k)
    for (int j = 0; j <= ny; ++j)
      for (int i = 0; i <= nx; ++i) {
        b.points.push_back(origin[0] + i * hx);
        b.points.push_back(origin[1] + j * hy);
        b.points.push_back(origin[2] + k * hz);
      }
  static constexpr int off[8][3] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0},
                                    {0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}};
  static constexpr int split[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6},
                                      {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
  for (int k = 0; k < nz; ++k)
    for (int j = 0; j < ny; ++j)
      for (int i = 0; i < nx; ++i)
        for (const auto &t : split)
          for (int v : t)
            b.tets.push_back(
                b.node(i + off[v][0], j + off[v][1], k + off[v][2]));
  return b;
}

// Straight-sided tet10 from a tet4 mesh: shared mid-edge nodes appended after
// the corners, local order {0,1}=4 {1,2}=5 {2,0}=6 {3,0}=7 {3,2}=8 {3,1}=9.
struct Tet10 {
  std::vector<double> points;
  std::vector<int> tets;
  std::size_t corner_count = 0;
};

Tet10 to_tet10(const Box &b) {
  Tet10 out;
  out.points = b.points;
  out.corner_count = b.n_nodes();
  std::map<std::pair<int, int>, int> mids;
  auto mid = [&](int a, int c) {
    const auto key = std::minmax(a, c);
    const auto it = mids.find(key);
    if (it != mids.end())
      return it->second;
    const int id = static_cast<int>(out.points.size() / 3);
    for (int d = 0; d < 3; ++d)
      out.points.push_back(0.5 *
                           (b.points[static_cast<std::size_t>(a) * 3 + d] +
                            b.points[static_cast<std::size_t>(c) * 3 + d]));
    mids.emplace(key, id);
    return id;
  };
  static constexpr int edges[6][2] = {{0, 1}, {1, 2}, {2, 0},
                                      {3, 0}, {3, 2}, {3, 1}};
  for (std::size_t e = 0; e < b.tets.size(); e += 4) {
    const int *t = &b.tets[e];
    for (int i = 0; i < 4; ++i)
      out.tets.push_back(t[i]);
    for (const auto &edge : edges)
      out.tets.push_back(mid(t[edge[0]], t[edge[1]]));
  }
  return out;
}

json inline_study(const std::vector<double> &points,
                  const std::vector<int> &tets, int nodes_per_elem = 4) {
  return json{
      {"points", points}, {"tets", tets}, {"nodes_per_elem", nodes_per_elem}};
}

json box_study(const Box &b) { return inline_study(b.points, b.tets); }

// Concatenate two boxes WITHOUT sharing any node ids.
json two_body_study(const Box &a, const Box &b) {
  std::vector<double> points = a.points;
  points.insert(points.end(), b.points.begin(), b.points.end());
  std::vector<int> tets = a.tets;
  const int shift = static_cast<int>(a.n_nodes());
  for (int id : b.tets)
    tets.push_back(id + shift);
  return inline_study(points, tets);
}

std::shared_ptr<const PreparedMesh> prepare(const json &study) {
  std::string error = "stale";
  auto mesh = chudware::sim::prepare_fea_mesh(study, error);
  REQUIRE_MESSAGE(mesh, error);
  CHECK(error.empty());
  return mesh;
}

void check_prepare_refused(const json &study,
                           const PrepareMeshOptions &options = {}) {
  std::string error;
  auto mesh = chudware::sim::prepare_fea_mesh(study, error, options);
  CHECK_FALSE(mesh);
  CHECK_FALSE(error.empty());
}

// The planar face `axis == value` of the box b, as doc_face_points emits it:
// the face's corner samples, an in-plane reach covering the whole face, its
// unit outward normal and a perpendicular tolerance below one element layer.
json plane_faceset(const Box &b, int axis, double value,
                   double perp_tol = 0.05) {
  const double extent[3] = {b.lx, b.ly, b.lz};
  const int u = (axis + 1) % 3, v = (axis + 2) % 3;
  json points = json::array();
  for (double su : {0.0, extent[u]})
    for (double sv : {0.0, extent[v]}) {
      double p[3];
      p[axis] = value;
      p[u] = su;
      p[v] = sv;
      points.push_back({p[0], p[1], p[2]});
    }
  json normal = {0.0, 0.0, 0.0};
  normal[static_cast<std::size_t>(axis)] = value > 0.0 ? 1.0 : -1.0;
  return json{{"points", points},
              {"tol_mm", std::hypot(extent[u], extent[v])},
              {"face_normal", normal},
              {"perp_tol_mm", perp_tol}};
}

// Pure-Euclidean point picks (no face normal) at the given coordinates.
json point_faceset(const std::vector<Vec3> &samples, double tol = 0.01) {
  json points = json::array();
  for (const auto &p : samples)
    points.push_back({p[0], p[1], p[2]});
  return json{{"points", points}, {"tol_mm", tol}};
}

Vec3 coord(const std::vector<double> &points, int node) {
  const std::size_t i = static_cast<std::size_t>(node) * 3;
  return {points[i], points[i + 1], points[i + 2]};
}

Vec3 cross(const Vec3 &a, const Vec3 &b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
          a[0] * b[1] - a[1] * b[0]};
}

Vec3 moment_about_origin(const std::vector<double> &points,
                         const std::vector<double> &forces) {
  Vec3 m{0.0, 0.0, 0.0};
  for (std::size_t n = 0; n < points.size() / 3; ++n) {
    const Vec3 f{forces[n * 3], forces[n * 3 + 1], forces[n * 3 + 2]};
    const Vec3 r = coord(points, static_cast<int>(n));
    const Vec3 rf = cross(r, f);
    for (int c = 0; c < 3; ++c)
      m[c] += rf[c];
  }
  return m;
}

void check_vec(const Vec3 &actual, const Vec3 &expected, double tol = kTol) {
  for (int c = 0; c < 3; ++c) {
    INFO("component " << c << ": " << actual[c] << " vs " << expected[c]);
    CHECK(std::abs(actual[c] - expected[c]) <=
          tol * (1.0 + std::abs(expected[c])));
  }
}

// Facet-level invariants every consumer relies on.
void check_flat_facets(const BoundarySelection &sel, const Vec3 &outward) {
  double area = 0.0;
  for (const BoundaryFacet &f : sel.facets) {
    check_vec(f.normal, outward);
    double w = 0.0;
    Vec3 nw{0.0, 0.0, 0.0};
    for (int i = 0; i < f.node_count; ++i) {
      CHECK(std::binary_search(sel.nodes.begin(), sel.nodes.end(),
                               f.nodes[static_cast<std::size_t>(i)]));
      w += f.weights[i];
      for (int c = 0; c < 3; ++c)
        nw[c] += f.normal_weights[i][c];
    }
    CHECK(w == doctest::Approx(f.area_mm2).epsilon(1e-12));
    check_vec(nw, {outward[0] * f.area_mm2, outward[1] * f.area_mm2,
                   outward[2] * f.area_mm2});
    area += f.area_mm2;
  }
  CHECK(area == doctest::Approx(sel.area_mm2).epsilon(1e-12));
  double node_area = 0.0;
  for (double a : sel.node_area_mm2)
    node_area += a;
  CHECK(node_area == doctest::Approx(sel.area_mm2).epsilon(1e-12));
}

} // namespace

// ── prepare_fea_mesh ─────────────────────────────────────────────────────────

TEST_CASE("prepare: one conforming tet4 box is a single referenced domain") {
  const Box b = make_box(3, 2, 2, 1.0, 1.5, 0.5);
  const auto mesh = prepare(box_study(b));
  CHECK(mesh->n_nodes() == b.n_nodes());
  CHECK(mesh->n_elems() == static_cast<std::size_t>(6 * 3 * 2 * 2));
  CHECK(mesh->connected_components == 1);
  CHECK(mesh->unreferenced_nodes == 0);
  CHECK(std::all_of(mesh->referenced.begin(), mesh->referenced.end(),
                    [](std::uint8_t r) { return r == 1; }));
}

TEST_CASE("prepare: refuse two cells on the same side of an interior face") {
  Box b;
  b.points = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, .25, .25, .5};
  b.tets = {0, 1, 2, 3, 0, 1, 2, 4};
  const Tet10 quadratic = to_tet10(b);
  for (const json &study :
       {box_study(b), inline_study(quadratic.points, quadratic.tets, 10)}) {
    std::string error;
    CHECK_FALSE(chudware::sim::prepare_fea_mesh(study, error));
    CHECK(error.find("overlapping tetrahedra") != std::string::npos);
  }
}

TEST_CASE("prepare: an orphan node is eliminated, never selected or loaded") {
  Box b = make_box(1, 1, 1, 1.0, 1.0, 1.0);
  // Lies exactly ON the top face plane, inside the face: a pure geometric
  // match.
  b.points.insert(b.points.end(), {0.5, 0.5, 1.0});
  const int orphan = static_cast<int>(b.n_nodes()) - 1;
  const auto mesh = prepare(box_study(b));
  CHECK(mesh->connected_components == 1);
  CHECK(mesh->unreferenced_nodes == 1);
  CHECK(mesh->referenced[static_cast<std::size_t>(orphan)] == 0);

  const json top = plane_faceset(b, 2, 1.0);
  BoundarySelection sel;
  std::string error;
  REQUIRE_MESSAGE(
      chudware::sim::resolve_boundary_selection(top, *mesh, "top", sel, error),
      error);
  CHECK(sel.nodes == std::vector<int>{b.node(0, 0, 1), b.node(1, 0, 1),
                                      b.node(0, 1, 1), b.node(1, 1, 1)});
  CHECK(sel.area_mm2 == doctest::Approx(1.0).epsilon(1e-12));

  MechanicalFixtureSet fixtures;
  REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_fixtures(
                      json::array({top}), *mesh, fixtures, error),
                  error);
  CHECK(fixtures.fixed_dof[static_cast<std::size_t>(orphan) * 3 + 2] == 0);
  CHECK(fixtures.fixed_nodes == sel.nodes);

  MechanicalLoadVector loads;
  REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_load_case(
                      json::array({{{"faces", top},
                                    {"type", "force"},
                                    {"vector", {0.0, 0.0, -8.0}}}}),
                      *mesh, loads, error),
                  error);
  for (int c = 0; c < 3; ++c)
    CHECK(loads.forces[static_cast<std::size_t>(orphan) * 3 + c] == 0.0);
  // Each of the two half-area triangles carries 4 N. The two ends of
  // their shared diagonal each receive a third of both triangles' loads.
  for (int n : sel.nodes) {
    const bool shared = n == b.node(0, 0, 1) || n == b.node(1, 1, 1);
    const auto offset = static_cast<std::size_t>(n) * 3;
    CHECK(loads.forces[offset] == 0.0);
    CHECK(loads.forces[offset + 1] == 0.0);
    CHECK(loads.forces[offset + 2] ==
          doctest::Approx(shared ? -8.0 / 3.0 : -4.0 / 3.0));
  }
  check_vec(loads.resultant_n, {0.0, 0.0, -8.0});
}

TEST_CASE("prepare: disconnected and merely touching bodies are refused") {
  const Box a = make_box(1, 1, 1, 1.0, 1.0, 1.0);
  SUBCASE("separated by a gap") {
    const Box b = make_box(1, 1, 1, 1.0, 1.0, 1.0, {2.0, 0.0, 0.0});
    check_prepare_refused(two_body_study(a, b));
  }
  SUBCASE("coincident faces without shared nodes are not silently glued") {
    const Box b = make_box(1, 1, 1, 1.0, 1.0, 1.0, {1.0, 0.0, 0.0});
    check_prepare_refused(two_body_study(a, b));
  }
  SUBCASE("three islands are refused") {
    const Box b = make_box(1, 1, 1, 1.0, 1.0, 1.0, {3.0, 0.0, 0.0});
    const Box c = make_box(1, 1, 1, 1.0, 1.0, 1.0, {6.0, 0.0, 0.0});
    json study = two_body_study(a, b);
    std::vector<double> points = study["points"].get<std::vector<double>>();
    std::vector<int> tets = study["tets"].get<std::vector<int>>();
    const int shift = static_cast<int>(points.size() / 3);
    points.insert(points.end(), c.points.begin(), c.points.end());
    for (int id : c.tets)
      tets.push_back(id + shift);
    check_prepare_refused(inline_study(points, tets));
  }
}

TEST_CASE(
    "prepare: a fragment hanging from one corner is a refused mechanism") {
  Box b = make_box(1, 1, 1, 1.0, 1.0, 1.0);
  const int hinge = b.node(1, 1, 1);
  const int first = static_cast<int>(b.n_nodes());
  b.points.insert(b.points.end(),
                  {2.0, 1.0, 1.0, 1.0, 2.0, 1.0, 1.0, 1.0, 2.0});
  b.tets.insert(b.tets.end(), {hinge, first, first + 1, first + 2});
  // Node-connected (one component), yet the flap rotates about its hinge
  // freely.
  check_prepare_refused(box_study(b));
}

TEST_CASE("prepare: contact, interfaces and bond gaps are refused, not "
          "approximated") {
  const Box b = make_box(1, 1, 1, 1.0, 1.0, 1.0);
  PrepareMeshOptions topology;
  topology.context = "topology";
  for (const json &block :
       {json{{"contact", json::object()}},
        json{{"contact", {{"enabled", true}}}},
        json{{"interfaces", json::object()}}, json{{"bond_gap_mm", 0.05}}}) {
    json study = box_study(b);
    study.update(block);
    INFO(block.dump());
    check_prepare_refused(study, topology);
  }
  // An explicitly disabled contact block and a zero bond gap declare nothing.
  for (const json &block :
       {json{{"contact", {{"enabled", false}}}}, json{{"bond_gap_mm", 0.0}}}) {
    json study = box_study(b);
    study.update(block);
    INFO(block.dump());
    CHECK(prepare(study)->connected_components == 1);
  }
}

TEST_CASE("prepare: malformed inline arrays are refused before any traversal") {
  const Box b = make_box(1, 1, 1, 1.0, 1.0, 1.0);
  check_prepare_refused(json::object());
  check_prepare_refused(json::array());
  {
    json study = box_study(b);
    study["points"].push_back(0.0);
    check_prepare_refused(study);
  }
  {
    json study = box_study(b);
    study["points"][4] = std::numeric_limits<double>::quiet_NaN();
    check_prepare_refused(study);
  }
  {
    json study = box_study(b);
    study["nodes_per_elem"] = 6;
    check_prepare_refused(study);
  }
  {
    json study = box_study(b);
    study["nodes_per_elem"] = "4";
    check_prepare_refused(study);
  }
  {
    json study = box_study(b);
    study["tets"].push_back(0);
    check_prepare_refused(study);
  }
  {
    json study = box_study(b);
    study["tets"][3] = static_cast<int>(b.n_nodes());
    check_prepare_refused(study);
  }
  {
    json study = box_study(b);
    study["tets"][0] = -1;
    check_prepare_refused(study);
  }
}

// ── resolve_boundary_selection ───────────────────────────────────────────────

TEST_CASE("selection: tet4 faces carry exact area and outward normals") {
  const Box b = make_box(3, 2, 2, 1.0, 1.5, 0.5); // 3 x 3 x 1 mm
  const auto mesh = prepare(box_study(b));
  struct Face {
    int axis;
    double value;
    Vec3 outward;
    double area;
    int cells;
  };
  const Face faces[] = {
      {2, b.lz, {0, 0, 1}, b.lx * b.ly, b.nx * b.ny},
      {2, 0.0, {0, 0, -1}, b.lx * b.ly, b.nx * b.ny},
      {0, b.lx, {1, 0, 0}, b.ly * b.lz, b.ny * b.nz},
      {0, 0.0, {-1, 0, 0}, b.ly * b.lz, b.ny * b.nz},
      {1, b.ly, {0, 1, 0}, b.lx * b.lz, b.nx * b.nz},
      {1, 0.0, {0, -1, 0}, b.lx * b.lz, b.nx * b.nz},
  };
  for (const Face &face : faces) {
    INFO("axis " << face.axis << " = " << face.value);
    BoundarySelection sel;
    std::string error;
    REQUIRE_MESSAGE(
        chudware::sim::resolve_boundary_selection(
            plane_faceset(b, face.axis, face.value), *mesh, "face", sel, error),
        error);
    CHECK(sel.area_mm2 == doctest::Approx(face.area).epsilon(1e-12));
    CHECK(sel.facets.size() == static_cast<std::size_t>(2 * face.cells));
    CHECK(std::is_sorted(sel.nodes.begin(), sel.nodes.end()));
    for (int n : sel.nodes)
      CHECK(coord(b.points, n)[static_cast<std::size_t>(face.axis)] ==
            face.value);
    for (const BoundaryFacet &f : sel.facets) {
      CHECK(f.node_count == 3);
      CHECK(f.element >= 0);
      CHECK(f.face >= 0);
      CHECK(f.face < 4);
    }
    check_flat_facets(sel, face.outward);
  }
}

TEST_CASE("selection: a short cylindrical patch stops at both axial and angular limits") {
  // Wrap a regular grid around the z axis. Load only the middle 90 degrees
  // and 2 mm of a 180 degree, 4 mm high outer wall. A proximity ball small
  // enough to exclude the adjacent axial strip misses most of this arc.
  const double pi = std::acos(-1.0);
  Box b = make_box(1, 8, 4, 2., pi / 8, 1., {28., -pi / 2, -1.});
  for (std::size_t k = 0; k < b.points.size(); k += 3) {
    const double r = b.points[k], a = b.points[k + 1];
    b.points[k] = r * std::cos(a);
    b.points[k + 1] = r * std::sin(a);
  }
  const auto mesh = prepare(box_study(b));
  const json trim{{"axial_mm", {0., 2.}}, {"mid_radial", {1., 0., 0.}},
                  {"half_angle_rad", pi / 4}};
  json wall{{"points", {{30., 0., 1.}}}, {"tol_mm", .5},
            {"surface", {{"type", "cylinder"}, {"radius", 30.},
                         {"origin", {0., 0., 0.}}, {"axis", {0., 0., 1.}},
                         {"cylinder_trim", trim}}}};
  BoundarySelection sel;
  std::string error;
  REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(
                      wall, *mesh, "patch", sel, error), error);
  std::vector<int> expected;
  for (int k = 1; k <= 3; ++k)
    for (int j = 2; j <= 6; ++j) expected.push_back(b.node(1, j, k));
  CHECK(sel.nodes == expected);
  CHECK(sel.facets.size() == 16);
  MechanicalLoadVector out;
  const json loads = json::array(
      {{{"faces", wall}, {"type", "pressure"}, {"magnitude", 3.}}});
  REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_load_case(
                      loads, *mesh, out, error), error);
  check_vec(out.resultant_n, {-3. * 2. * 60. * std::sin(pi / 4), 0., 0.});

  for (const auto &bad : {json{{"axial_mm", {2., 0.}}},
                          json{{"mid_radial", {0., 0., 1.}}},
                          json{{"half_angle_rad", 4.}}}) {
    auto broken = wall;
    broken["surface"]["cylinder_trim"].update(bad);
    CHECK_FALSE(chudware::sim::resolve_boundary_selection(
        broken, *mesh, "bad", sel, error));
    CHECK(error.find("cylinder_trim") != std::string::npos);
  }
}

TEST_CASE("selection: a thin-plate face never bleeds to the opposite surface") {
  // 4 x 3 x 0.5 mm plate, one element through the thickness: every node is on
  // the skin, and the face's in-plane reach (5 mm) is ten times the thickness.
  const Box b = make_box(4, 3, 1, 1.0, 1.0, 0.5);
  const auto mesh = prepare(box_study(b));
  const json top = plane_faceset(b, 2, b.lz, 0.1);
  BoundarySelection sel;
  std::string error;
  REQUIRE_MESSAGE(
      chudware::sim::resolve_boundary_selection(top, *mesh, "top", sel, error),
      error);
  CHECK(sel.nodes.size() == static_cast<std::size_t>((b.nx + 1) * (b.ny + 1)));
  for (int n : sel.nodes)
    CHECK(coord(b.points, n)[2] == b.lz);
  CHECK(sel.area_mm2 == doctest::Approx(12.0).epsilon(1e-12));
  check_flat_facets(sel, {0.0, 0.0, 1.0});

  // Control: the same reach WITHOUT the face normal is a Euclidean ball that
  // swallows the whole skin — top, bottom and all four sides (31 mm²).
  json legacy = top;
  legacy.erase("face_normal");
  legacy.erase("perp_tol_mm");
  BoundarySelection everything;
  REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(
                      legacy, *mesh, "legacy", everything, error),
                  error);
  CHECK(everything.nodes.size() == b.n_nodes());
  CHECK(everything.area_mm2 ==
        doctest::Approx(2 * 12.0 + 2 * 2.0 + 2 * 1.5).epsilon(1e-12));

  // The normal-filtered pressure deposits exactly −p·A·ẑ, only on top nodes.
  MechanicalLoadVector loads;
  REQUIRE_MESSAGE(
      chudware::sim::resolve_mechanical_load_case(
          json::array(
              {{{"faces", top}, {"type", "pressure"}, {"magnitude", 2.0}}}),
          *mesh, loads, error),
      error);
  check_vec(loads.resultant_n, {0.0, 0.0, -24.0});
  check_vec(moment_about_origin(mesh->points, loads.forces),
            cross({2.0, 1.5, 0.5}, {0.0, 0.0, -24.0}));
  for (int n = 0; n < static_cast<int>(b.n_nodes()); ++n)
    if (coord(b.points, n)[2] != b.lz)
      for (int c = 0; c < 3; ++c)
        CHECK(loads.forces[static_cast<std::size_t>(n) * 3 + c] == 0.0);
}

TEST_CASE(
    "selection: interior nodes and edge/point picks hold no traction face") {
  const Box b = make_box(2, 2, 2, 1.0, 1.0, 1.0);
  const auto mesh = prepare(box_study(b));
  BoundarySelection sel;
  std::string error;

  // The only interior node: geometrically matched, but not on the skin.
  CHECK_FALSE(chudware::sim::resolve_boundary_selection(
      point_faceset({{1.0, 1.0, 1.0}}), *mesh, "core", sel, error));
  CHECK_FALSE(error.empty());

  // A straight edge: a valid nodal (Dirichlet) set with no complete facet.
  REQUIRE_MESSAGE(
      chudware::sim::resolve_boundary_selection(
          point_faceset({{0.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 2.0, 0.0}}),
          *mesh, "edge", sel, error),
      error);
  CHECK(sel.nodes ==
        std::vector<int>{b.node(0, 0, 0), b.node(0, 1, 0), b.node(0, 2, 0)});
  CHECK(sel.facets.empty());
  CHECK(sel.area_mm2 == 0.0);
  CHECK(sel.node_area_mm2 == std::vector<double>(3, 0.0));

  // A single corner.
  REQUIRE_MESSAGE(
      chudware::sim::resolve_boundary_selection(
          point_faceset({{2.0, 2.0, 2.0}}), *mesh, "corner", sel, error),
      error);
  CHECK(sel.nodes == std::vector<int>{b.node(2, 2, 2)});
  CHECK(sel.facets.empty());

  // Malformed facesets.
  CHECK_FALSE(chudware::sim::resolve_boundary_selection(json::array(), *mesh,
                                                        "bad", sel, error));
  CHECK_FALSE(error.empty());
  CHECK_FALSE(chudware::sim::resolve_boundary_selection(
      json{{"tol_mm", 1.0}}, *mesh, "bad", sel, error));
  CHECK_FALSE(error.empty());
  json no_reach = point_faceset({{0.0, 0.0, 0.0}});
  no_reach["tol_mm"] = 0.0;
  CHECK_FALSE(chudware::sim::resolve_boundary_selection(no_reach, *mesh, "bad",
                                                        sel, error));
  CHECK_FALSE(error.empty());
}

TEST_CASE("selection: the reach the app sends takes the face and nothing beside it") {
  // doc_face_points always sends perp_tol_mm = 1.5. Every node of both meshes near the
  // face is inside that: the sides beside a bar's end, the far side of a 0.5 mm sheet.
  const Box plate = make_box(4, 3, 1, 1.0, 1.0, 0.5);
  const Box bar = make_box(10, 2, 2, 0.6, 0.6, 0.6);
  struct Case {
    const Box &box;
    int axis;
    double value;
  };
  for (const Case &c : {Case{plate, 2, plate.lz}, Case{plate, 2, 0.0},
                        Case{bar, 0, 0.0}, Case{bar, 0, bar.lx}}) {
    INFO("axis " << c.axis << " = " << c.value);
    const Tet10 t = to_tet10(c.box);
    const auto mesh = prepare(inline_study(t.points, t.tets, 10));
    const json face = plane_faceset(c.box, c.axis, c.value, 1.5);
    BoundarySelection sel;
    std::string error;
    // Alone, and inside the compound a query matching several faces becomes.
    for (const json &selector : {face, json{{"facesets", json::array({face})}}}) {
      REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(
                          selector, *mesh, "face", sel, error),
                      error);
      std::size_t on_face = 0;
      for (std::size_t n = 0; n < t.points.size() / 3; ++n)
        on_face += std::abs(t.points[n * 3 + c.axis] - c.value) < 1e-9;
      CHECK(sel.nodes.size() == on_face);
      for (int n : sel.nodes)
        CHECK(coord(t.points, n)[static_cast<std::size_t>(c.axis)] ==
              doctest::Approx(c.value));
    }
  }
}

TEST_CASE("selection: large block with sparse and dense face ownership") {
  constexpr int n = 26;
  auto box = make_box(n, n, n, 1., 1., 1.);
  PreparedMesh mesh;
  mesh.points = std::move(box.points);
  mesh.tets = std::move(box.tets);
  const auto plane = [&](int axis, double offset) {
    Vec3 point{}, normal{};
    point[axis] = offset;
    normal[axis] = 1.;
    auto fs = point_faceset({point}, 2. * n);
    fs["face_normal"] = normal;
    fs["perp_tol_mm"] = 0.09;
    return fs;
  };
  const auto check = [&](const json &fs, std::size_t nodes, std::size_t sides) {
    for (int i = 0; i < 2; ++i) {
      BoundarySelection sel;
      std::string error;
      REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(
                          fs, mesh, "block", sel, error), error);
      CHECK(sel.nodes.size() == nodes);
      CHECK(sel.facets.size() == sides * 2 * n * n);
      CHECK(sel.area_mm2 == doctest::Approx(double(sides * n * n)));
    }
  };
  SUBCASE("corner") { check(point_faceset({{0., 0., 0.}}, 0.1), 1, 0); }
  SUBCASE("one side") { check(plane(0, 0.), (n + 1) * (n + 1), 1); }
  SUBCASE("three sides") {
    check({{"facesets", {plane(0, 0.), plane(1, n), plane(2, 0.)}}},
          3 * n * (n + 1) + 1, 3);
  }
  SUBCASE("all sides") {
    check(point_faceset({{0., 0., 0.}}, 2. * n), 6 * n * n + 2, 6);
  }
}

TEST_CASE("selection: planar grids include the full perpendicular reach") {
  const std::vector<double> points{0., 0., 0., 0., 0., 1., 0., 0., 1.6,
                                   0., 0.11, 1.};
  const double normal[] = {0., 0., 1.};
  // Both the direct and indexed paths must allow an offset of 1 mm in Z
  // with an independent 0.1 mm in-plane tolerance.
  for (int count : {1, 9}) {
    std::vector<double> samples;
    for (int i = 0; i < count; ++i)
      samples.insert(samples.end(), {double(i), 0., 0.});
    const auto ids = chudware::sim::nodes_in_faceset(points, samples, 0.1,
                                                    normal, 1.5);
    const std::vector<int> expected{0, 1};
    CHECK(ids == expected);
  }
}

TEST_CASE("selection: indexed and direct tests agree at a tolerance boundary") {
  // Scaling by 10 can put the first sample in cell 1 and its match in 3.
  const double start = std::nextafter(0.2, 0.0);
  const std::vector<double> points{0.3, 0., 0., std::nextafter(0.3, 1.0), 0., 0.};
  const std::vector<int> expected{0};
  for (int count : {1, 9}) {
    std::vector<double> samples{start, 0., 0.};
    for (int i = 1; i < count; ++i)
      samples.insert(samples.end(), {double(i), 0., 0.});
    CHECK(chudware::sim::nodes_in_faceset(points, samples, 0.1) == expected);
  }

  // Projecting the node and a distant sample separately loses several
  // digits. The local pairwise offset is exactly at the perpendicular limit.
  const double normal[] = {0.6, -0.8, 0.};
  const std::vector<double> samples{0., 0., 0., 4e8, 3e8, 0.};
  const std::vector<double> nodes{4e8 + 0.25, 3e8, 0., 4e8 + 0.251, 3e8, 0.};
  CHECK(chudware::sim::nodes_in_faceset(nodes, samples, 0.21, normal, 0.15) == expected);
}

TEST_CASE("selection: small grid cells and large signed coordinates") {
  for (double origin : {200., -200., 2e10, -2e10}) {
    CAPTURE(origin);
    std::vector<double> samples;
    for (int i = 0; i < 12; ++i)
      samples.insert(samples.end(), {origin + i, 0., 0.});
    const std::vector<double> points{origin, 0., 0., origin, 0.01, 0.};
    const std::vector<int> expected{0};
    CHECK(chudware::sim::nodes_in_faceset(points, samples, 1e-9) == expected);
    chudware::sim::FacesetSurface sphere;
    sphere.kind = chudware::sim::FacesetSurface::kSphere;
    sphere.r1 = std::abs(origin);
    CHECK(chudware::sim::nodes_in_faceset_surface(points, samples, 1e-9,
                                                  sphere, 1e-8) == expected);
  }
}

TEST_CASE("selection: cached picks follow in-place mesh edits and eviction") {
  const auto b = make_box(1, 1, 1, 1., 1., 1.);
  PreparedMesh mesh;
  mesh.points = b.points;
  mesh.tets = b.tets;
  auto pick = [&](double tolerance) {
    std::string error;
    BoundarySelection sel;
    const auto fs = point_faceset({{0., 0., 0.}}, tolerance);
    REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(
                        fs, mesh, "pick", sel, error), error);
    REQUIRE(sel.nodes.size() == 1);
    return sel.nodes.front();
  };
  const int left = b.node(0, 0, 0), right = b.node(1, 0, 0);
  const int first = pick(0.01);
  CHECK(first == left);
  // Same vector, address, size and selector. Only the coordinates changed.
  std::swap(mesh.points[3 * left], mesh.points[3 * right]);
  const int edited = pick(0.01);
  CHECK(edited == right);
  for (int i = 0; i < 70; ++i) {
    const int current = pick(0.02 + i * 0.001);
    CHECK(current == right);
  }
  const int after = pick(0.01);
  CHECK(after == right);
}

TEST_CASE("selection: midside picks use the corner ownership of a tet10 face") {
  const Tet10 t = to_tet10(make_box(1, 1, 1, 1., 1., 1.));
  PreparedMesh mesh;
  mesh.nodes_per_elem = 10;
  mesh.points = t.points;
  mesh.tets = t.tets;
  // The six tets meet at the body diagonal. Give just one of them a
  // distinct ID on that edge. Its two incident faces are still internal.
  mesh.tets[7] = static_cast<int>(mesh.n_nodes());
  mesh.points.insert(mesh.points.end(), {0.51, 0.5, 0.5});
  std::string error;
  BoundarySelection sel;
  CHECK_FALSE(chudware::sim::resolve_boundary_selection(
      point_faceset({{0.51, 0.5, 0.5}}, 1e-4), mesh, "internal", sel, error));
  CHECK(error.find("0 exterior mesh nodes") != std::string::npos);
  REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(
                      point_faceset({{0.5, 0., 0.}}), mesh, "edge", sel, error),
                  error);
  REQUIRE(sel.nodes.size() == 1);
  check_vec(coord(mesh.points, sel.nodes.front()), {0.5, 0., 0.});
  CHECK(sel.facets.empty());
}

TEST_CASE("selection: three owners of the same face cannot carry traction") {
  PreparedMesh mesh;
  mesh.points = {0., 0., 0., 1., 0., 0., 0., 1., 0.,
                 0., 0., 1., 0., 0., -1., 1., 1., 1.};
  mesh.tets = {0, 1, 2, 3, 2, 1, 0, 4, 1, 2, 0, 5};
  BoundarySelection sel;
  std::string error;
  const auto base = point_faceset({{0., 0., 0.}, {1., 0., 0.}, {0., 1., 0.}});
  REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(
                      base, mesh, "shared", sel, error), error);
  CHECK(sel.nodes.size() == 3);
  CHECK(sel.facets.empty());
  CHECK(sel.area_mm2 == 0.0);
}

TEST_CASE("selection: a wide facet on the far side of a thin wall stays out") {
  // 12 mm facets on a 0.5 mm plate: the reach in proportion to their size passes through it.
  const Box b = make_box(2, 2, 1, 12.0, 12.0, 0.5);
  const auto mesh = prepare(box_study(b));
  for (const double side : {b.lz, 0.0}) {
    json face = plane_faceset(b, 2, side, 1.5);
    BoundarySelection sel;
    std::string error;
    REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(face, *mesh, "side", sel, error), error);
    CHECK(sel.nodes.size() == 18);  // a faceset that does not say where its outside is
    face["outward"] = 1;
    for (const json &selector : {face, json{{"facesets", json::array({face})}}}) {
      REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(selector, *mesh, "side", sel, error), error);
      CHECK(sel.nodes.size() == 9);
      for (int n : sel.nodes) CHECK(coord(b.points, n)[2] == side);
      CHECK(sel.area_mm2 == doctest::Approx(576.0));
    }
    face["outward"] = 0.5;
    CHECK_FALSE(chudware::sim::resolve_boundary_selection(face, *mesh, "side", sel, error));
    CHECK(error.find("outward") != std::string::npos);
  }
}

TEST_CASE("selection: a curved face with a hole is known by its outline") {
  // A half turn of wall around z, 8 mm high. The face is its middle 90 degrees up to 6 mm, with an
  // opening in it; its angles run through a full turn.
  const double pi = std::acos(-1.0), step = pi / 16;
  Box b = make_box(1, 16, 8, 2., step, 1., {28., -pi / 2, 0.});
  for (std::size_t k = 0; k < b.points.size(); k += 3) {
    const double r = b.points[k], a = b.points[k + 1];
    b.points[k] = r * std::cos(a);
    b.points[k + 1] = r * std::sin(a);
  }
  const auto mesh = prepare(box_study(b));
  const auto ring = [&](double a0, double a1, double z0, double z1) {
    return json{{a0, z0}, {a1, z0}, {a1, z1}, {a0, z1}, {a0, z0}};
  };
  const json trim{{"x", {1, 0, 0}}, {"y", {0, 1, 0}}, {"z", {0, 0, 1}}, {"from", {7 * pi / 4, 0}},
                  {"edges", {ring(7 * pi / 4, 9 * pi / 4, 0, 6), ring(2 * pi - step, 2 * pi + step, 2, 4)}}};
  for (const bool outer : {true, false}) {
    const double radius = outer ? 30. : 28.;
    // One sample far off: only the outline can find the rest.
    const json wall{{"points", {{radius, 0., 0.}}}, {"tol_mm", .5}, {"perp_tol_mm", 0.9}, {"outward", outer ? 1 : -1},
                    {"surface", {{"type", "cylinder"}, {"radius", radius}, {"origin", {0., 0., 0.}},
                                 {"axis", {0., 0., 1.}}, {"trim", trim}}}};
    BoundarySelection sel;
    std::string error;
    REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(wall, *mesh, "wall", sel, error), error);
    CHECK(sel.facets.size() == 2 * (8 * 6 - 2 * 2));
    CHECK(sel.nodes.size() == 9 * 7 - 1);
    for (int n : sel.nodes) {
      const Vec3 p = coord(b.points, n);
      CHECK(std::hypot(p[0], p[1]) == doctest::Approx(radius));
    }
    json turned = wall;
    turned["outward"] = outer ? -1 : 1;
    CHECK_FALSE((chudware::sim::resolve_boundary_selection(turned, *mesh, "wall", sel, error) && !sel.nodes.empty()));
    json broken = wall;
    broken["surface"]["trim"]["edges"] = {{{0, 0}}};
    CHECK_FALSE(chudware::sim::resolve_boundary_selection(broken, *mesh, "wall", sel, error));
    CHECK(error.find("trim") != std::string::npos);
  }
}

TEST_CASE("selection: planar trims exclude other coplanar faces and holes") {
  const Box b = make_box(8, 6, 1, 1.0, 1.0, 0.5);
  const auto linear = prepare(box_study(b));
  const Tet10 t = to_tet10(b);
  const auto mesh = prepare(inline_study(t.points, t.tets, 10));
  json face = plane_faceset(b, 2, b.lz, 1.5);
  // One face on a larger, flat top. The sample radius reaches the entire
  // mesh and the edges intentionally have mixed directions.
  face["points"] = {{1, 1, b.lz}, {5, 1, b.lz}, {5, 5, b.lz}, {1, 5, b.lz}};
  face["plane_edges"] = {{{1, 1, b.lz}, {5, 1, b.lz}}, {{5, 5, b.lz}, {5, 1, b.lz}},
                         {{5, 5, b.lz}, {1, 5, b.lz}}, {{1, 1, b.lz}, {1, 5, b.lz}}};
  for (bool hole : {false, true}) {
    if (hole)
      face["plane_edges"].push_back({{2, 2, b.lz}, {4, 2, b.lz}, {4, 4, b.lz},
                                     {2, 4, b.lz}, {2, 2, b.lz}});
    for (const json &selector : {face, json{{"facesets", json::array({face})}}}) {
      BoundarySelection sel;
      std::string error;
      REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(
                          selector, *linear, "trim", sel, error),
                      error);
      CHECK(sel.nodes.size() == (hole ? 24 : 25));
      CHECK(sel.area_mm2 == doctest::Approx(hole ? 12.0 : 16.0));
      REQUIRE_MESSAGE(chudware::sim::resolve_boundary_selection(
                          selector, *mesh, "trim", sel, error),
                      error);
      // Half-millimetre grid on the top, retaining the trim itself.
      CHECK(sel.nodes.size() == (hole ? 72 : 81));
      CHECK(sel.area_mm2 == doctest::Approx(hole ? 12.0 : 16.0));
      for (int n : sel.nodes) {
        const auto p = coord(t.points, n);
        CHECK(p[2] == doctest::Approx(b.lz));
        CHECK(p[0] >= 1.0);
        CHECK(p[0] <= 5.0);
        CHECK(p[1] >= 1.0);
        CHECK(p[1] <= 5.0);
        if (hole) CHECK_FALSE((p[0] > 2.0 && p[0] < 4.0 && p[1] > 2.0 && p[1] < 4.0));
      }
    }
  }
  face["plane_edges"][0] = {{0, 1, b.lz}};
  BoundarySelection sel;
  std::string error;
  CHECK_FALSE(chudware::sim::resolve_boundary_selection(face, *mesh, "trim", sel, error));
  CHECK(error.find("plane_edges") != std::string::npos);
}

TEST_CASE("selection: pressure follows the winding of a curved tet10 face") {
  // (r,s,t) -> (r,s,t + 6rs) has unit Jacobian. The centroid of the
  // four corners is below the curved bottom, outside this valid element.
  // On t=0 the outward area vector is (6s,6r,-1) dr ds.
  const std::vector<double> points = {
      0, 0, 0,    1, 0, 0,    0, 1, 0,      0, 0, 1,
      .5, 0, 0,   .5, .5, 1.5, 0, .5, 0,    0, 0, .5,
      0, .5, .5,  .5, 0, .5};
  const json bottom = point_faceset({{0, 0, 0}, {1, 0, 0}, {0, 1, 0}});
  for (const auto &tet : {std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9},
                          std::vector<int>{0, 2, 1, 3, 6, 5, 4, 7, 9, 8}}) {
    const auto mesh = prepare(inline_study(points, tet, 10));
    MechanicalLoadVector loads;
    std::string error;
    REQUIRE_MESSAGE(
        chudware::sim::resolve_mechanical_load_case(
            json::array({{{"faces", bottom},
                          {"type", "pressure"},
                          {"magnitude", 2.0}}}),
            *mesh, loads, error),
        error);
    check_vec(loads.resultant_n, {-2.0, -2.0, 1.0});
    check_vec(moment_about_origin(mesh->points, loads.forces),
              {23.0 / 15.0, -23.0 / 15.0, 0.0});
  }
}

TEST_CASE("selection: straight tet10 faces integrate to mid-side tributaries") {
  const Box b = make_box(2, 1, 1, 1.0, 2.0, 1.5); // 2 x 2 x 1.5 mm
  const Tet10 t = to_tet10(b);
  const auto mesh = prepare(inline_study(t.points, t.tets, 10));
  CHECK(mesh->connected_components == 1);

  const json top = plane_faceset(b, 2, b.lz);
  BoundarySelection sel;
  std::string error;
  REQUIRE_MESSAGE(
      chudware::sim::resolve_boundary_selection(top, *mesh, "top", sel, error),
      error);
  const double area = b.lx * b.ly;
  CHECK(sel.area_mm2 == doctest::Approx(area).epsilon(1e-12));
  CHECK(sel.facets.size() == static_cast<std::size_t>(2 * b.nx * b.ny));
  double mid_sum = 0.0;
  for (std::size_t i = 0; i < sel.nodes.size(); ++i) {
    CHECK(coord(t.points, sel.nodes[i])[2] == doctest::Approx(b.lz));
    if (static_cast<std::size_t>(sel.nodes[i]) < t.corner_count) {
      // ∫ N_corner dA = 0 on a straight quadratic triangle.
      CHECK(std::abs(sel.node_area_mm2[i]) < 1e-12);
    } else {
      CHECK(sel.node_area_mm2[i] > 0.0);
      mid_sum += sel.node_area_mm2[i];
    }
  }
  CHECK(mid_sum == doctest::Approx(area).epsilon(1e-12));
  for (const BoundaryFacet &f : sel.facets) {
    CHECK(f.node_count == 6);
    check_vec(f.normal, {0.0, 0.0, 1.0});
    for (int i = 0; i < 3; ++i)
      CHECK(std::abs(f.weights[i]) < 1e-12);
    for (int i = 3; i < 6; ++i)
      CHECK(f.weights[i] == doctest::Approx(f.area_mm2 / 3.0).epsilon(1e-12));
  }
  check_flat_facets(sel, {0.0, 0.0, 1.0});

  // Work-consistent force: corners carry nothing, the resultant is F, and the
  // line of action passes through the face centroid.
  const Vec3 force{3.0, -1.0, -12.0};
  MechanicalLoadVector loads;
  REQUIRE_MESSAGE(
      chudware::sim::resolve_mechanical_load_case(
          json::array({{{"faces", top}, {"type", "force"}, {"vector", force}}}),
          *mesh, loads, error),
      error);
  for (std::size_t n = 0; n < t.corner_count; ++n)
    for (int c = 0; c < 3; ++c)
      CHECK(std::abs(loads.forces[n * 3 + c]) < 1e-12);
  check_vec(loads.resultant_n, force);
  const Vec3 centroid{b.lx / 2, b.ly / 2, b.lz};
  check_vec(moment_about_origin(mesh->points, loads.forces),
            cross(centroid, force), 1e-10);

  // Consistent pressure: −p·A·n̂ through the centroid.
  REQUIRE_MESSAGE(
      chudware::sim::resolve_mechanical_load_case(
          json::array(
              {{{"faces", top}, {"type", "pressure"}, {"magnitude", 0.5}}}),
          *mesh, loads, error),
      error);
  const Vec3 resultant{0.0, 0.0, -0.5 * area};
  check_vec(loads.resultant_n, resultant);
  check_vec(moment_about_origin(mesh->points, loads.forces),
            cross(centroid, resultant), 1e-10);
}

// ── resolve_mechanical_fixtures ──────────────────────────────────────────────

TEST_CASE("fixtures: roller sets free or suppress rigid-body modes exactly") {
  const Box b = make_box(2, 2, 1, 1.0, 1.0, 1.0); // 2 x 2 x 1 mm
  const auto mesh = prepare(box_study(b));
  auto roller = [&](int axis, double value, int dof) {
    json f = plane_faceset(b, axis, value);
    f["dofs"] = json::array({dof});
    return f;
  };
  MechanicalFixtureSet out;
  std::string error;

  // Bottom on z-rollers: Tz, Rx, Ry held; Tx, Ty, Rz free.
  CHECK_FALSE(chudware::sim::resolve_mechanical_fixtures(
      json::array({roller(2, 0.0, 2)}), *mesh, out, error));
  CHECK_FALSE(error.empty());

  // + x-rollers on x=0: Tx and Rz held; Ty still free.
  CHECK_FALSE(chudware::sim::resolve_mechanical_fixtures(
      json::array({roller(2, 0.0, 2), roller(0, 0.0, 0)}), *mesh, out, error,
      "topology"));
  CHECK_FALSE(error.empty());

  // + y-rollers on y=0: the classic 3-2-1 roller support holds all six.
  json rollers =
      json::array({roller(2, 0.0, 2), roller(0, 0.0, 0), roller(1, 0.0, 1)});
  REQUIRE_MESSAGE(
      chudware::sim::resolve_mechanical_fixtures(rollers, *mesh, out, error),
      error);
  CHECK(error.empty());
  REQUIRE(out.fixed_dof.size() == b.n_nodes() * 3);
  std::size_t expected_count = 0;
  std::vector<int> constrained;
  for (int n = 0; n < static_cast<int>(b.n_nodes()); ++n) {
    const Vec3 p = coord(b.points, n);
    int count = 0;
    for (int d = 0; d < 3; ++d) {
      const bool fixed = p[static_cast<std::size_t>(d)] == 0.0;
      CHECK(out.fixed_dof[static_cast<std::size_t>(n) * 3 + d] ==
            (fixed ? 1 : 0));
      count += fixed ? 1 : 0;
    }
    expected_count += static_cast<std::size_t>(count);
    if (count > 0)
      constrained.push_back(n);
  }
  CHECK(out.fixed_dof_count == expected_count);
  CHECK(out.fixed_dof_count == 9u + 6u + 6u);
  CHECK(out.constrained_nodes == constrained);
  CHECK(out.fixed_nodes == std::vector<int>{b.node(0, 0, 0)});
  REQUIRE(out.selections.size() == 3u);
  CHECK(out.selections[0].nodes.size() == 9u);
  CHECK(out.selections[1].nodes.size() == 6u);
  CHECK(out.selections[2].nodes.size() == 6u);
}

TEST_CASE(
    "fixtures: point and line clamps leave modes free; a face clamp does not") {
  const Box b = make_box(2, 2, 1, 1.0, 1.0, 1.0);
  const auto mesh = prepare(box_study(b));
  MechanicalFixtureSet out;
  std::string error;
  const json point = point_faceset({{0.0, 0.0, 0.0}});
  const json line =
      point_faceset({{0.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 2.0, 0.0}});

  CHECK_FALSE(chudware::sim::resolve_mechanical_fixtures(json::array({point}),
                                                         *mesh, out, error));
  CHECK_FALSE(error.empty());

  // Rotation about the clamped line itself survives.
  CHECK_FALSE(chudware::sim::resolve_mechanical_fixtures(json::array({line}),
                                                         *mesh, out, error));
  CHECK_FALSE(error.empty());

  // One off-line point pins that rotation.
  REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_fixtures(
                      json::array({line, point_faceset({{2.0, 0.0, 0.0}})}),
                      *mesh, out, error),
                  error);
  CHECK(out.fixed_nodes == std::vector<int>{b.node(0, 0, 0), b.node(2, 0, 0),
                                            b.node(0, 1, 0), b.node(0, 2, 0)});
  CHECK(out.fixed_dof_count == 12u);

  // Full bottom clamp: every bottom node fixed in x, y, z and nothing else.
  REQUIRE_MESSAGE(
      chudware::sim::resolve_mechanical_fixtures(
          json::array({plane_faceset(b, 2, 0.0)}), *mesh, out, error),
      error);
  std::vector<int> bottom;
  for (int j = 0; j <= b.ny; ++j)
    for (int i = 0; i <= b.nx; ++i)
      bottom.push_back(b.node(i, j, 0));
  CHECK(out.fixed_nodes == bottom);
  CHECK(out.constrained_nodes == bottom);
  CHECK(out.fixed_dof_count == 27u);
}

TEST_CASE("fixtures: malformed lists and dofs are refused") {
  const Box b = make_box(1, 1, 1, 1.0, 1.0, 1.0);
  const auto mesh = prepare(box_study(b));
  MechanicalFixtureSet out;
  std::string error;
  auto refuse = [&](const json &fixtures) {
    CHECK_FALSE(chudware::sim::resolve_mechanical_fixtures(fixtures, *mesh, out,
                                                           error));
    CHECK_FALSE(error.empty());
  };
  refuse(json::array());
  refuse(json::object());
  refuse(json::array({42}));
  refuse(json::array({json{{"tol_mm", 1.0}}}));
  json bottom = plane_faceset(b, 2, 0.0);
  for (const json &dofs :
       {json::array(), json::array({3}), json::array({0, 0}), json::array({-1}),
        json::array({0.5}), json::array({0, 1, 2, 0}), json("x")}) {
    INFO(dofs.dump());
    json f = bottom;
    f["dofs"] = dofs;
    refuse(json::array({f}));
  }
  refuse(json::array({point_faceset({{5.0, 5.0, 5.0}})}));
}

// ── resolve_mechanical_load_case ─────────────────────────────────────────────

TEST_CASE(
    "loads: combined force and pressure match analytic resultant and moment") {
  const Box b = make_box(2, 2, 2, 2.0, 1.0, 1.0); // 4 x 2 x 2 mm
  const auto mesh = prepare(box_study(b));
  const json top = plane_faceset(b, 2, b.lz);
  const json end = plane_faceset(b, 0, b.lx);
  const Vec3 force{10.0, 0.0, -30.0};
  const double pressure = 1.5; // MPa, inward on the x = 4 face (4 mm²)
  json loads = json::array(
      {{{"faces", top}, {"type", "force"}, {"vector", force}},
       {{"faces", end}, {"type", "pressure"}, {"magnitude", pressure}}});
  MechanicalLoadVector out;
  std::string error;
  REQUIRE_MESSAGE(
      chudware::sim::resolve_mechanical_load_case(loads, *mesh, out, error),
      error);
  REQUIRE(out.forces.size() == b.n_nodes() * 3);

  const Vec3 push{-pressure * 4.0, 0.0, 0.0};
  check_vec(out.resultant_n, {force[0] + push[0], force[1], force[2]});
  Vec3 sum{0.0, 0.0, 0.0};
  for (std::size_t i = 0; i < out.forces.size(); ++i)
    sum[i % 3] += out.forces[i];
  check_vec(sum, out.resultant_n);

  // Uniform traction and pressure act at the respective face centroids.
  const Vec3 m_force = cross({2.0, 1.0, 2.0}, force);
  const Vec3 m_push = cross({4.0, 1.0, 1.0}, push);
  check_vec(
      moment_about_origin(mesh->points, out.forces),
      {m_force[0] + m_push[0], m_force[1] + m_push[1], m_force[2] + m_push[2]});

  // Only nodes on the two loaded faces carry load.
  for (int n = 0; n < static_cast<int>(b.n_nodes()); ++n) {
    const Vec3 p = coord(b.points, n);
    if (p[2] == b.lz || p[0] == b.lx)
      continue;
    for (int c = 0; c < 3; ++c)
      CHECK(out.forces[static_cast<std::size_t>(n) * 3 + c] == 0.0);
  }
  REQUIRE(out.selections.size() == 2u);
  CHECK(out.selections[0].nodes.size() == 9u);
  CHECK(out.selections[1].nodes.size() == 9u);

  // The pressure alone deposits −p · (∫N dA) · n̂ on exactly the nodes and
  // tributary areas resolve_boundary_selection reports for the same face.
  BoundarySelection sel;
  REQUIRE_MESSAGE(
      chudware::sim::resolve_boundary_selection(end, *mesh, "end", sel, error),
      error);
  MechanicalLoadVector alone;
  REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_load_case(
                      json::array({loads[1]}), *mesh, alone, error),
                  error);
  CHECK(alone.selections[0].nodes == sel.nodes);
  for (std::size_t i = 0; i < sel.nodes.size(); ++i) {
    const std::size_t n = static_cast<std::size_t>(sel.nodes[i]);
    CHECK(alone.forces[n * 3] ==
          doctest::Approx(-pressure * sel.node_area_mm2[i]));
    CHECK(alone.forces[n * 3 + 1] == 0.0);
    CHECK(alone.forces[n * 3 + 2] == 0.0);
  }

  // The resultant and moment alone miss redistribution between corners,
  // edge nodes and the centre. Check both force components at every node.
  REQUIRE_MESSAGE(
      chudware::sim::resolve_boundary_selection(top, *mesh, "top", sel, error),
      error);
  REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_load_case(
                      json::array({loads[0]}), *mesh, alone, error),
                  error);
  REQUIRE(sel.area_mm2 == doctest::Approx(8.0));
  REQUIRE(alone.selections.size() == 1u);
  CHECK(alone.selections[0].nodes == sel.nodes);
  for (std::size_t i = 0; i < sel.nodes.size(); ++i) {
    const auto n = static_cast<std::size_t>(sel.nodes[i]);
    const double share = sel.node_area_mm2[i] / sel.area_mm2;
    for (int c = 0; c < 3; ++c)
      CHECK(alone.forces[n * 3 + c] == doctest::Approx(force[c] * share));
  }
}

TEST_CASE("loads: zero, unresolvable and faceless loads are refused") {
  const Box b = make_box(2, 2, 1, 1.0, 1.0, 1.0);
  const auto mesh = prepare(box_study(b));
  const json top = plane_faceset(b, 2, b.lz);
  const json edge =
      point_faceset({{0.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 2.0, 0.0}});
  const json nowhere = point_faceset({{9.0, 9.0, 9.0}});
  MechanicalLoadVector out;
  std::string error;
  auto refuse = [&](const json &loads) {
    CHECK_FALSE(
        chudware::sim::resolve_mechanical_load_case(loads, *mesh, out, error));
    CHECK_FALSE(error.empty());
    CHECK(out.forces.empty());
    CHECK(out.selections.empty());
  };

  refuse(json::array());
  refuse(json::array(
      {{{"faces", top}, {"type", "force"}, {"vector", {0.0, 0.0, 0.0}}}}));
  refuse(json::array(
      {{{"faces", top}, {"type", "pressure"}, {"magnitude", 0.0}},
       {{"faces", top}, {"type", "force"}, {"vector", {0, 0, 0}}}}));
  refuse(json::array(
      {{{"faces", top}, {"type", "moment"}, {"vector", {1, 0, 0}}}}));
  refuse(
      json::array({{{"faces", top}, {"type", "force"}, {"vector", {1, 0}}}}));
  refuse(json::array({{{"type", "force"}, {"vector", {1, 0, 0}}}}));
  refuse(json::array(
      {{{"faces", nowhere}, {"type", "force"}, {"vector", {0.0, 0.0, -1.0}}}}));
  // Three collinear skin nodes hold no complete facet: a pressure needs one.
  refuse(json::array(
      {{{"faces", edge}, {"type", "pressure"}, {"magnitude", 1.0}}}));

  // A force on that same edge is valid: equal nodal split, resultant exact.
  REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_load_case(
                      json::array({{{"faces", edge},
                                    {"type", "force"},
                                    {"vector", {0.0, 6.0, 0.0}}}}),
                      *mesh, out, error),
                  error);
  check_vec(out.resultant_n, {0.0, 6.0, 0.0});
  for (int n : {b.node(0, 0, 0), b.node(0, 1, 0), b.node(0, 2, 0)})
    CHECK(out.forces[static_cast<std::size_t>(n) * 3 + 1] ==
          doctest::Approx(2.0));

  // A ZERO load is a no-op even when its faces resolve to nothing; the case
  // keeps only the real load.
  REQUIRE_MESSAGE(
      chudware::sim::resolve_mechanical_load_case(
          json::array(
              {{{"faces", nowhere}, {"type", "pressure"}, {"magnitude", 0.0}},
               {{"faces", top},
                {"type", "force"},
                {"vector", {0.0, 0.0, -9.0}}}}),
          *mesh, out, error, "topology"),
      error);
  check_vec(out.resultant_n, {0.0, 0.0, -9.0});
  REQUIRE(out.selections.size() == 1u);
  CHECK(out.selections[0].nodes.size() ==
        static_cast<std::size_t>((b.nx + 1) * (b.ny + 1)));
  for (int n : out.selections[0].nodes)
    CHECK(coord(b.points, n)[2] == b.lz);
}

TEST_CASE("loads: point forces retain node IDs, labels, resultant and moment") {
  const Box b = make_box(4, 4, 2, 1.0, 1.0, 1.0);
  const Tet10 quadratic = to_tet10(b);
  for (const auto &study : {box_study(b),
                            inline_study(quadratic.points, quadratic.tets, 10)}) {
    const auto mesh = prepare(study);
    INFO("element order " << mesh->nodes_per_elem);
    json loads = json::array();
    std::vector<double> expected(mesh->points.size(), 0.0);
    std::vector<int> selected;
    Vec3 resultant{}, moment{};
    auto append = [&](int node, const Vec3 &force) {
      const Vec3 p = coord(mesh->points, node);
      json faces = point_faceset({p});
      if (node % 2) faces["points"] = p; // both accepted point encodings
      faces["selector"] = "node_" + std::to_string(node);
      loads.push_back({{"type", "force"}, {"vector", force}, {"faces", faces}});
      selected.push_back(node);
      const Vec3 torque = cross(p, force);
      for (int c = 0; c < 3; ++c) {
        expected[3 * node + c] += force[c];
        resultant[c] += force[c];
        moment[c] += torque[c];
      }
    };
    // Skip a zero load on an interior node without renumbering the others.
    loads.push_back({{"type", "force"}, {"vector", {0, 0, 0}},
                     {"faces", point_faceset({{1, 1, 1}})}});
    for (int node = 0; node < static_cast<int>(mesh->n_nodes()); ++node)
      if (coord(mesh->points, node)[2] == b.lz)
        append(node, {double(node % 5 - 2), 3.0, -1.0});
    append(selected.front(), {4.0, -1.0, 2.0});

    MechanicalLoadVector out;
    std::string error;
    REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_load_case(
                        loads, *mesh, out, error), error);
    CHECK(out.forces == expected);
    check_vec(out.resultant_n, resultant);
    check_vec(moment_about_origin(mesh->points, out.forces), moment);
    REQUIRE(out.selections.size() == selected.size());
    for (std::size_t i = 0; i < selected.size(); ++i) {
      CHECK(out.selections[i].nodes == std::vector<int>{selected[i]});
      CHECK(out.selections[i].label == std::to_string(i + 2) + " (node_" +
                                         std::to_string(selected[i]) + ")");
    }
    // Neither a shared interior corner nor an interior quadratic edge node
    // becomes a boundary node just because other loads resolve on the skin.
    loads[0]["vector"] = {1, 0, 0};
    if (mesh->nodes_per_elem == 10)
      loads[0]["faces"] = point_faceset({{0.5, 1.0, 1.0}});
    CHECK_FALSE(chudware::sim::resolve_mechanical_load_case(
        loads, *mesh, out, error));
    CHECK(error.find("resolved to 0 mesh nodes") != std::string::npos);
    CHECK(out.forces.empty());
    CHECK(out.selections.empty());
  }
}

TEST_CASE("loads: each point uses its own tolerance alongside face pressure") {
  const Box b = make_box(1, 1, 1, 1.0, 1.0, 1.0);
  const auto mesh = prepare(inline_study(b.points, {0, 1, 3, 2, 4, 5, 7, 6}, 8));
  json loads = json::array();
  for (int i = 0; i < 16; ++i)
    loads.push_back({{"type", "force"}, {"vector", {2, 0, 0}},
                     {"faces", point_faceset({{0.25, 0, 0}}, i % 2 ? 0.25 : 0.75)}});
  loads.push_back({{"type", "pressure"}, {"magnitude", 4},
                   {"faces", plane_faceset(b, 2, b.lz)}});
  MechanicalLoadVector out;
  std::string error;
  REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_load_case(
                      loads, *mesh, out, error), error);
  REQUIRE(out.selections.size() == 17u);
  for (int i = 0; i < 16; ++i) {
    const std::vector<int> ids = i % 2 ? std::vector<int>{0} : std::vector<int>{0, 1};
    CHECK(out.selections[i].nodes == ids);
  }
  CHECK(out.forces[0] == 24.0);
  CHECK(out.forces[3] == 8.0);
  check_vec(out.resultant_n, {32.0, 0.0, -4.0});
  check_vec(moment_about_origin(mesh->points, out.forces), {-2.0, 2.0, 0.0});
}

TEST_CASE("loads: 1000 independent point forces on a large tet4 block") {
  Box b = make_box(40, 24, 20, 1.0, 1.0, 1.0);
  PreparedMesh mesh;
  mesh.points = std::move(b.points);
  mesh.tets = std::move(b.tets);
  const int first = b.node(0, 0, 20);
  json loads = json::array();
  std::vector<double> expected(mesh.points.size(), 0.0);
  for (int i = 0; i < 1000; ++i) {
    const int node = first + i;
    const Vec3 f{double(i % 11 - 5), double(i % 7 - 3), -5.0};
    const Vec3 p{double(i % 41), double(i / 41), 20.0};
    auto faces = point_faceset({p}, i % 3 ? 0.01 : 0.02);
    if (i % 2) faces["points"] = p;
    faces["selector"] = "point_" + std::to_string(i);
    loads.push_back({{"type", "force"}, {"vector", f}, {"faces", faces}});
    for (int c = 0; c < 3; ++c) expected[node * 3 + c] = f[c];
  }
  MechanicalLoadVector out;
  std::string error;
  REQUIRE_MESSAGE(chudware::sim::resolve_mechanical_load_case(
                      loads, mesh, out, error), error);
  CHECK(out.forces == expected);
  // Direct sums of F and r cross F over the loaded part of the z = 20 plane.
  check_vec(out.resultant_n, {-5, -3, -5000});
  check_vec(moment_about_origin(mesh.points, out.forces), {-58440, 98900, -189});
  REQUIRE(out.selections.size() == 1000);
  for (int i = 0; i < 1000; ++i)
    CHECK(out.selections[i].nodes == std::vector<int>{first + i});
}
