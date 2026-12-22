#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

// Several simulations of one design (sim/topopt_multiphysics.h): coupled
// adjoints against central differences, coupling against independent solutions,
// objective definitions and refusals.
#include "sim/topopt_multiphysics.h"
#include "sim/topopt_reanalysis.h"
#include "sim/topopt_thermomechanical.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace chudware::sim::topology;
using nlohmann::json;

namespace {

// Box of nx*ny*nz cells (mm), each split into six Kuhn tets; interior nodes
// move by up to `jitter` of the cell size.
struct Box {
  std::vector<double> points;
  std::vector<int> tets;
  int nx, ny, nz;
  double hx, hy, hz;
  int node(int i, int j, int k) const {
    return (k * (ny + 1) + j) * (nx + 1) + i;
  }
};

Box make_box(int nx, int ny, int nz, double hx, double hy, double hz,
             double jitter = 0.0, unsigned seed = 1) {
  Box b{{}, {}, nx, ny, nz, hx, hy, hz};
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> u(-jitter, jitter);
  for (int k = 0; k <= nz; ++k)
    for (int j = 0; j <= ny; ++j)
      for (int i = 0; i <= nx; ++i) {
        const bool interior =
            i > 0 && i < nx && j > 0 && j < ny && k > 0 && k < nz;
        b.points.push_back(i * hx + (interior ? u(rng) * hx : 0.0));
        b.points.push_back(j * hy + (interior ? u(rng) * hy : 0.0));
        b.points.push_back(k * hz + (interior ? u(rng) * hz : 0.0));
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

std::vector<int>
nodes_where(const Box &b,
            const std::function<bool(double, double, double)> &pred) {
  std::vector<int> out;
  for (int n = 0; n < static_cast<int>(b.points.size() / 3); ++n)
    if (pred(b.points[3 * n], b.points[3 * n + 1], b.points[3 * n + 2]))
      out.push_back(n);
  return out;
}

std::string code_of(const std::function<void()> &f) {
  try {
    f();
  } catch (const ModelError &e) {
    return e.code();
  }
  return "";
}

const Field &field(const Evaluation &ev, const std::string &name) {
  for (const Field &f : ev.fields)
    if (f.name == name)
      return f;
  throw std::runtime_error("missing field " + name);
}

const Constraint &constraint(const Evaluation &ev, const std::string &name) {
  for (const Constraint &c : ev.constraints)
    if (c.name == name)
      return c;
  throw std::runtime_error("missing constraint " + name);
}

Eigen::VectorXd random_density(int E, unsigned seed) {
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> u(0.2, 0.9);
  Eigen::VectorXd rho(E);
  for (int e = 0; e < E; ++e)
    rho[e] = u(rng);
  return rho;
}

// 3 x 1.5 x 1.5 mm wall with a coolant passage along x: heated on z = 0 and
// held on y = 0, both between the ports.
struct CooledWall {
  Box box = make_box(6, 3, 3, 0.5, 0.5, 0.5, 0.12, 5);
  std::shared_ptr<const TetMesh> mesh = build_tet_mesh(box.points, box.tets);

  std::vector<int> plane(int axis, double v, double x0 = -1,
                         double x1 = 99) const {
    return nodes_where(box, [=](double x, double y, double z) {
      const double c[3] = {x, y, z};
      return std::abs(c[axis] - v) < 1e-9 && x > x0 - 1e-9 && x < x1 + 1e-9;
    });
  }
  std::vector<double> force(const std::vector<int> &nodes, double fx, double fy,
                            double fz) const {
    std::vector<double> f(box.points.size(), 0.0);
    for (int n : nodes) {
      f[3 * n] = fx / nodes.size();
      f[3 * n + 1] = fy / nodes.size();
      f[3 * n + 2] = fz / nodes.size();
    }
    return f;
  }
  std::vector<int> loaded() const { // z = 1.5, clear of the mount
    return nodes_where(box, [](double x, double y, double z) {
      return z > 1.5 - 1e-9 && y > 1e-9 && x > 1 - 1e-9 && x < 2 + 1e-9;
    });
  }
  json held() const {
    return json::array({{{"label", "mount"}, {"nodes", plane(1, 0, 1, 2)}}});
  }
  json flow(double viscosity, double speed) const {
    return {{"viscosity_pa_s", viscosity},
            {"density_kg_m3", 1000.0},
            {"brinkman_max", 1e3},
            {"reference_length_mm", 1.0},
            {"inlets", json::array({{{"nodes", plane(0, 0)},
                                     {"velocity_m_s", {speed, 0.0, 0.0}}}})},
            {"outlets",
             json::array({{{"nodes", plane(0, 3)}, {"pressure_pa", 0.0}}})}};
  }
  json coolant() const {
    json f = flow(1.0, 1e-3);
    f["fluid_k_w_mk"] = 0.5;
    f["fluid_cp_j_kgk"] = 2000.0;
    f["inlets"][0]["temperature_c"] = 45.0;
    return {{"name", "coolant"},
            {"physics", "cht"},
            {"limits",
             {{"max_temperature_c", 60.0}, {"max_pressure_drop_pa", 1.0}}},
            {"thermal",
             {{"reference_temperature_c", 20.0},
              {"loads", json::array({{{"nodes", plane(2, 0, 1, 2)},
                                      {"type", "flux"},
                                      {"magnitude_w_m2", 4000.0}}})}}},
            {"flow", f}};
  }
  json hot_fire(const char *temperature, const char *pressure) const {
    json s = {{"name", "hot fire"},
              {"physics", "thermomechanical"},
              {"material", {{"E_mpa", 90000.0}, {"alpha_per_k", 18e-6}}},
              {"limits",
               {{"stress_limit_mpa", 40.0}, {"max_displacement_mm", 0.001}}},
              {"fixtures", held()},
              {"load_cases",
               json::array({{{"name", "chamber"},
                             {"forces_n", force(loaded(), 0.4, 0,
                                                -1.0)}},
                            {{"name", "gimbal"},
                             {"weight", 0.5},
                             {"forces_n",
                              force(loaded(), 0, 0.7, 0)}}})},
              {"thermal", {{"reference_temperature_c", 20.0}}}};
    if (temperature)
      s["temperature_from"] = temperature;
    if (pressure)
      s["pressure_from"] = pressure;
    return s;
  }
  json proof() const {
    return {{"name", "proof"},
            {"physics", "structural"},
            {"weight", 0.4},
            {"limits", {{"stress_limit_mpa", 30.0}}},
            {"fixtures", held()},
            {"load_cases",
             json::array({{{"name", "default"},
                           {"forces_n", force(loaded(), 0, 0,
                                              -2.0)}}})}};
  }
  json vibration() const {
    return {{"name", "vibration"},
            {"physics", "modal"},
            {"limits", {{"min_frequency_hz", 20000.0}}},
            {"fixtures", held()}};
  }
  json study(const json &topology, const json &simulations) const {
    json t = {{"physics", "multiphysics"}, {"volume_fraction", 1.0}};
    t.update(topology);
    return {{"topology", t},
            {"material",
             {{"E_mpa", 120000.0},
              {"nu", 0.31},
              {"density_g_cm3", 8.2},
              {"k_w_mk", 5.0},
              {"alpha_per_k", 15e-6}}},
            {"simulations", simulations}};
  }
  std::shared_ptr<const Problem> problem(const json &study) const {
    return prepare_problem(mesh, parse_problem_spec(study));
  }
};

// Central differences of the objective and every limit at every `stride`-th
// element, relative to each response's largest gradient entry.
void check_gradients(Physics &physics, const Eigen::VectorXd &rho, int stride,
                     double h, double tolerance) {
  const Evaluation base = physics.evaluate(rho, true, nullptr);
  const double scale = base.objective_gradient.cwiseAbs().maxCoeff();
  REQUIRE(scale > 0);
  for (const Constraint &c : base.constraints) {
    CAPTURE(c.name);
    REQUIRE(c.gradient.size() == rho.size());
    REQUIRE(c.gradient.cwiseAbs().maxCoeff() > 0);
  }
  for (int e = 3; e < rho.size(); e += stride) {
    CAPTURE(e);
    Eigen::VectorXd up = rho, down = rho;
    up[e] += h;
    down[e] -= h;
    const Evaluation a = physics.evaluate(up, false, nullptr);
    const Evaluation b = physics.evaluate(down, false, nullptr);
    const double fd = (a.objective - b.objective) / (2 * h);
    CHECK(std::abs(fd - base.objective_gradient[e]) <= tolerance * scale);
    for (std::size_t i = 0; i < base.constraints.size(); ++i) {
      const Constraint &c = base.constraints[i];
      CAPTURE(c.name);
      const double fdc =
          (a.constraints[i].value - b.constraints[i].value) / (2 * h);
      CHECK(std::abs(fdc - c.gradient[e]) <=
            tolerance * c.gradient.cwiseAbs().maxCoeff());
    }
  }
}

} // namespace

TEST_CASE("coupled objective and every simulation's limits match central "
          "differences") {
  const CooledWall w;
  // Dependents are declared before their source on purpose.
  const json sims = {w.hot_fire("coolant", "coolant"), w.proof(), w.coolant(),
                     w.vibration()};
  const Eigen::VectorXd rho = random_density(w.mesh->element_count(), 11);
  for (const json &t :
       {json{{"objective", "weighted_sum"}, {"method", "simp"}},
        json{{"objective", "worst_case"}, {"method", "ramp"}, {"ramp_q", 4.0}}}) {
    CAPTURE(t.dump());
    auto physics = make_topology_physics(w.problem(w.study(t, sims)));
    CHECK(physics->kind() == PhysicsKind::Multiphysics);
    const Evaluation ev = physics->evaluate(rho, false, nullptr);
    CHECK(ev.constraints.size() == 8);
    for (const char *name :
         {"max_von_mises@hot fire/chamber", "max_displacement@hot fire/gimbal",
          "max_von_mises@proof", "max_temperature@coolant",
          "pressure_drop@coolant", "min_frequency@vibration"})
      CHECK_NOTHROW(constraint(ev, name));
    check_gradients(*physics, rho, 97, 1e-4, 2e-4);
  }
}

TEST_CASE("fluid pressure alone: gradients through the flow adjoint") {
  const CooledWall w;
  json flow = {{"name", "feed"}, {"physics", "flow"}, {"weight", 0.0},
               {"flow", w.flow(1.0, 1e-3)}};
  json wall = w.hot_fire(nullptr, "feed");
  wall.erase("load_cases");
  wall["load_cases"] = json::array(
      {{{"name", "default"},
        {"forces_n", std::vector<double>(w.box.points.size(), 0.0)}}});
  wall["limits"] = {{"stress_limit_mpa", 1e-6}, {"max_displacement_mm", 1e-9}};
  wall["thermal"] = {
      {"reference_temperature_c", 20.0},
      {"fixtures", json::array({{{"nodes", w.plane(1, 0, 1, 2)},
                                 {"temperature_c", 20.0}}})}};
  auto physics = make_topology_physics(
      w.problem(w.study(json::object(), {wall, flow})));
  check_gradients(*physics, random_density(w.mesh->element_count(), 3), 61,
                  1e-4, 2e-4);
}

TEST_CASE("uniform fluid pressure presses on the wall with p n") {
  // Solid for x < 6 mm, still fluid at 2 MPa beyond it: the wall is in uniaxial
  // compression sigma_xx = -p away from the wetted face.
  const Box b = make_box(10, 4, 4, 1, 1, 1);
  auto mesh = build_tet_mesh(b.points, b.tets);
  const double p = 2e6;
  auto at = [&](int axis, double v, double x0) {
    return nodes_where(b, [=](double x, double y, double z) {
      const double c[3] = {x, y, z};
      return std::abs(c[axis] - v) < 1e-9 && x > x0 - 1e-9;
    });
  };
  const json study = {
      {"topology", {{"physics", "multiphysics"}, {"volume_fraction", 1.0},
                    {"min_density", 1e-6}}},
      {"material", {{"E_mpa", 100000.0}, {"nu", 0.0}, {"alpha_per_k", 1e-5},
                    {"k_w_mk", 10.0}}},
      {"simulations",
       {{{"name", "fluid"},
         {"physics", "flow"},
         {"flow",
          {{"viscosity_pa_s", 1.0},
           {"density_kg_m3", 1.0},
           {"brinkman_max", 1e3},
           {"reference_length_mm", 1.0},
           {"inlets", json::array({{{"nodes", at(1, 0, 8)},
                                    {"velocity_m_s", {0.0, 1e-6, 0.0}}}})},
           {"outlets", json::array({{{"nodes", at(1, 4, 8)},
                                     {"pressure_pa", p}}})}}}},
        {{"name", "wall"},
         {"physics", "thermomechanical"},
         {"pressure_from", "fluid"},
         {"fixtures", json::array({{{"nodes", at(0, 0, 0)}}})},
         {"load_cases",
          json::array({{{"name", "default"},
                        {"forces_n",
                         std::vector<double>(b.points.size(), 0.0)}}})},
         {"thermal",
          {{"reference_temperature_c", 20.0},
           {"fixtures", json::array({{{"nodes", at(0, 0, 0)},
                                      {"temperature_c", 20.0}}})}}}}}}};
  auto physics = make_topology_physics(
      prepare_problem(mesh, parse_problem_spec(study)));
  Eigen::VectorXd rho(mesh->element_count());
  std::vector<int> probe;
  for (int e = 0; e < rho.size(); ++e) {
    double x = 0;
    for (int a = 0; a < 4; ++a)
      x += 0.25e3 * mesh->nodes_m(0, mesh->tets(a, e));
    rho[e] = x < 6 ? 1.0 : 0.0;
    if (x < 3)
      probe.push_back(e);
  }
  const Evaluation ev = physics->evaluate(rho, false, nullptr);
  const Eigen::VectorXd &pf = field(ev, "pressure@fluid").values;
  CHECK(pf.minCoeff() == doctest::Approx(p).epsilon(1e-3));
  CHECK(pf.maxCoeff() == doctest::Approx(p).epsilon(1e-3));
  double sum = 0, volume = 0;
  const Eigen::VectorXd &vm = field(ev, "von_mises@wall").values;
  for (int e : probe) {
    sum += vm[e] * mesh->volume_m3[e];
    volume += mesh->volume_m3[e];
  }
  CHECK(sum / volume == doctest::Approx(p).epsilon(0.03).scale(0));
  // The wetted face moves towards the support.
  const Eigen::VectorXd &u = field(ev, "displacement@wall").values;
  double ux = 0;
  int count = 0;
  for (int n = 0; n < mesh->node_count(); ++n)
    if (std::abs(mesh->nodes_m(0, n) - 3e-3) < 1e-9) {
      ux += u[3 * n];
      ++count;
    }
  CHECK(ux / count == doctest::Approx(-p / 100000e6 * 3e-3).epsilon(0.03).scale(0));
}

TEST_CASE("temperature taken from a thermal simulation equals solving it in "
          "place") {
  const CooledWall w;
  const json heat = {
      {"reference_temperature_c", 20.0},
      {"fixtures", json::array({{{"nodes", w.plane(1, 0, 1, 2)},
                                 {"temperature_c", 80.0}}})},
      {"loads", json::array({{{"nodes", w.plane(2, 0, 1, 2)},
                              {"type", "flux"},
                              {"magnitude_w_m2", 9000.0}}})}};
  const json source = {{"name", "heat"}, {"physics", "thermal"},
                       {"weight", 0.0}, {"thermal", heat}};
  json own = w.hot_fire(nullptr, nullptr);
  own["thermal"] = heat;
  const Eigen::VectorXd rho = random_density(w.mesh->element_count(), 23);
  const Evaluation a =
      make_topology_physics(w.problem(w.study(json::object(), json::array({own}))))
          ->evaluate(rho, true, nullptr);
  const Evaluation b =
      make_topology_physics(
          w.problem(w.study(json::object(),
                            {w.hot_fire("heat", nullptr), source})))
          ->evaluate(rho, true, nullptr);
  CHECK(a.evidence["simulations"][0]["objective_value"].get<double>() ==
        doctest::Approx(
            b.evidence["simulations"][0]["objective_value"].get<double>())
            .epsilon(1e-10)
            .scale(0));
  CHECK((a.objective_gradient - b.objective_gradient).cwiseAbs().maxCoeff() <=
        1e-9 * a.objective_gradient.cwiseAbs().maxCoeff());
  REQUIRE(a.constraints.size() == 4);
  for (const Constraint &c : a.constraints) {
    CAPTURE(c.name);
    const Constraint &d = constraint(b, c.name);
    CHECK(c.value == doctest::Approx(d.value).epsilon(1e-10));
    CHECK((c.gradient - d.gradient).cwiseAbs().maxCoeff() <=
          1e-9 * c.gradient.cwiseAbs().maxCoeff());
  }
}

TEST_CASE("objectives: weighted sum, worst case, mass and a fixed "
          "normalization") {
  const CooledWall w;
  const json sims = {w.proof(), w.vibration()};
  const int E = w.mesh->element_count();
  const Eigen::VectorXd start = Eigen::VectorXd::Constant(E, 0.5);
  const Eigen::VectorXd full = Eigen::VectorXd::Ones(E);

  auto sum = make_topology_physics(w.problem(w.study(json::object(), sims)));
  CHECK(sum->evaluate(start, false, nullptr).objective ==
        doctest::Approx(1.4)); // weights 0.4 + 1
  const Evaluation solid = sum->evaluate(full, false, nullptr);
  const json &rows = solid.evidence["simulations"];
  // Full material is stiffer and vibrates higher: both terms improve.
  CHECK(rows[0]["relative_to_start"].get<double>() < 1.0);
  CHECK(rows[1]["relative_to_start"].get<double>() < 1.0);
  CHECK(solid.objective ==
        doctest::Approx(0.4 * rows[0]["relative_to_start"].get<double>() +
                        rows[1]["relative_to_start"].get<double>()));

  // Another evaluator on the design's normalization reports the same value.
  auto other = make_topology_physics(w.problem(w.study(json::object(), sims)));
  other->adopt_normalization(*sum);
  CHECK(other->evaluate(full, false, nullptr).objective ==
        doctest::Approx(solid.objective).epsilon(1e-12));

  auto worst = make_topology_physics(
      w.problem(w.study({{"objective", "worst_case"}}, sims)));
  const double top = worst->evaluate(start, false, nullptr).objective;
  CHECK(top >= 1.0);
  CHECK(top <= 1.0 + std::log(2.0) / kWorstCaseSharpness);

  auto mass = make_topology_physics(
      w.problem(w.study({{"objective", "mass"}}, [&] {
        json s = sims;
        s[0].erase("weight");
        return s;
      }())));
  const Evaluation m = mass->evaluate(start, true, nullptr);
  CHECK(m.objective == doctest::Approx(0.5 * 3 * 1.5 * 1.5 * 1e-9 * 8200)
                           .epsilon(1e-12)
                           .scale(0));
  CHECK((m.objective_gradient - 8200 * w.mesh->volume_m3).norm() == 0.0);
  CHECK(m.constraints.size() == 2);
}

TEST_CASE("one shared design: every simulation's boundaries claim elements") {
  const CooledWall w;
  auto p = w.problem(w.study(json::object(), {w.coolant(), w.proof()}));
  int solid = 0, open = 0;
  for (int e = 0; e < w.mesh->element_count(); ++e)
    for (const Simulation &sim : p->simulations) {
      const ElementRole r = sim.problem->roles.role[e];
      if (r == ElementRole::Design)
        continue;
      CHECK(p->roles.role[e] == r);
      (r == ElementRole::Solid ? solid : open) += 1;
    }
  CHECK(solid > 0);
  CHECK(open > 0);
  // A support on an open port is a contradiction between two simulations.
  json clash = w.proof();
  clash["fixtures"][0]["nodes"] = w.plane(0, 0);
  CHECK(code_of([&] {
          w.problem(w.study(json::object(), {w.coolant(), clash}));
        }) == "port_in_preserve");
}

TEST_CASE("malformed multiphysics studies are refused by name") {
  const CooledWall w;
  auto refused = [&](const json &topology, const json &sims) {
    return code_of([&] { w.problem(w.study(topology, sims)); });
  };
  const json none = json::object();
  CHECK(refused(none, json::array()) == "section_missing");
  CHECK(refused(none, {w.proof(), w.proof()}) == "invalid_input");
  json s = w.proof();
  s["name"] = "a@b";
  CHECK(refused(none, json::array({s})) == "invalid_input");
  s = w.proof();
  s["physics"] = "multiphysics";
  CHECK(refused(none, json::array({s})) == "unknown_physics");
  s = w.proof();
  s["objective"] = "mass";
  CHECK(refused(none, json::array({s})) == "objective_not_applicable");
  s = w.proof();
  s["material"] = {{"density_g_cm3", 1.0}};
  CHECK(refused(none, json::array({s})) == "invalid_material");
  s = w.proof();
  s["weight"] = 0.0;
  CHECK(refused(none, json::array({s})) == "out_of_range");
  s = w.proof();
  s["temperature_from"] = "coolant";
  CHECK(refused(none, {s, w.coolant()}) == "coupling_not_applicable");
  CHECK(refused(none, json::array({w.hot_fire("nowhere", nullptr)})) ==
        "coupling_source_missing");
  CHECK(refused(none, {w.hot_fire("proof", nullptr), w.proof()}) ==
        "coupling_not_applicable");
  s = w.proof();
  s.erase("limits");
  s.erase("weight");
  CHECK(refused({{"objective", "mass"}}, json::array({s})) == "mass_requires_limit");
  CHECK(refused({{"stress_limit_mpa", 5.0}}, json::array({w.proof()})) ==
        "limit_not_applicable");
  json j = w.study(none, json::array({w.proof()}));
  j["fixtures"] = w.held();
  CHECK(code_of([&] { w.problem(j); }) == "section_not_applicable");
}
