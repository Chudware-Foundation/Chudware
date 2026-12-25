// core/sim/fea_friction.h — Coulomb friction where parts touch (ContactSpring::friction).
//
// The law at one contact spring, counted from the state the solve started from:
//
//   push     N = k * overlap
//   trial    t = t_start + c k (s - s_start)      s = sideways opening of the pair
//   sticks   while |t| <= mu N
//   slides   beyond that, with the force mu N along t
//
// c = 1 for a pair that is touching at the start. A pair that starts open touches only
// for the last part of its way. The way is taken as a straight line, so c is the overlap over
// the whole approach, and sideways motion before the touch costs nothing.
//
// Friction has no energy, so the solve does not look for a lowest point as frictionless contact
// does. With the pushes in "mu N" held at fixed values it does have one, and it is convex: that
// is what each inner solve steps down. The pushes are then replaced by the ones the solve found,
// until they agree. The answer is taken only when the law above, with the pushes of the final
// state itself, leaves next to nothing out of balance (P16 in SOLVER_VERIFICATION.md).
#pragma once

#include <functional>
#include <utility>
#include <vector>

#include <Eigen/Dense>

namespace chudware::sim {

struct FrictionPair {
    // First of a node's three equations (-1: the node is held), and its weight in the opening.
    std::vector<std::pair<int, double>> opening;
    Eigen::Vector3d normal = Eigen::Vector3d::UnitZ();
    double k = 0.0;     // N/mm, along the normal and sideways while it sticks
    double mu = 0.0;
    double gap0 = 0.0;  // mm, as modelled
    // The state the solve starts from. solve_friction leaves the final state here.
    double start_gap = 0.0;
    Eigen::Vector3d start_slide = Eigen::Vector3d::Zero();
    Eigen::Vector3d start_force = Eigen::Vector3d::Zero();
    double push = 0.0;    // N
    bool slides = false;
    double slip = 0.0;    // mm slid so far, with what the start state had slid
};

struct FrictionProblem {
    Eigen::VectorXd load;
    std::vector<int> held;       // equations that say "does not move": they carry any force
    std::vector<FrictionPair> pairs;
    std::vector<char> touching;  // the first guess; not used with a `start`
    Eigen::VectorXd start;       // empty: at rest. Otherwise a solved state the load moves on from
    int max_passes = 200;        // linear solves
    double load_size = 0.0;      // N; the balance is judged against 0.01 % of it
    double travel_tolerance = 0.0;  // mm the pairs may still move in the last pass
    double model_size = 0.0;     // mm; a larger movement is a part that slid away
    std::function<Eigen::VectorXd(const Eigen::VectorXd&)> elastic_force;
    // Solves (K + sum of the pairs' own 3x3 stiffness) x = b. Symmetric positive definite.
    std::function<bool(const std::vector<Eigen::Matrix3d>&, const Eigen::VectorXd&, Eigen::VectorXd&)>
        solve;
    std::function<bool(int)> next_pass;  // false: cancelled
};

struct FrictionSolution {
    enum class End { Settled, NotSettled, SlidAway, Cancelled, SolverFailed };
    End end = End::NotSettled;
    Eigen::VectorXd u;
    int passes = 0;
    double unbalanced = 0.0;  // N, summed over all nodes
    double allowed = 0.0;     // N, what it had to be under
    double travel = 0.0;      // mm, the farthest a pair moved in the last pass
};

FrictionSolution solve_friction(FrictionProblem& problem);

struct SlidePoint {
    Eigen::Vector3d at, normal, force;
    double push = 0.0, limit = 0.0;  // N
};

// How much of an interface's friction is in use against sliding as one piece, 0 to 1. Over every
// rigid motion that keeps the faces together (shift, spin, slide along a bore) it takes the
// largest ratio of the work of the friction forces to the most friction could do. 1 means the
// whole interface slides. Friction that only balances itself inside the interface counts for
// nothing. -1: the shape of the faces allows no such motion.
double sliding_share(const std::vector<SlidePoint>& points);

}  // namespace chudware::sim
