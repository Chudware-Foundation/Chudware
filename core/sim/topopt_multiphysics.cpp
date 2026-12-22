#include "sim/topopt_multiphysics.h"

#include "sim/topopt_elastic.h"
#include "sim/topopt_flow.h"
#include "sim/topopt_thermal.h"
#include "sim/topopt_thermomechanical.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace chudware {
namespace sim {
namespace topology {

namespace {

using nlohmann::json;

[[noreturn]] void fail(const std::string &code, const std::string &message) {
  throw ModelError(code, message);
}

// Runs fn, naming the simulation in any refusal.
template <class Fn> auto named(const Simulation &sim, Fn &&fn) {
  try {
    return fn();
  } catch (const ModelError &e) {
    fail(e.code(), "simulation '" + sim.name + "': " + e.what());
  }
}

std::string scoped(const std::string &name, const std::string &simulation) {
  const std::size_t at = name.find('@');
  if (at == std::string::npos)
    return name + "@" + simulation;
  return name.substr(0, at) + "@" + simulation + "/" + name.substr(at + 1);
}

class MultiphysicsPhysics final : public Physics {
public:
  explicit MultiphysicsPhysics(std::shared_ptr<const Problem> problem)
      : problem_(std::move(problem)) {
    const auto &sims = problem_->simulations;
    members_.resize(sims.size());
    for (const bool coupled : {false, true})
      for (std::size_t i = 0; i < sims.size(); ++i) {
        const Simulation &sim = sims[i];
        if ((sim.temperature_from >= 0 || sim.pressure_from >= 0) != coupled)
          continue;
        members_[i].physics = named(sim, [&] { return make_member(sim); });
        members_[i].zero = objective_zero(*sim.problem);
        order_.push_back(i);
      }
    formulation_ = std::string("shared-density multiphysics, objective ") +
                   to_string(problem_->settings.objective);
    for (std::size_t i = 0; i < sims.size(); ++i)
      formulation_ += "; [" + sims[i].name + "] " +
                      members_[i].physics->formulation();
  }

  PhysicsKind kind() const override { return PhysicsKind::Multiphysics; }
  std::string formulation() const override { return formulation_; }

  void adopt_normalization(const Physics &design) override {
    const auto *other = dynamic_cast<const MultiphysicsPhysics *>(&design);
    if (!other || other->members_.size() != members_.size())
      fail("physics_mismatch", "normalization needs the same simulations");
    for (std::size_t i = 0; i < members_.size(); ++i)
      members_[i].scale = other->members_[i].scale;
    normalized_ = other->normalized_;
  }

  Evaluation evaluate(const Eigen::VectorXd &rho, bool derivatives,
                      const std::atomic<bool> *cancel) override {
    check_density(*problem_, rho);
    const auto &sims = problem_->simulations;
    const std::size_t n = sims.size();
    // Sources first: a coupled member reads them at this same density.
    std::vector<Evaluation> parts(n);
    for (std::size_t i : order_)
      parts[i] = named(sims[i], [&] {
        return members_[i].physics->evaluate(rho, derivatives, cancel);
      });
    if (!normalized_)
      normalize(parts);

    Evaluation ev;
    ev.derivatives = derivatives;
    json rows = json::array();
    std::vector<double> ratio(n), slope(n);
    for (std::size_t i = 0; i < n; ++i) {
      const Member &m = members_[i];
      const double J = parts[i].objective - m.zero;
      if (maximized(i)) {
        if (!(J > 0))
          fail("objective_scale_zero",
               "simulation '" + sims[i].name + "': objective is not positive");
        ratio[i] = m.scale / J;
        slope[i] = -m.scale / (J * J);
      } else {
        ratio[i] = J / m.scale;
        slope[i] = 1.0 / m.scale;
      }
    }
    combine(rho, parts, ratio, slope, derivatives, ev);

    for (std::size_t i = 0; i < n; ++i) {
      const Simulation &sim = sims[i];
      json row = {
          {"name", sim.name},
          {"physics", to_string(sim.problem->settings.physics)},
          {"objective", to_string(sim.problem->settings.objective)},
          {"objective_value", parts[i].objective},
          {"objective_unit", parts[i].objective_unit},
          {"relative_to_start", ratio[i]},
          {"weight", sim.weight},
          {"temperature_from", source_name(sim.temperature_from)},
          {"pressure_from", source_name(sim.pressure_from)},
          {"evidence", std::move(parts[i].evidence)}};
      rows.push_back(std::move(row));
      for (Constraint &c : parts[i].constraints) {
        c.name = scoped(c.name, sim.name);
        ev.constraints.push_back(std::move(c));
      }
      for (Field &f : parts[i].fields) {
        f.name = scoped(f.name, sim.name);
        ev.fields.push_back(std::move(f));
      }
    }
    ev.evidence = {{"formulation", formulation_},
                   {"simulations", std::move(rows)}};
    return ev;
  }

private:
  struct Member {
    std::unique_ptr<Physics> physics;
    double zero = 0;  // subtracted before normalizing (temperatures)
    double scale = 1; // |objective - zero| of the initial design
  };

  const FieldSource *source(int index) const {
    return index < 0 ? nullptr : members_[index].physics->field_source();
  }
  json source_name(int index) const {
    return index < 0 ? json(nullptr) : json(problem_->simulations[index].name);
  }
  bool maximized(std::size_t i) const {
    return objective_sense(
               problem_->simulations[i].problem->settings.objective) ==
           ObjectiveSense::Maximize;
  }

