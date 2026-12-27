// The stress at a rigidly fixed face. The reported peak leaves out the two rows of elements beside
// fixed nodes, because an ideal clamp makes the stress at its edge depend on the mesh. On a
// cantilever or a clamped plate the real peak is exactly there. This reads it from the field
// outside those rows, as weld design codes read a hot-spot stress: along straight lines into the
// part, at two distances, continued to the face.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace chudware::sim {

struct FixedFaceStress {
    double von_mises_mpa = 0.0;  // 0: no line into the part could be read
    int node = -1;               // where, on a fixed face
    double tension_mpa = 0.0;    // the largest pull in any direction there or elsewhere on a fixed face (tension_of)
    double min_fos = 15.0;       // lowest yield over stress, 0 to 15
    double error_gain = 1.0;     // how often an error of the stresses it was read from counts in von_mises_mpa
    bool too_coarse = false;     // read where the elements are larger than the part is thick
    // Per node: 1 on a fixed face that has at least one line that could be read.
    std::vector<std::uint8_t> read;
};

// Ten-node tets only. `stress` is the averaged nodal tensor: xx, yy, zz, xy, yz, xz.
// `yield_of` gives the yield strength at a node, 0 where none is known.
FixedFaceStress fixed_face_stress(const std::vector<double>& points, const std::vector<int>& tets,
                                  const std::vector<int>& fixed_nodes,
                                  const std::array<const std::vector<double>*, 6>& stress,
                                  const std::function<double(int)>& yield_of);

// Whether the stress at the clamp nearest to `node` was read, no farther than one element `edge_mm` past the nearest
// fixed node, which goes to `nearest`. Where it was not, nobody can tell how much of the stress in the left-out rows is
// real.
bool clamp_was_read(const std::vector<double>& points, const std::vector<int>& fixed_nodes,
                    const std::vector<std::uint8_t>& read, std::size_t node, double edge_mm, int& nearest);

// The share of its stress that counts at each node beside a fixed face, where the field grows with every finer mesh:
// as much as `at_face` allows. Only nodes with a share below 1 are listed. A node keeps its full stress where the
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
