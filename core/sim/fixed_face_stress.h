// The stress at a rigidly fixed face. The reported peak leaves out the two rows of elements beside
// fixed nodes, because an ideal clamp makes the stress at its edge depend on the mesh. On a
// cantilever or a clamped plate the real peak is exactly there. This reads it from the field
// outside those rows, as weld design codes read a hot-spot stress: along straight lines into the
// part, at two distances, continued to the face.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace chudware::sim {

struct FixedFaceStress {
    double von_mises_mpa = 0.0;  // 0: no line into the part could be read
    int node = -1;               // where, on a fixed face
    double tension_mpa = 0.0;    // the largest pull in any direction there or elsewhere on a fixed face (tension_of)
    double min_fos = 15.0;       // lowest yield over stress, 0 to 15
    std::vector<std::pair<int, double>> from;  // the nodes it was read from, and how often an error of the stress there counts in it
    std::array<double, 3> nearer{};  // the nearer of the two points it was read at
    double curve = 1.0;          // the stress there on a curve through a third distance over von_mises_mpa, 1 at least
    // The stress at the edge of a fixed face that the forces of the clamp give, 0 where they give none, with its node, pull
    // and lowest safety factor. See clamp_force_stress in the .cpp.
    double forces_mpa = 0.0;
    int forces_node = -1;
    double forces_tension_mpa = 0.0;
    double forces_min_fos = 15.0;
    double forces_error_percent = 0.0;  // of it, on elements this coarse
    bool astray = false;         // the line led into metal that something else stresses, so a node near the clamp gave von_mises_mpa
    bool too_coarse = false;     // read where the elements are larger than the part is thick
    // Per node: 1 on a fixed face that has at least one line that could be read.
    std::vector<std::uint8_t> read;
};

// Ten-node tets only. `stress` is the averaged nodal tensor: xx, yy, zz, xy, yz, xz.
// `yield_of` gives the yield strength at a node, 0 where none is known. `held_force`: the force of the clamp on each node,
// three numbers a node, empty where it is not known. `poisson_of`: Poisson's ratio at a node, none for a heated part.
FixedFaceStress fixed_face_stress(const std::vector<double>& points, const std::vector<int>& tets,
                                  const std::vector<int>& fixed_nodes,
                                  const std::array<const std::vector<double>*, 6>& stress,
                                  const std::function<double(int)>& yield_of,
                                  const std::vector<double>& held_force = {},
                                  const std::function<double(int)>& poisson_of = {});

// How much of a stress `read` at a fixed face counts when `highest` is the highest of all nodes. On coarse elements the
// averaged stress misses the peak of a plain clamp, and the reading came out up to 1.16 times as high and within 5 % of
// theory. Where a hole, a dip or a groove is close, the line runs through its stress and lands up to 1.84 times as
// high, and then only what the nodes show counts. `at_clamp`: the highest node is beside the clamp and no such feature.
// Elements larger than the part is thick have that node outside the rows beside the clamp (`too_coarse`).
// The bending of a plate falls off in a curve, so the straight line of a coarse mesh ends too low. `curve` raises it, up to
// the same limit: beside a hole or a dip the curve overshoots even more than the line.
inline double believed_at_face(double read, double highest, bool at_clamp, bool too_coarse, double curve = 1.0) {
    const double limit = (at_clamp ? 1.2 : too_coarse ? 1.05 : 1.0) * highest;
    return read > limit ? highest : std::max(read, std::min(read * curve, limit));
}

// The highest stress at the fixed faces, for the mesh error of a peak.
struct HeldPeak {
    double mpa = 0.0;
    const std::vector<std::pair<int, double>>& from;  // FixedFaceStress::from, empty where the forces of the clamp gave it
    double curve = 1.0;
    double forces_error_percent = 0.0;
};
// How far the mesh can throw the highest stress of a part off, in percent of it: the scatter of the stress where it is within a tenth
// of the peak. At one node alone it can vanish by symmetry. NaN where nothing counts. `counts`: whether a node does, `stress` and
// `scatter` in MPa. A peak at a fixed face is read from the stress further in. That multiplies the error there, and the reading itself
// is up to about 5 % off theory (docs/simulation/SOLVER_VERIFICATION.md, "The stress at a fixed face").
double peak_error_percent(const std::vector<double>& points, const std::function<bool(std::size_t)>& counts,
                          const std::function<double(std::size_t)>& stress, const std::function<double(std::size_t)>& scatter,
                          const HeldPeak& held);

// Whether the stress at the clamp nearest to `node` was read, no farther than one element `edge_mm` past the nearest
// fixed node, which goes to `nearest`. Where it was not, nobody can tell how much of the stress in the left-out rows is
// real.
bool clamp_was_read(const std::vector<double>& points, const std::vector<int>& fixed_nodes,
                    const std::vector<std::uint8_t>& read, std::size_t node, double edge_mm, int& nearest);

// The left-out node beside a fixed face with the highest stress that is well above that of the face anywhere near it,
// -1 for none. The clamp's own error is highest at the face, so this is likely a hole, a notch or a dip in the part. When
// no stress in the whole part is higher, it surely is. Not where the face could not be read.
int stressed_beside_clamp(const std::vector<int>& tets, const std::vector<double>& von_mises,
                          const std::vector<int>& fixed_nodes, const std::vector<std::uint8_t>& counted,
                          const FixedFaceStress& at_face);
// Whether that node, when it has the highest stress of the whole part, counts instead of the reading at the face. Not where
// the two agree: on coarse elements the bending of a plain bar peaks a node away from its clamp.
inline bool counts_beside_clamp(double highest, double at_face, double elsewhere) {
    return at_face >= highest || highest > 1.05 * std::max(at_face, elsewhere);
}

// The share of its stress that counts at each node beside a fixed face, where the field grows with every finer mesh:
// as much as `at_face` allows. Where `at_face` is above every node, its own node gets a share above 1 instead. Only
// nodes with a share other than 1 are listed. A node keeps its full stress where the
// face near it could not be read, and where it is stressed more than that face, because then it is no error of the
// clamp but a hole or a corner. `counted` is 0 in the rows beside fixed nodes.
struct ClampShares {
    std::vector<int> nodes;
    std::vector<double> shares;
};
ClampShares clamp_shares(const std::vector<int>& tets, const std::vector<double>& von_mises,
                         const std::vector<int>& fixed_nodes, const std::vector<std::uint8_t>& counted,
                         const FixedFaceStress& at_face);

}  // namespace chudware::sim