  std::unique_ptr<Physics> make_member(const Simulation &sim) const {
    if (sim.problem->settings.physics == PhysicsKind::Thermomechanical)
      return make_thermomechanical_physics(sim.problem,
                                           source(sim.temperature_from),
                                           source(sim.pressure_from));
    return make_topology_physics(sim.problem);
  }

  static double objective_zero(const Problem &p) {
    if (p.settings.objective != ObjectiveKind::MeanTemperature)
      return 0.0;
    double cold = std::numeric_limits<double>::infinity();
    for (int k = 0; k < p.thermal->fixed.size(); ++k)
      if (p.mesh->node_referenced[p.thermal->fixed.dofs[k]])
        cold = std::min(cold, p.thermal->fixed.values[k]);
    return std::isfinite(cold) ? cold : 0.0;
  }

  void normalize(const std::vector<Evaluation> &parts) {
    for (std::size_t i = 0; i < parts.size(); ++i) {
      const double J = parts[i].objective - members_[i].zero;
      if (!std::isfinite(J) || !(std::abs(J) > 1e-300) ||
          (maximized(i) && !(J > 0)))
        fail("objective_scale_zero",
             "simulation '" + problem_->simulations[i].name +
                 "': objective is zero or invalid on the initial design");
      members_[i].scale = std::abs(J);
    }
    normalized_ = true;
  }

  void combine(const Eigen::VectorXd &rho, const std::vector<Evaluation> &parts,
               const std::vector<double> &ratio,
               const std::vector<double> &slope, bool derivatives,
               Evaluation &ev) const {
    const TetMesh &mesh = *problem_->mesh;
    if (problem_->settings.objective == ObjectiveKind::Mass) {
      const double density = *problem_->material.density_kg_m3;
      ev.objective_unit = "kg";
      ev.objective = density * mesh.volume_m3.dot(rho);
      if (derivatives)
        ev.objective_gradient = density * mesh.volume_m3;
      return;
    }
    const auto &sims = problem_->simulations;
    std::vector<double> share(parts.size(), 0.0); // d objective / d ratio
    ev.objective_unit = "-";
    if (problem_->settings.objective == ObjectiveKind::WeightedSum) {
      for (std::size_t i = 0; i < parts.size(); ++i) {
        ev.objective += sims[i].weight * ratio[i];
        share[i] = sims[i].weight;
      }
    } else {
      double top = -std::numeric_limits<double>::infinity(), sum = 0;
      for (std::size_t i = 0; i < parts.size(); ++i)
        if (sims[i].weight > 0)
          top = std::max(top, sims[i].weight * ratio[i]);
      for (std::size_t i = 0; i < parts.size(); ++i)
        if (sims[i].weight > 0) {
          share[i] = std::exp(kWorstCaseSharpness *
                              (sims[i].weight * ratio[i] - top));
          sum += share[i];
        }
      for (std::size_t i = 0; i < parts.size(); ++i)
        share[i] *= sims[i].weight / sum;
      ev.objective = top + std::log(sum) / kWorstCaseSharpness;
    }
    if (!derivatives)
      return;
    ev.objective_gradient.setZero(mesh.element_count());
    for (std::size_t i = 0; i < parts.size(); ++i)
      if (share[i] != 0.0)
        ev.objective_gradient +=
            (share[i] * slope[i]) * parts[i].objective_gradient;
  }

  std::shared_ptr<const Problem> problem_;
  std::vector<Member> members_;
  std::vector<std::size_t> order_; // sources before the members that use them
  bool normalized_ = false;
  std::string formulation_;
};

} // namespace

std::unique_ptr<Physics>
make_multiphysics_physics(std::shared_ptr<const Problem> problem) {
  if (!problem || !problem->mesh)
    fail("invalid_input", "multiphysics needs a prepared problem with a mesh");
  if (problem->settings.physics != PhysicsKind::Multiphysics)
    fail("physics_mismatch",
         std::string("the multiphysics evaluator does not serve ") +
             to_string(problem->settings.physics));
  if (problem->simulations.empty())
    fail("section_missing", "multiphysics needs simulations");
  return std::make_unique<MultiphysicsPhysics>(std::move(problem));
}

std::unique_ptr<Physics>
make_topology_physics(std::shared_ptr<const Problem> problem) {
  if (!problem)
    throw ModelError("invalid_input", "no prepared topology problem");
  switch (problem->settings.physics) {
  case PhysicsKind::Structural:
    return make_structural_physics(std::move(problem));
  case PhysicsKind::Modal:
  case PhysicsKind::Buckling:
    return make_spectral_physics(std::move(problem));
  case PhysicsKind::Thermal:
    return make_thermal_physics(std::move(problem));
  case PhysicsKind::Flow:
  case PhysicsKind::Cht:
    return make_flow_physics(std::move(problem));
  case PhysicsKind::Thermomechanical:
    return make_thermomechanical_physics(std::move(problem));
  case PhysicsKind::Multiphysics:
    return make_multiphysics_physics(std::move(problem));
  }
  throw ModelError("unknown_physics", "physics has no evaluator");
}

} // namespace topology
} // namespace sim
} // namespace chudware
