// Thin sheets that are glued over their whole face to something thicker, such as the facings of a sandwich panel.
#pragma once

#include <functional>
#include <vector>

#include <TopoDS_Shape.hxx>

namespace chudware::sim {

// For every solid the thickness, in mm, that decides how large its elements may be, or 0 where it is no such sheet and its own
// does. A sheet that bends alone needs elements of about its own thickness. One in a stack mostly stretches, so it is that of
// the stack, but at most 40 times its own: wider elements chip its edges.
// `glued(a, b)` says whether two solids that touch are glued; both count from 0.
std::vector<double> glued_sheet_mm(const std::vector<TopoDS_Shape>& solids, const std::function<bool(std::size_t, std::size_t)>& glued);

}  // namespace chudware::sim
