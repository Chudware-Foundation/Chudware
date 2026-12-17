// VTK XML UnstructuredGrid (.vtu) writer for simulation results.
//
// An evidence packet for an FEA run has to be independently inspectable: a
// reviewer opens the .vtu in ParaView (or reads it with meshio / pyvista) and sees
// the SAME mesh and the SAME nodal fields the result JSON summarised.
//
// The arrays are appended raw binary, zlib-compressed in VTK's block format
// (header_type UInt64, compressor vtkZLibDataCompressor), which every VTK reader,
// ParaView, pyvista and meshio read natively. ASCII made a 3-4 mm plate study 14 MB
// per run, which filled a hosted workspace within one refinement session. Points
// and fields are Float32 unless the caller asks for Float64: a single-precision
// stress or displacement still resolves 1e-7 of its own magnitude, far inside any
// mesh discretisation error. read_vtu() decodes exactly this layout.
//
// "The SAME nodal fields the result JSON summarised" is load-bearing and is more
// than shipping the array: an FEA summary scalar may be a MASKED reduction of the
// field (the static solver drops nodes inside two element rings of an ideal fixed
// constraint, whose stress is a clamp singularity). A file carrying only the field
// then peaks well above the reported peak — 403 MPa against a reported 110 on a
// real released case — and nothing in the file explains it. So a static result's
// point data carries `von_mises` AND the `summary_node` 1/0 mask that selected the
// reported peak: threshold summary_node == 1 and the maximum of von_mises over what
// remains IS summary.max_von_mises_mpa, while the unmasked maximum IS
// summary.max_von_mises_raw_mpa. Any new masked/robust scalar must ship its
// selector the same way.
//
// Cells are tetrahedra only: tet4 -> VTK_TETRA (10), tet10 ->
// VTK_QUADRATIC_TETRA (24). Chudware's canonical mid-edge order is
// {0,1},{1,2},{2,0},{3,0},{3,2},{3,1}; VTK's is {0,1},{1,2},{2,0},{0,3},{1,3},
// {2,3}, so the last two mid-edge nodes are swapped on write (see kTet10ToVtk).
// Coordinates are millimetres, matching every other Chudware sim surface.
#pragma once

#include <string>
#include <cstdint>
#include <vector>

namespace chudware::sim {

// One point-data array. `components` is 1 (scalar) or 3 (vector); `values` is
// n_nodes * components, node-major.
struct VtuPointField {
  std::string name;
  int components = 1;
  std::vector<double> values;
};

// Write `path` as a VTK XML UnstructuredGrid. Parent directories are created.
// `float64` stores points and fields in double precision instead of single.
// Never throws: every failure returns false with a diagnostic in `error`.
bool write_vtu(const std::string &path, const std::vector<double> &points,
               const std::vector<int> &tets, int nodes_per_elem,
               const std::vector<VtuPointField> &fields, std::string &error,
               const std::vector<uint16_t>& material_id = {}, bool float64 = false);

// What read_vtu returns: connectivity in Chudware's node order, values widened to
// double whatever precision the file stored.
struct VtuContents {
  std::vector<double> points;
  std::vector<int> tets;
  int nodes_per_elem = 0;
  std::vector<VtuPointField> fields;
  std::vector<uint16_t> material_id;
};

// Read a .vtu that write_vtu produced (appended, zlib-compressed, UInt64 headers).
// Not a general VTK reader: any other layout is refused with a diagnostic.
bool read_vtu(const std::string &path, VtuContents &out, std::string &error);

} // namespace chudware::sim
