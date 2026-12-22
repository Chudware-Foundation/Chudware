#pragma once

#include "doc/document.h"
#include "aicm_loader.h"

#include <cstdint>
#include <string>
#include <vector>

// Shared inputs and exact-geometry oracles for the document suite.
namespace document_test {

using json = nlohmann::json;
using chudware::doc::CompileResult;
using chudware::doc::compile_document;

// Build a fully-constrained rectangle (min corner at x0,y0; width w, height h) as
// the entities+constraints of a sketch. The width dim can be driven by an expression
// string `w_expr` (when non-null) so a doc can parameterize the rectangle width.
struct RectSketch {
    json entities;
    json constraints;
};

inline constexpr double PI = 3.14159265358979323846;

json line(const char* id, double x1, double y1, double x2, double y2);
json circle(const char* id, double cx, double cy, double r);
json rel(const char* id, const char* type, std::vector<const char*> refs);
json dim(const char* id, const char* type, std::vector<const char*> refs,
         double value, const json& expr = json(nullptr));
RectSketch rect_entities(double x0, double y0, double w, double h,
                         const json& w_expr = json(nullptr),
                         const json& h_expr = json(nullptr));
json sketch_feature(const char* id, const char* plane, const RectSketch& rs);
void check_common(const render::BodyMesh& b);
void bbox(const render::BodyMesh& b, double lo[3], double hi[3]);
int count_surf(const render::BodyMesh& b, uint8_t surf_type);
int genuine_free_edges(const TopoDS_Shape& shape);
render::DocMesh parse(const CompileResult& r);
const chudware::doc::FeatureStatus* status_of(const CompileResult& r, const char* id);
std::string status_err(const json& row);
double exact_shape_volume(const TopoDS_Shape& shape);
void shape_bbox(const TopoDS_Shape& s, double lo[3], double hi[3]);
bool near_abs(double a, double b, double tol = 1e-3);

}  // namespace document_test
