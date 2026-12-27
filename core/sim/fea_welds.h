// core/sim/fea_welds.h — welds in a static study (study.welds, contracts/design_calc.md).
//
// A weld is a line where two parts meet. Along it the parts are tied together, in a strip half
// as wide as a fillet weld's leg or as deep as a butt weld; the rest of the faces only touch.
// What the ties carry is the load on the weld, judged with the same allowed stresses as the
// hand calculators (mechanical/welds.h).
//
// The heat-affected zone is the metal within a distance of that line: it keeps its stiffness
// and gets the lower yield strength of welded metal, so the safety factor shows the softening.
// On a part whose welds are already modelled as one solid there is nothing to tie, and a weld
// line marks the softened zone only.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <Eigen/Dense>
#include <nlohmann/json.hpp>

#include "mechanical/welds.h"
#include "sim/fea_contact.h"
#include "sim/fea_static.h"

namespace chudware::sim {

struct WeldSpec {
    std::string name, process;
    std::vector<Eigen::Vector3d> path;
    std::vector<double> at;  // path length up to each point
    bool butt = false;
    double size = 0.0;       // leg of a fillet weld, depth of a butt weld, mm
    double thickness = 0.0;  // of the welded metal, for how much it softens
    bool thickness_given = false;  // otherwise it is the weld size, a guess on the thin side
    double filler = 0.0, haz_yield = 0.0;  // MPa; zero: from the material
};

// {"path": [[x,y,z], ...], "type"?: "fillet"|"butt", "leg_mm" | "depth_mm", "thickness_mm"?,
//  "process"?, "filler_mpa"?, "haz_yield_mpa"?, "name"?}. False with a reason a user can act on.
bool parse_welds(const nlohmann::json& welds, std::vector<WeldSpec>& out, std::string& error);

// Where a weld can crack or break, and what is read there. All of it is linear in the movement of the mesh. Stress in
// MPa, forces on the weld in N/mm.
struct WeldSpots {
    struct Edge {  // of the bead, continued from the plate beside it
        Eigen::Vector3d at, across, along;
        double thickness;
        bool coarse;
        std::vector<std::pair<int, double>> stress;  // nodes, and the share of their stress
    };
    struct Throat {  // an end of a nearly straight piece
        Eigen::Vector3d at, normal;
        struct Pull {  // for the movement of one node
            int node;
            Eigen::Matrix3d force;
            Eigen::RowVector3d bending;
        };
        std::vector<Pull> pull;
        Eigen::Vector3d force(const double* movement) const;
        double bending(const double* movement) const;  // N mm per mm of weld, about the middle of its depth
    };
    std::string name;
    bool butt = false, aluminum = false, tied = false;
    bool through = true;    // a butt weld as deep as the plate; every fillet weld
    double size = 0.0;      // leg or depth
    double allowed = 0.0;   // of the stress in the weld, and of that beside it, of a steady load; needs FeaWelds::soften
    double base_allowed = 0.0;
    std::vector<Edge> edge;
    std::vector<Throat> throat;
    int unread = 0;         // edges where the part ends too close to read its stress
    std::vector<int> nodes; // under the bead
};

class FeaWelds {
public:
    FeaWelds(std::vector<WeldSpec> specs, const std::vector<double>& points, const std::vector<int>& elements,
             int nodes_per_elem);

    // A weld line that is nowhere near the parts, or "".
    const std::string& error() const { return error_; }
    // Whether a surface node here belongs to a weld.
    bool ties(const double* p) const { return !welds_at(Eigen::Vector3d(p[0], p[1], p[2])).empty(); }
    // Takes the ties the pairing made. With `separate_parts`, a weld that joined nothing is an
    // error, returned as text.
    std::string joined(const ContactCandidateSet& pairs, bool separate_parts);

    using MaterialOf = std::function<mechanical::CalcMaterial(int node)>;
    // Lowers the yield strength of the elements in each heat-affected zone. `table` stays empty
    // when welding takes nothing from this metal.
    void soften(const MaterialOf& material_of, const FeaMaterial& single, FeaMaterials& table);

    // Nodes covered by the weld beads, for FeaContactOptions::weld_nodes. The bead itself is not in
    // the mesh. A part that is mostly covered keeps all its nodes: too little would be left to judge.
    std::vector<int> under_beads() const;

    nlohmann::json report(const FeaStaticResult& result, const ContactCandidateSet& pairs,
                          const FeaMaterials& table, double yield_mpa, const std::vector<int>& fixed_nodes) const;

    // For a fatigue life: the stress along both edges of each weld, continued from the plate beside it, and the force
    // on the weld for each millimetre. All of it grows with the load. Ten-node tets only.
    nlohmann::json sites(const FeaStaticResult& result, const ContactCandidateSet& pairs) const;
    std::vector<WeldSpots> spots(const ContactCandidateSet& pairs) const;

    // About how much energy each fillet weld takes up as the parts turn about its line. A weld on one side only is a hinge,
    // and how stiff that is depends on the bead, which is not in the mesh. Zero where another weld off that line braces it.
    std::vector<double> hinge_energy(const std::vector<double>& movement, const ContactCandidateSet& pairs, double E_mpa) const;

private:
    std::vector<WeldSpots::Throat> throats(std::size_t weld, const ContactCandidateSet& pairs) const;
    bool braced(std::size_t weld) const;
    double allowed(std::size_t weld) const;
    double base_allowed(std::size_t weld) const;

    struct Near {  // distance from one weld's line, and where along it
        double distance, at;
    };
    struct Weld {
        double h = 0.0, reach = 0.0;       // element size there; half width of the tied strip
        Eigen::Vector3d low, high;
        std::vector<std::pair<std::size_t, double>> ties;  // index into ContactCandidateSet::bonded, share
        std::vector<int> parts;            // mesh components it joins; empty: one solid
        mechanical::HazStrength haz;       // of the weaker part
        double haz_reach = 0.0, base_yield = 0.0;
    };
    Near nearest(std::size_t weld, const Eigen::Vector3d& p) const;
    // The welds that hold this point: the closest one, or several equally close.
    std::vector<std::size_t> welds_at(const Eigen::Vector3d& p) const;
    bool in_part(const Weld& w, std::size_t element) const;

    std::vector<WeldSpec> specs_;
    std::vector<Weld> welds_;
    const std::vector<double>& points_;
    const std::vector<int>& elements_;
    std::size_t stride_;
    std::vector<Eigen::Vector3d> centres_;
    std::vector<int> component_;
    std::string error_;
};

// What is left of a weld's fatigue strength at the edge of a plate this thick, IIW-1823-07.
double weld_thickness_factor(double thickness_mm, bool butt);

// The welds under one load of a cycle: `factor` times what FeaWelds::sites found.
struct WeldState {
    const nlohmann::json* sites;
    double factor;
};
// The life of each weld from its largest stress range between two of the states, by IIW-1823-07.
nlohmann::json weld_lives(const std::vector<WeldState>& states, const std::vector<std::pair<std::size_t, std::size_t>>& ranges,
                          double E_mpa);

}  // namespace chudware::sim
