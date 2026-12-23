// Validated direct-stiffness 3D frame solver.
//
//   * implicit legacy footing/lowest-node fixity or explicit per-DOF supports
//   * statically condensed member-end releases
//   * point and distributed loads in normalized GLOBAL directions
//   * linear-static ASCE 7 load combinations with rank-based instability checks
//   * member force/deflection axis diagnostics and support reactions
//
// Beam fixed-end and segment equations follow PyNite's Member3D, BeamSegY/Z,
// and FixedEndReactions formulations. Canonical units are N · mm · MPa.
#pragma once

#include <array>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "structural/model.h"

namespace chudware::structural {

struct AnalysisRow {
    std::string element_id;
    std::string combo;
    double axial_n = 0.0;        // +tension
    double shear_n = 0.0;        // governing signed local-y/local-z shear
    double moment_nmm = 0.0;     // governing signed local-y/local-z moment
    double deflection_mm = 0.0;  // governing signed local-y/local-z deflection
    // Additive diagnostics retain the two section-axis components needed for
    // biaxial stress checks without changing the legacy governing channels.
    double shear_y_n = 0.0;
    double shear_z_n = 0.0;
    double moment_y_nmm = 0.0;
    double moment_z_nmm = 0.0;
    double deflection_y_mm = 0.0;
    double deflection_z_mm = 0.0;
    // Largest tension (+) and largest compression (-) anywhere along the member.
    double axial_max_n = 0.0;
    double axial_min_n = 0.0;
    double torsion_nmm = 0.0;
    // Both ends are held sideways by supports, so the member cannot sway.
    bool ends_laterally_supported = false;
    // Largest deflection measured from the straight line between the member's ends.
    double deflection_from_chord_mm = 0.0;

    nlohmann::json to_dict() const;
};

struct ReactionRow {
    std::string combo;
    double x_mm = 0.0, y_mm = 0.0, z_mm = 0.0;
    double fx_n = 0.0, fy_n = 0.0, fz_n = 0.0;
    double mx_nmm = 0.0, my_nmm = 0.0, mz_nmm = 0.0;

    nlohmann::json to_dict() const;
};

// Second-order elastic analysis: equilibrium on the displaced joints (P-Delta),
// with cubic elements, so a member's own bowing between its ends is only partly
// covered; split the member to capture it.
struct AnalysisOptions {
    bool second_order = false;
    // Direct analysis method, ANSI/AISC 360-16 C2: 0.8 of every stiffness, tau_b on
    // bending, and sideways loads of 0.002 of the gravity load at each joint.
    bool design_stiffness = false;
    std::array<double, 3> down{0.0, 0.0, -1.0};
    std::array<double, 3> sway{0.0, 0.0, 0.0};  // direction of the 0.002 loads
};

// The frame buckles: at `load_factor` times the combination it has no stiffness left.
struct FrameInstability : std::runtime_error {
    FrameInstability(const std::string& combo_name, double factor);
    std::string combo;
    double load_factor;
};

// End-to-end analysis (mirrors analysis.analyze_doc): build the frame model
// from the doc, apply its contract load cases, solve each combo, and return
// one row per member per combo (member order = doc element order).
// Throws std::invalid_argument (schema/model errors) / std::runtime_error
// (singular stiffness) / FrameInstability (second-order only).
std::vector<AnalysisRow> analyze_doc(
    const StructureDoc& doc, const std::vector<LoadCombo>& combos,
    std::vector<ReactionRow>* reactions = nullptr, const AnalysisOptions& options = {});

// Where the straight run of members through one member is braced. A joint counts only
// for the direction in which the rest of the structure, without the run's bending, really
// stops it.
struct MemberRun {
    struct Joint {
        double at_mm;
        // Movement per newton, mm/N, along the member's local y and z; and along local z
        // when only supports and members framing in sideways to the web are counted.
        double give_y, give_z, give_flange;
    };
    std::vector<int> members;  // indices into doc.elements, sorted
    std::vector<Joint> joints;
    double length_mm = 0.0, start_mm = 0.0, end_mm = 0.0;  // the run; this member within it
    double depth_mm = 0.0;
    std::array<double, 3> axis{};
};
std::vector<MemberRun> find_runs(const StructureDoc& doc);

struct BracedLengths {
    double major_mm = 0.0;   // column buckling about the major axis (movement along local y)
    double minor_mm = 0.0;   // about the minor axis (movement along local z)
    double flange_mm = 0.0;  // between braces of a beam's compression flange
};
// Per member, for the forces in `rows` (one row per element, in document order). A joint
// is a brace when it has the stiffness ANSI/AISC 360-16 Appendix 6 asks of a point brace
// that holds every member parallel to the run. `allowable_stress`: ASD load level.
std::vector<BracedLengths> braced_lengths(const std::vector<MemberRun>& runs,
                                          const std::vector<AnalysisRow>& rows,
                                          bool allowable_stress);

}  // namespace chudware::structural
