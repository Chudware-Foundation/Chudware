#pragma once
// Shapes in files this computer did not write: saved builds whose signature is not from here,
// geometry embedded in a received document, and imported BREP, STEP and IGES files. The kernel's
// readers do not check every index in a damaged file, so chudware-shape-build-worker reads
// these with reduced rights and the engine takes only what the worker wrote back
// (contracts/shape_build_worker.md v7). Data this computer signed is read directly.

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <TopoDS_Shape.hxx>
#include <nlohmann/json.hpp>

#include "util/process_isolation.h"

namespace chudware::doc {

using NamedBodies = std::vector<std::pair<std::string, TopoDS_Shape>>;

// The bodies of a cache.brep. `verified`: this computer signed the build it belongs to.
// Throws OpError("io_error"); callers treat that as a cache miss.
std::vector<TopoDS_Shape> read_saved_bodies(const std::string& blob, bool verified);

// The shape table of a cache.ckpt. Throws.
std::vector<TopoDS_Shape> read_checkpoint_shapes(std::string_view table, std::size_t count,
                                                 bool verified);

// The bodies of a .step, .iges or .brep file. Throws OpError("import_failed").
NamedBodies read_foreign_bodies(const std::string& path, const std::string& fmt,
                                std::vector<std::string>* warnings);

// Embedded BREP text (`embedded_brep`), decoded from base64. Null when it cannot be read, with
// one sentence in `why`.
TopoDS_Shape read_foreign_brep(const std::string& text, std::string& why);

// Which embedded geometry this computer wrote, by content. A blob is local when it was encoded
// in this process, or when a file signed here lists it; every other one is read by the worker.
void trust_embedded_geometry(const std::string& digest);
bool embedded_geometry_trusted(const std::string& digest);
// The base64 blobs in the document's import features.
std::vector<const std::string*> embedded_geometry(const nlohmann::json& doc);

// Why these shapes would not be safe to hand to the kernel, or null: a mesh index outside its
// mesh, a face without a surface or a mesh, a missing curve, a position that is not a number.
const char* shape_defect(const std::vector<TopoDS_Shape>& shapes);

// The worker's side of every read above.
bool decode_foreign_request(const util::ShapeDecodeRequest& request,
                            std::vector<TopoDS_Shape>& shapes, std::string& notes);

}  // namespace chudware::doc
