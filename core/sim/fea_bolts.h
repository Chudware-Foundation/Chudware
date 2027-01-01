// core/sim/fea_bolts.h — preloaded bolts in a contact study (study.bolts, contracts/design_calc.md).
//
// The bolt is not meshed. Its head and nut seats are coupled to the clamped parts and joined
// by a spring with the real stiffness of that bolt, from the same thread and grade tables the
// hand calculators use (mechanical/fasteners.h). Two solves follow the two things that happen
// to a real joint: it is tightened to the preload with no other load, then the working loads
// act while the bolt keeps the length it had. So the bolt picks up only its share of a pull,
// the parts lose clamp, and an overloaded joint opens, none of it assumed.
//
// Clamped faces grip instead of sliding freely; the friction that takes is reported against
// what the clamp can supply, which is the test of whether the grip was real.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

#include <Eigen/Dense>
#include <nlohmann/json.hpp>

#include "sim/fea_static.h"
#include "sim/mesher.h"

namespace chudware::sim {

constexpr double kBoltPi = 3.14159265358979323846;

struct BoltSpec {
    std::string name, size, grade;
    Eigen::Vector3d head = Eigen::Vector3d::Zero();  // on the bolt axis, on the face under the head
    Eigen::Vector3d nut = Eigen::Vector3d::Zero();   // the same under the nut, or where the thread starts
    bool tapped = false;
    double d = 0.0, seat_radius = 0.0, engagement = 0.0;  // mm
    double preload = 0.0, area = 0.0, proof = 0.0;        // N, mm^2, MPa
    double k_axial = 0.0, k_side = 0.0;                   // N/mm
    double k_bend = 0.0, k_twist = 0.0;                   // N mm per radian
    double length = 0.0;                                  // mm between the seats that hold it
    double endurance = 0.0;                               // MPa: how far its stress may swing each way, for ever
    std::vector<double> joints_mm;                        // how far below the head the faces it clamps meet, where that is known

    double section_modulus() const { return area * std::sqrt(area / kBoltPi) / 4.0; }  // of the thread, mm^3
};

// Finer elements under every head and nut, where the stress beside a bolt rises within a fraction of the seat: `across`
// of them from the axis to the edge of the seat. Six, because fewer read about 6 % low beside it and more change little
// (docs/simulation/SOLVER_VERIFICATION.md, "The metal under a tight bolt"). Around the hole in every joint too, where thin
// parts press hardest, as long as the seats keep 4 elements.
constexpr double kSeatElements = 6.0;
// The bolts share `nodes`. A study whose frequencies follow, or with friction or yielding, needs the direct solver, which
// has no memory for more.
constexpr double kSeatNodes = 100000.0, kSeatNodesStatic = 200000.0;
// Asked for this many, they take what the elements around the holes need beside seats of 4 elements, and otherwise no more than
// kSeatNodesStatic: 17 M5 bolts with one joint each keep them.
constexpr double kSeatNodesMost = 400000.0;
MeshLocalRefine finer_seats(const std::vector<BoltSpec>& bolts, double across = kSeatElements, double nodes = kSeatNodes,
                             bool rims = false);  // rims: still smaller ones at the edge of the holes between thin plates

// The friction between bolted faces when the study gives none.
inline constexpr double kBoltFriction = 0.15;

// {"head", "nut", "size", "grade"?, "preload_n"? | "torque_nm"? + "nut_factor"?, "tapped"?,
//  "engagement_mm"?, "washers"?, "name"?}. False with a reason a user can act on.
bool parse_bolts(const nlohmann::json& bolts, std::vector<BoltSpec>& out, std::string& error);

// The bending moment at both ends of a bolt, N mm about its two side directions, from the side force and the moment in
// the middle.
inline std::array<Eigen::Vector2d, 2> end_moments(double length, const Eigen::Vector2d& side_n, const Eigen::Vector2d& middle_nmm) {
    const Eigen::Vector2d lever = 0.5 * length * Eigen::Vector2d(-side_n.y(), side_n.x());
    return {middle_nmm + lever, middle_nmm - lever};
}

// How much of a round bar is used by a pull and a bending moment together, as a share of what makes it yield all through:
// `pull` in shares of area * strength, `bending` in shares of section modulus * strength. Without bending it is `pull`.
inline double pull_and_bending(double pull, double bending) {
    const double m = bending * 3.0 * kBoltPi / 16.0;  // all through, a round bar carries 16 / (3 pi) of its elastic moment
    if (!(m > 1e-9 * std::abs(pull))) return pull;
    if (!(pull > 0.0)) return m;
    // Yielding all through, the bar carries (2 t + sin 2 t) / pi of its pull beside cos^3 t of its moment.
    const auto carries = [](double t) { return (2.0 * t + std::sin(2.0 * t)) / kBoltPi; };
    double low = 0.0, high = 0.5 * kBoltPi;
    for (int i = 0; i < 60; ++i) {
        const double t = 0.5 * (low + high);
        (pull * std::pow(std::cos(t), 3) > m * carries(t) ? low : high) = t;
    }
    return std::hypot(pull, m) / std::hypot(carries(low), std::pow(std::cos(low), 3));
}

// The disc a bolt head, nut or washer presses on; the hole in the part is not in it.
struct BoltSeat {
    Eigen::Vector3d centre, axis;
    double radius;  // mm
};

// Area each node carries on the exterior faces lying wholly inside a node set (n values), or on
// the part of those faces that a seat covers.
using FaceWeights = std::function<std::vector<double>(const std::unordered_set<int>&, const BoltSeat*)>;

// How many nodes under each head of `bolts` bolts go into the matrix, which couples each with every other. The solver of a
// static study makes up for what those leave out; that of the joint while it is shaken (TightJoint) does not.
std::size_t seat_nodes_in_matrix(std::size_t bolts, bool shaken);

// Ties the bolt to its two seats, ready for the tightening solve, with at most `in_matrix` nodes of each in FeaBolt::few.
bool seat_bolt(const BoltSpec& spec, const std::vector<double>& points, const FaceWeights& weights, std::size_t in_matrix,
               FeaBolt& out, std::string& error);

// The tightened and loaded joint as springs, for motions too small to open it or make it slide: every contact point that is
// pressed holds in all directions, one that slides only along its normal, and the bolts pull as they do.
struct TightJoint {
    std::vector<RowSpring> springs;
    double pressed_mm2 = 0.0, touching_mm2 = 0.0;  // of the faces that can touch

