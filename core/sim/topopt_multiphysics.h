// Topology optimization: several simulations of one shared design.
//
// A multiphysics Problem holds one density field, one filter, one set of
// ties/regions and a list of Simulations. Each simulation is a complete
// single-physics Problem on the same mesh with its own boundary conditions,
// limits and (optionally) material values, e.g. hot-fire thermal stress with
// hot strength, proof pressure at room temperature, vibration, and coolant
// flow. All of them are solved at every design, and the optimizer sees every
// limit of every simulation at once.
//
// Objective.
//   mass          m = rho_s sum_e V_e rho_e (kg), exact.
//   weighted_sum  sum_i w_i r_i
//   worst_case    KS(r) = r_max + ln(sum_i exp(P (w_i r_i - r_max))) / P over
//                 w_i > 0, P = kWorstCaseSharpness: an upper bound of the
//                 largest term, above it by at most ln(n) / P.
// r_i is simulation i's objective relative to the initial design, always
// smaller-is-better and 1 at the start: J / |J_0| for minimized objectives,
// J_0 / J for maximized ones (frequency, buckling factor). A mean temperature
// is first measured from the coldest prescribed temperature, so the ratio does
// not depend on the zero of the temperature scale.
//
// Coupling. A thermomechanical simulation can take its temperature from a
// thermal or cht simulation and its fluid pressure from a flow or cht one
// (FieldSource). Sources are evaluated first at the same density; gradients go
// back through the source's own adjoint, so they are exact for the coupled
// system. Coupling is one way: deformation does not change heat or flow.
//
// Names. Constraint and field names get the simulation as their suffix:
// "max_von_mises@hot fire", or "max_von_mises@hot fire/case 2" with several
// load cases.
//
// Refusals (ModelError): section_missing, objective_scale_zero (an objective
// that is zero, or not positive when maximized, on the initial design), plus
// every refusal of the member evaluators, prefixed with the simulation's name.
#pragma once

#include "sim/topopt_model.h"

#include <memory>

namespace chudware {
namespace sim {
namespace topology {

inline constexpr double kWorstCaseSharpness = 20.0;

std::unique_ptr<Physics>
make_multiphysics_physics(std::shared_ptr<const Problem> problem);

// The evaluator of any prepared problem, single physics or multiphysics.
// ModelError from the evaluator's own factory.
std::unique_ptr<Physics> make_topology_physics(std::shared_ptr<const Problem>);

} // namespace topology
} // namespace sim
} // namespace chudware
