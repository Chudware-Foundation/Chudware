#include "doc/foreign_shapes.h"

#include <cmath>
#include <cstring>
#include <istream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <unordered_set>

#include <BRep_Builder.hxx>
#include <BRep_CurveRepresentation.hxx>
#include <BRep_ListIteratorOfListOfCurveRepresentation.hxx>
#include <BRep_TEdge.hxx>
#include <BRep_Tool.hxx>
#include <BRepTools.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangulation.hxx>
#include <Standard_Failure.hxx>
#include <TopExp.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>

#include "doc/document.h"
#include "doc/formats.h"
#include "doc/op_error.h"
#include "doc/stepplus.h"
#include "util/byte_pieces.h"

namespace chudware::doc {

using nlohmann::json;
using util::ShapeBuildFailure;
using util::ShapeDecodeFormat;

namespace {

std::mutex g_trusted_mutex;
std::unordered_set<std::string>& trusted_digests() {
    static auto& digests = *new std::unordered_set<std::string>();
    return digests;
}

// What the worker reported, or what happened to it, in one sentence that follows a colon.
std::string failure_reason(const util::IsolatedShapes& result) {
    const json notes = json::parse(result.notes, nullptr, /*allow_exceptions=*/false);
    switch (result.failure) {
        case ShapeBuildFailure::construction: {
            if (notes.is_object() && notes.contains("message") && notes["message"].is_string())
                return notes["message"].get<std::string>();
            return "the geometry data is damaged";
        }
        case ShapeBuildFailure::crash:
            return "the geometry data is damaged (its reader stopped unexpectedly)";
        case ShapeBuildFailure::timed_out:
            return "the geometry data did not finish reading in the time allowed";
        default:
            if (notes.is_object() && notes.contains("details"))
                return "Chudware's geometry helper (chudware-shape-build-worker) is missing or was "
                       "changed. Reinstall Chudware to repair it";
            return "Chudware's geometry helper (chudware-shape-build-worker) could not start. Try "
                   "again; if it still fails, check that security software does not block it, then "
                   "reinstall Chudware";
    }
}

bool finite(const gp_Pnt& p) {
    return std::isfinite(p.X()) && std::isfinite(p.Y()) && std::isfinite(p.Z());
}

bool polygon_fits(const Handle(Poly_PolygonOnTriangulation)& polygon,
                  const Handle(Poly_Triangulation)& mesh) {
    if (polygon.IsNull() || mesh.IsNull()) return false;
    for (int i = 1; i <= polygon->NbNodes(); ++i)
        if (polygon->Node(i) < 1 || polygon->Node(i) > mesh->NbNodes()) return false;
    return true;
}

const char* edge_defect(const TopoDS_Edge& edge) {
    const Handle(BRep_TEdge) data = Handle(BRep_TEdge)::DownCast(edge.TShape());
    if (data.IsNull()) return "an edge without data";
    for (BRep_ListIteratorOfListOfCurveRepresentation it(data->Curves()); it.More(); it.Next()) {
        const Handle(BRep_CurveRepresentation)& curve = it.Value();
        if (curve.IsNull()) return "an edge with a missing curve";
        if (curve->IsCurveOnSurface() &&
            (curve->Surface().IsNull() || curve->PCurve().IsNull() ||
             (curve->IsCurveOnClosedSurface() && curve->PCurve2().IsNull())))
            return "an edge with a missing curve";
        if (curve->IsPolygonOnTriangulation() &&
            (!polygon_fits(curve->PolygonOnTriangulation(), curve->Triangulation()) ||
             (curve->IsPolygonOnClosedTriangulation() &&
              !polygon_fits(curve->PolygonOnTriangulation2(), curve->Triangulation()))))
            return "an edge that points outside its mesh";
    }
    return nullptr;
}

const char* face_defect(const TopoDS_Face& face) {
    TopLoc_Location location;
    const Handle(Poly_Triangulation) mesh = BRep_Tool::Triangulation(face, location);
    if (mesh.IsNull())
        return BRep_Tool::Surface(face, location).IsNull() ? "a face without a surface" : nullptr;
    for (int i = 1; i <= mesh->NbTriangles(); ++i) {
        int nodes[3];
        mesh->Triangle(i).Get(nodes[0], nodes[1], nodes[2]);
        for (const int node : nodes)
            if (node < 1 || node > mesh->NbNodes()) return "a triangle that points outside its mesh";
    }
    for (int i = 1; i <= mesh->NbNodes(); ++i)
        if (!finite(mesh->Node(i))) return "a mesh point that is not a number";
    return nullptr;
}

json import_notes(const NamedBodies& bodies, const std::vector<std::string>& warnings) {
    json names = json::array();
    for (const auto& body : bodies) names.push_back(body.first);
    return {{"names", std::move(names)}, {"warnings", warnings}};
}

}  // namespace

void trust_embedded_geometry(const std::string& digest) {
    std::lock_guard<std::mutex> lock(g_trusted_mutex);
    trusted_digests().insert(digest);
}

bool embedded_geometry_trusted(const std::string& digest) {
    std::lock_guard<std::mutex> lock(g_trusted_mutex);
    return trusted_digests().count(digest) != 0;
}

std::vector<const std::string*> embedded_geometry(const json& doc) {
    std::vector<const std::string*> blobs;
    const auto take = [&](const json& fields) {
        const auto blob = fields.find("embedded_brep");
        if (blob == fields.end() || !blob->is_string()) return;
        const auto& text = blob->get_ref<const std::string&>();
        if (!text.empty()) blobs.push_back(&text);
    };
    if (!doc.is_object()) return blobs;
    const auto features = doc.find("features");
    if (features == doc.end() || !features->is_array()) return blobs;
    for (const json& feature : *features) {
        if (!feature.is_object()) continue;
        take(feature);
        const auto params = feature.find("params");
        if (params != feature.end() && params->is_object()) take(*params);
    }
    return blobs;
}

const char* shape_defect(const std::vector<TopoDS_Shape>& shapes) {
    TopTools_IndexedMapOfShape parts;
    for (const TopoDS_Shape& shape : shapes) {
        if (shape.IsNull()) return "a missing shape";
        TopExp::MapShapes(shape, parts);
    }
    for (int i = 1; i <= parts.Extent(); ++i) {
        const TopoDS_Shape& part = parts(i);
        const char* defect = nullptr;
        if (part.ShapeType() == TopAbs_VERTEX) {
            const TopoDS_Vertex& vertex = TopoDS::Vertex(part);
            if (!finite(BRep_Tool::Pnt(vertex)) || !std::isfinite(BRep_Tool::Tolerance(vertex)))
                defect = "a corner whose position is not a number";
        } else if (part.ShapeType() == TopAbs_EDGE) {
            defect = edge_defect(TopoDS::Edge(part));
        } else if (part.ShapeType() == TopAbs_FACE) {
            defect = face_defect(TopoDS::Face(part));
        }
        if (defect) return defect;
    }
    return nullptr;
}

std::vector<TopoDS_Shape> read_saved_bodies(const std::string& blob, bool verified) {
    if (verified) return brep_cache_decode(blob);
    util::IsolatedShapes result = util::decode_shapes_isolated(ShapeDecodeFormat::bodies, blob);
    if (result.failure == ShapeBuildFailure::none) return std::move(result.shapes);
    const std::string why = failure_reason(result);
    throw OpError("io_error", "cache.brep: " + why, json{{"reason", why}});
}

std::vector<TopoDS_Shape> read_checkpoint_shapes(std::string_view table, std::size_t count,
                                                 bool verified) {
    if (verified) {
        util::ReadInPlace buffer(table);
        std::istream in(&buffer);
        return util::read_shape_table(in, count);
    }
    std::string request;
    request.reserve(sizeof(std::uint64_t) + table.size());
    const std::uint64_t wanted = count;
    request.append(reinterpret_cast<const char*>(&wanted), sizeof(wanted));
    request += table;
    util::IsolatedShapes result =
        util::decode_shapes_isolated(ShapeDecodeFormat::checkpoint, request);
    if (result.failure != ShapeBuildFailure::none)
        throw std::runtime_error("cache.ckpt: " + failure_reason(result));
    if (result.shapes.size() != count) throw std::runtime_error("cache.ckpt: shape count mismatch");
    return std::move(result.shapes);
}

NamedBodies read_foreign_bodies(const std::string& path, const std::string& fmt,
                                std::vector<std::string>* warnings) {
    const ShapeDecodeFormat format = fmt == "step" ? ShapeDecodeFormat::step
                                   : fmt == "iges" ? ShapeDecodeFormat::iges
                                                   : ShapeDecodeFormat::brep;
    util::IsolatedShapes result =
        util::decode_shape_file_isolated(format, path, /*allow_partial=*/warnings != nullptr);
    if (result.failure != ShapeBuildFailure::none) {
        json details{{"path", path}, {"format", fmt}};
        const json notes = json::parse(result.notes, nullptr, /*allow_exceptions=*/false);
        if (notes.is_object() && notes.contains("details") && notes["details"].is_object())
            details.update(notes["details"]);
        throw OpError("import_failed", "cannot read " + path + ": " + failure_reason(result),
                      std::move(details));
    }
    const json notes = json::parse(result.notes, nullptr, /*allow_exceptions=*/false);
    const json names = notes.is_object() ? notes.value("names", json::array()) : json::array();
    // A BREP file holds one shape; its bodies are separated here, as the in-process reader does.
    if (format == ShapeDecodeFormat::brep && result.shapes.size() == 1)
        result.shapes = split_import_bodies(TopoDS_Shape(result.shapes.front()));
    NamedBodies bodies;
    for (std::size_t i = 0; i < result.shapes.size(); ++i)
        bodies.emplace_back(i < names.size() && names[i].is_string()
                                ? names[i].get<std::string>() : "Body" + std::to_string(i + 1),
                            std::move(result.shapes[i]));
    if (warnings && notes.is_object())
        for (const json& warning : notes.value("warnings", json::array()))
            if (warning.is_string()) warnings->push_back(warning.get<std::string>());
    return bodies;
}

TopoDS_Shape read_foreign_brep(const std::string& text, std::string& why) {
    util::IsolatedShapes result = util::decode_shapes_isolated(ShapeDecodeFormat::brep, text);
    if (result.failure != ShapeBuildFailure::none) {
        why = failure_reason(result);
        return {};
    }
    return result.shapes.front();
}

bool decode_foreign_request(const util::ShapeDecodeRequest& request,
                            std::vector<TopoDS_Shape>& shapes, std::string& notes) {
    const auto refuse = [&](const std::string& message, json details = json::object()) {
        shapes.clear();
        notes = json{{"message", message}, {"details", std::move(details)}}.dump(
            -1, ' ', false, json::error_handler_t::replace);
        return false;
    };
    try {
        switch (request.format) {
            case ShapeDecodeFormat::bodies: {
                const std::string blob{std::istreambuf_iterator<char>(*request.input), {}};
                shapes = brep_cache_decode(blob);
                break;
            }
            case ShapeDecodeFormat::checkpoint: {
                std::uint64_t count = 0;
                request.input->read(reinterpret_cast<char*>(&count), sizeof(count));
                if (!*request.input) return refuse("the geometry data is incomplete");
                shapes = util::read_shape_table(*request.input, count);
                break;
            }
            case ShapeDecodeFormat::brep: {
                // The kernel's text reader can wait forever for data after the end of a file that
                // was cut short: make the read past the end throw.
                request.input->exceptions(std::ios::badbit | std::ios::failbit);
                TopoDS_Shape shape;
                BRep_Builder builder;
                BRepTools::Read(shape, *request.input, builder);
                if (shape.IsNull()) return refuse("BREP reader returned failure");
                shapes.push_back(shape);
                break;
            }
            case ShapeDecodeFormat::step:
            case ShapeDecodeFormat::iges: {
                const bool step = request.format == ShapeDecodeFormat::step;
                std::vector<std::string> warnings;
                const NamedBodies bodies = read_kernel_bodies(
                    request.path, step ? "step" : "iges",
                    request.allow_partial ? &warnings : nullptr, step ? request.input : nullptr);
                for (const auto& body : bodies) shapes.push_back(body.second);
                notes = import_notes(bodies, warnings).dump(-1, ' ', false,
                                                            json::error_handler_t::replace);
            }
        }
    } catch (const OpError& error) {
        if (request.format == ShapeDecodeFormat::bodies) return refuse("the geometry data is damaged");
        json details = error.detail.is_object() ? error.detail : json::object();
        details.erase("path");  // the worker's name for the file, not the user's
        return refuse(error.what(), std::move(details));
    } catch (const Standard_Failure&) {
        return refuse("the geometry data is damaged");
    } catch (const std::exception&) {
        return refuse("the geometry data is damaged");
    }
    if (const char* defect = shape_defect(shapes))
        return refuse(std::string("the geometry data is damaged: it has ") + defect);
    return true;
}

}  // namespace chudware::doc