    // What it carries, for judging whether a motion is that small.
    struct Point {  // between faces that the bolts clamp, pressed together or not
        std::vector<std::pair<int, double>> opening;  // node, weight
        double k = 0.0;                               // N/mm
        Eigen::Vector3d normal, arm;                  // arm: from the axis of the nearest bolt, mm
        int face = 0, bolt = 0;                       // of `faces`, and the nearest of `bolts`
        double press_n = 0.0, area_mm2 = 0.0;         // below zero: open, and this much is missing until it touches
        bool slides = false;
        bool apart = false;  // a gap in the drawing, which no bolt has closed
    };
    struct Grip {                                             // around one bolt
        Eigen::Vector4d steady_n = Eigen::Vector4d::Zero();   // what the steady loads ask of it: the force, and the twist over arm_mm
        double arm_mm = 0.0;                                  // where the friction acts, on average
    };
    struct Face {
        int group = 0;
        double tightened_n = 0.0, clamp_n = 0.0;  // clamp before the steady loads and with them
        double friction = 0.0;
        std::vector<Grip> grips;  // one per bolt
    };
    struct Bolt {
        std::string name;
        FeaBolt seat;
        Eigen::Vector3d axis, head;
        double pull_n = 0.0, area_mm2 = 0.0, section_mm3 = 0.0, length = 0.0, proof_mpa = 0.0, endurance_mpa = 0.0;
        Eigen::Vector2d side_n = Eigen::Vector2d::Zero();
        std::array<Eigen::Vector2d, 2> bend_nmm = {Eigen::Vector2d::Zero(), Eigen::Vector2d::Zero()};  // at head and nut
    };
    std::vector<Point> points;
    std::vector<Face> faces;
    std::vector<Bolt> bolts;
};

// Whether a point lies in the metal that a tight bolt presses together: under the head and nut and in the cone that opens from there.
bool pressed_by_bolt(const Eigen::Vector3d& at, const std::vector<BoltSpec>& specs);

// The same springs with the clamped faces held together wherever they lie on each other, also where the bolts leave them
// free or let them slide. Real faces are never quite flat, so a joint is stiffer than `springs` and softer than this.
std::vector<RowSpring> joined_all_over(const TightJoint& joint);

// Around the solves of one study at several loads: the joint is as tight at each of them, so it is tightened once. A load also starts from
// what touches at the nearest load before it. That changes the way to the answer and not the answer. solve_bolted finds it on its own
// thread. One inside another does nothing.
class SameJoint {
public:
    SameJoint();
    ~SameJoint();
    SameJoint(const SameJoint&) = delete;
    SameJoint& operator=(const SameJoint&) = delete;

private:
    bool first_;
};

// Tighten, then load. `report` gets the result's "bolts" block; `tightened` the contact state
// before the working loads. With no working load the tightened state is the answer.
FeaStaticResult solve_bolted(const std::vector<double>& points, const std::vector<int>& tets, double E_mpa,
                             double nu, double yield_mpa, const std::vector<int>& fixed_nodes,
                             const std::vector<double>& nodal_forces, int nodes_per_elem,
                             const std::vector<BondSpring>& bond_springs,
                             const std::vector<ContactSpring>& contact_springs, FeaContactOptions options,
                             const std::vector<BoltSpec>& specs, std::vector<FeaBolt> bolts, double friction,
                             FeaContactReport& tightened, FeaContactReport& loaded, nlohmann::json& report,
                             const SimCancelToken& cancel_token = {}, const FeaMaterials& materials = {},
                             const std::vector<int>& roller_dofs = {}, TightJoint* joint = nullptr);

}  // namespace chudware::sim
