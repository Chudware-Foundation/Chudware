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

}  // namespace chudware::sim
