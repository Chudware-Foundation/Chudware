// Import / save round-trip suite — locks the round-3 file-plumbing fixes:
//   N-8: a saved .step+ BAKES imported geometry in, so it survives the source file being
//        deleted (the "assembly reopened as just the plate" P0).
//   N-5: a multi-solid STEP imports as SEPARATE bodies, not one merged compound.
//   N-4: doc_import_file accepts the native .step+ extension (reopens it as a doc).
//   manual import: doc_open on a NON-.step+ file imports it as a fresh part doc (the
//        "nothing happens when I open a .step" bug).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include <algorithm>
#include <atomic>
#include <array>
#include <map>
#include <limits>
#include <optional>

#include <filesystem>
#include <sstream>
#include <string>
#include <thread>
#include <fstream>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <ctime>
#ifndef _WIN32
#include <sys/stat.h>
#endif
#include <vector>
#include <miniz.h>
#if defined(__linux__) && defined(__GLIBC__)
#  include <malloc.h>
#endif

#include <BRepAdaptor_Curve.hxx>
#include <GCPnts_AbscissaPoint.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepBuilderAPI_Sewing.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepBndLib.hxx>
#include <BRepTools.hxx>
#include <BRepTools_ReShape.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Solid.hxx>
#include <TopoDS_Wire.hxx>
#include <BRepGProp.hxx>
#include <Bnd_Box.hxx>
#include <gp_Ax1.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <DESTEP_Parameters.hxx>
#include <GProp_GProps.hxx>
#include <IGESControl_Reader.hxx>
#include <IGESControl_Writer.hxx>
#include <Poly_Triangulation.hxx>
#include <STEPCAFControl_Writer.hxx>
#include <STEPControl_Reader.hxx>
#include <STEPControl_Writer.hxx>
#include <ShapeProcess.hxx>
#include <ShapeFix_Shape.hxx>
#include <ShapeFix_Solid.hxx>
#include <TDataStd_Name.hxx>
#include <TDocStd_Document.hxx>
#include <XCAFDoc_DocumentTool.hxx>
#include <XCAFDoc_ShapeTool.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_MapOfShape.hxx>
#include <UnitsMethods_LengthUnit.hxx>
#include <XCAFApp_Application.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Shell.hxx>
#include <gp_Dir.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Pnt.hxx>
#include <gp_Pln.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include "doc/dwg.h"
#include "doc/dwg_native.h"
#include "doc/formats.h"
#include "geom/booleans.h"
#include "geom/exact_volume.h"
#include "doc/session.h"
#include "doc/stepplus.h"
#include "doc/sldprt_native.h"
#include "environment_test_support.h"
#include "geom/repeated_rims.h"
#include "util/resource_governor.h"
#include "util/source_paths.h"
#ifdef CHUDWARE_WITH_POLYMESH
#include "sim/mesher.h"
#endif

using nlohmann::json;
namespace fs = std::filesystem;
constexpr double kPiTest = 3.14159265358979323846;

namespace {
double vol(const TopoDS_Shape& s) {
    GProp_GProps g;
    BRepGProp::VolumeProperties(s, g);
    return g.Mass();
}
int body_count(const json& resp) {
    if (resp.contains("tess") && resp["tess"].contains("bodies") &&
        resp["tess"]["bodies"].is_array())
        return static_cast<int>(resp["tess"]["bodies"].size());
    return -1;
}
fs::path tmp(const std::string& name) {
    return fs::temp_directory_path() / ("chudware_imp_" + name);
}

TopoDS_Compound compound(const std::vector<TopoDS_Shape>& shapes) {
    BRep_Builder builder;
    TopoDS_Compound result;
    builder.MakeCompound(result);
    for (const auto& shape : shapes) builder.Add(result, shape);
    return result;
}

void check_unique_topology(
    const std::vector<std::pair<std::string, TopoDS_Shape>>& bodies,
    TopAbs_ShapeEnum kind, int expected) {
    TopTools_MapOfShape seen;
    int count = 0;
    for (const auto& body : bodies) {
        TopTools_IndexedMapOfShape members;
        TopExp::MapShapes(body.second, kind, members);
        count += members.Extent();
        for (int i = 1; i <= members.Extent(); ++i)
            CHECK(seen.Add(members(i)));
    }
    CHECK(count == expected);
}

void append_u32(std::string& out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<char>((value >> (8 * i)) & 0xffu));
}
void append_f32(std::string& out, float value) {
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    append_u32(out, bits);
}
std::string raw_deflate(const std::string& input) {
    mz_stream stream{};
    REQUIRE(mz_deflateInit2(&stream, MZ_BEST_COMPRESSION, MZ_DEFLATED,
                            -MZ_DEFAULT_WINDOW_BITS, 8, MZ_DEFAULT_STRATEGY) == MZ_OK);
    std::string out(mz_compressBound(static_cast<mz_ulong>(input.size())), '\0');
    stream.next_in = reinterpret_cast<const unsigned char*>(input.data());
    stream.avail_in = static_cast<unsigned>(input.size());
    stream.next_out = reinterpret_cast<unsigned char*>(out.data());
    stream.avail_out = static_cast<unsigned>(out.size());
    const int result = mz_deflate(&stream, MZ_FINISH);
    const std::size_t size = stream.total_out;
    mz_deflateEnd(&stream);
    REQUIRE(result == MZ_STREAM_END);
    out.resize(size);
    return out;
}
void append_face(std::string& out, const std::array<std::array<float, 3>, 4>& points) {
    // One quad triangle strip of length four.
    for (std::uint32_t v : {4u, 8u, 2u, 1u, 4u}) append_u32(out, v);
    const auto append_array = [&](const auto& values) {
        for (std::uint32_t v : {12u, 100u, 2u, 4u}) append_u32(out, v);
        for (const auto& point : values)
            for (float coordinate : point) append_f32(out, coordinate);
    };
    append_array(points);
    const std::array<std::array<float, 3>, 4> normals = {{
        {{0.0f, 0.0f, 1.0f}}, {{0.0f, 0.0f, 1.0f}},
        {{0.0f, 0.0f, 1.0f}}, {{0.0f, 0.0f, 1.0f}}}};
    append_array(normals);
    for (int unused = 0; unused < 2; ++unused)
        for (std::uint32_t v : {12u, 100u, 2u, 0u}) append_u32(out, v);
}
std::string box_display_list() {
    constexpr float s = 0.01f;  // SolidWorks display coordinates are metres: 10 mm.
    const std::array<float, 3> p000 = {0, 0, 0};
    const std::array<float, 3> p100 = {s, 0, 0};
    const std::array<float, 3> p010 = {0, s, 0};
    const std::array<float, 3> p110 = {s, s, 0};
    const std::array<float, 3> p001 = {0, 0, s};
    const std::array<float, 3> p101 = {s, 0, s};
    const std::array<float, 3> p011 = {0, s, s};
    const std::array<float, 3> p111 = {s, s, s};
    std::string out;
    append_face(out, {p000, p010, p100, p110});  // bottom (-Z)
    append_face(out, {p001, p101, p011, p111});  // top (+Z)
    append_face(out, {p000, p100, p001, p101});  // front (-Y)
    append_face(out, {p010, p011, p110, p111});  // back (+Y)
    append_face(out, {p000, p001, p010, p011});  // left (-X)
    append_face(out, {p100, p110, p101, p111});  // right (+X)
    return out;
}
std::string assembly_face_block() {
    std::string out;
    append_u32(out, 0);                  // block ordinal
    out.append("BOX--ID-", 8);           // persistent model id
    append_u32(out, 6);                  // face count
    append_u32(out, 0);
    append_u32(out, 0);
    append_u32(out, 1);
    append_u32(out, 0);
    append_u32(out, 0);
    append_u32(out, 0x00201896u);        // saved-display format stamp
    for (int i = 0; i < 4; ++i) append_u32(out, 0);
    REQUIRE(out.size() == 56);
    out += box_display_list();
    return out;
}
void append_modern_chunk(std::string& file, const std::string& name, const std::string& payload) {
    const std::string compressed = raw_deflate(payload);
    append_u32(file, 0);
    file.append("\x14\x00\x06\x00\x08\x00", 6);
    file.append("\xfd\x00\x00\x00", 4);
    append_u32(file, 65536);
    append_u32(file, static_cast<std::uint32_t>(compressed.size()));
    append_u32(file, static_cast<std::uint32_t>(payload.size()));
    append_u32(file, static_cast<std::uint32_t>(name.size()));
    // Test container key is four, and ROL/ROR by four are identical.
    for (unsigned char c : name)
        file.push_back(static_cast<char>((c << 4u) | (c >> 4u)));
    file += compressed;
}
fs::path write_modern_solidworks(const std::string& name, bool assembly) {
    std::string file(15, '\0');
    file[7] = 4;
    if (assembly) {
        append_modern_chunk(file, "FaceTessellations/000-000-001", assembly_face_block());
        const std::string xml =
            "<?xml version=\"1.0\"?><swSolidWorks><swHeader>"
            "<swFile id=\"pfile\" swDocType=\"PART\"/>"
            "<swFile id=\"afile\" swDocType=\"ASSEMBLY\"/></swHeader><swModelList>"
            "<swModel id=\"part\" swName=\"Tetra\" swFileRef=\"pfile\"></swModel>"
            "<swModel id=\"root\" swName=\"Fixture\" swFileRef=\"afile\">"
            "<swReference swName=\"Tetra\" swReferenceNumber=\"1\" swModelRef=\"part\" "
            "swSuppressed=\"NO\" swTransform=\"1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1\"/>"
            "<swReference swName=\"Tetra\" swReferenceNumber=\"2\" swModelRef=\"part\" "
            "swSuppressed=\"NO\" swTransform=\"1 0 0 0 0 1 0 0 0 0 1 0 0.02 0 0 1\"/>"
            "</swModel></swModelList><swConfiguration swName=\"Default\" swModelRef=\"root\" "
            "swMostRecentConfiguration=\"YES\"/></swSolidWorks>";
        append_modern_chunk(file, "swXmlContents/COMPINSTANCETREE", xml);
    } else {
        append_modern_chunk(file, "Contents/DisplayLists", box_display_list());
    }
    const fs::path path = tmp(name + (assembly ? ".SLDASM" : ".SLDPRT"));
    std::ofstream(path, std::ios::binary | std::ios::trunc).write(file.data(), file.size());
    return path;
}
}  // namespace

#ifndef _WIN32
struct EnvGuard {
    std::string name;
    std::optional<std::string> old;
    EnvGuard(std::string variable, const std::string& value) : name(std::move(variable)) {
        if (const char* now = std::getenv(name.c_str())) old = now;
        ::setenv(name.c_str(), value.c_str(), 1);
    }
    ~EnvGuard() {
        if (old) ::setenv(name.c_str(), old->c_str(), 1);
        else ::unsetenv(name.c_str());
    }
};
#endif

// --- N-8 mechanism: the BREP base64 round-trip is lossless (volume preserved). --------
TEST_CASE("shape <-> brep base64 round-trips exactly") {
    TopoDS_Shape box = BRepPrimAPI_MakeBox(10.0, 20.0, 30.0).Shape();
    std::string b64 = chudware::doc::shape_to_brep_b64(box);
    REQUIRE_FALSE(b64.empty());
    TopoDS_Shape back = chudware::doc::brep_b64_to_shape(b64);
    REQUIRE_FALSE(back.IsNull());
    CHECK(vol(back) == doctest::Approx(vol(box)).epsilon(1e-9));
}

#ifndef _WIN32
TEST_CASE("DWG converter receives hostile path literally without shell execution") {
    const fs::path dir = tmp("dwg_argv_test");
    fs::create_directories(dir);
    const fs::path converter = dir / "dwg2dxf";
    {
        std::ofstream script(converter);
        script << "#!/bin/sh\n"
                  "test \"$1\" = -y || exit 2\n"
                  "test \"$2\" = -o || exit 2\n"
                  "printf '0\\nSECTION\\n2\\nENTITIES\\n0\\nLINE\\n8\\n0\\n10\\n0\\n20\\n0\\n11\\n1\\n21\\n1\\n0\\nENDSEC\\n0\\nEOF\\n' > \"$3\"\n"
                  "printf '%s' \"$4\" > \"$3.argv\"\n";
    }
    REQUIRE(::chmod(converter.c_str(), 0700) == 0);
    const char* const path = std::getenv("PATH");
    const EnvGuard path_guard("PATH", dir.string() + ":" + (path ? path : ""));
    // The converter the app installed goes before PATH; look for it where there is none.
    const EnvGuard data_guard("XDG_DATA_HOME", dir.string());
    const fs::path marker = dir / "INJECTION_MARKER";
    const fs::path hostile = dir / "drawing;touch INJECTION_MARKER.dwg";
    std::ofstream(hostile).put('\0');

    const fs::path converted = chudware::doc::dwg_to_temp_dxf(hostile.string());
    CHECK_FALSE(fs::exists(marker));
    std::ifstream argv_file(converted.string() + ".argv");
    const std::string received((std::istreambuf_iterator<char>(argv_file)),
                               std::istreambuf_iterator<char>());
    CHECK(received == hostile.string());

    std::error_code ec;
    fs::remove(converted, ec);
    fs::remove(converted.string() + ".argv", ec);
    fs::remove_all(dir, ec);
}
#endif

namespace {
Bnd_Box bounds(const TopoDS_Shape& s) {
    Bnd_Box box;
    BRepBndLib::Add(s, box);
    return box;
}

double face_area(const TopoDS_Shape& s) {
    GProp_GProps g;
    BRepGProp::SurfaceProperties(s, g);
    return g.Mass();
}

// A 10 mm cube, a planar r=3 disc face and a free r=5 construction circle: the three kinds of
// body a DXF/DWG part export writes.
std::vector<TopoDS_Shape> cube_and_disc() {
    const TopoDS_Edge rim = BRepBuilderAPI_MakeEdge(
        gp_Circ(gp_Ax2(gp_Pnt(30, 0, 0), gp_Dir(0, 0, 1)), 3.0)).Edge();
    const TopoDS_Face disc = BRepBuilderAPI_MakeFace(BRepBuilderAPI_MakeWire(rim).Wire()).Face();
    const TopoDS_Edge circle = BRepBuilderAPI_MakeEdge(
        gp_Circ(gp_Ax2(gp_Pnt(60, 0, 0), gp_Dir(0, 1, 0)), 5.0)).Edge();
    return {BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape(), disc, circle};
}

// Export → import keeps the cube an exact solid (ACIS 3DSOLID: six planar faces, not a
// triangle mesh), the disc a face (an ACIS sheet), and the construction circle a curve: in a
// drawing with 3D content a closed circle must not come back as a filled disc (an AutoCAD
// tube's edge circles used to import as lids).
void check_cube_and_disc_round_trip(const std::string& fmt) {
    const fs::path path = tmp("cube_disc." + fmt);
    chudware::doc::export_bodies(cube_and_disc(), path.string(), fmt);
    const auto bodies = chudware::doc::import_bodies(path.string(), fmt);
    REQUIRE(bodies.size() == 3);
    CHECK(bodies[0].first == "chudware_imp_cube_disc");  // the construction circle
    CHECK_FALSE(TopExp_Explorer(bodies[0].second, TopAbs_FACE).More());
    REQUIRE(TopExp_Explorer(bodies[0].second, TopAbs_EDGE).More());
    CHECK(GCPnts_AbscissaPoint::Length(BRepAdaptor_Curve(TopoDS::Edge(
              TopExp_Explorer(bodies[0].second, TopAbs_EDGE).Current()))) ==
          doctest::Approx(2.0 * kPiTest * 5.0).epsilon(1e-9));
    CHECK(bodies[1].first == "chudware_imp_cube_disc_solid1");
    CHECK(vol(bodies[1].second) == doctest::Approx(1000.0).epsilon(1e-9));
    int faces = 0;
    for (TopExp_Explorer ex(bodies[1].second, TopAbs_FACE); ex.More(); ex.Next()) ++faces;
    CHECK(faces == 6);
    CHECK(bodies[2].first == "chudware_imp_cube_disc_surface1");
    CHECK(face_area(bodies[2].second) == doctest::Approx(kPiTest * 9.0).epsilon(1e-6));
    fs::remove(path);
}
}  // namespace

TEST_CASE("DXF part export round-trips solids as ACIS and profiles as curves") {
    check_cube_and_disc_round_trip("dxf");
}

TEST_CASE("DWG part export round-trips solids as ACIS") {
    if (chudware::doc::libredwg_tool("dwg2dxf").empty()) {
        MESSAGE("LibreDWG dwg2dxf not installed (scripts/provision_libredwg.py); skipped");
        return;
    }
    check_cube_and_disc_round_trip("dwg");
}

TEST_CASE("the installed DWG converter comes before one on PATH") {
    const fs::path root = tmp("dwg_lookup");
    fs::remove_all(root);
#ifdef _WIN32
    const char* const exe = "dwg2dxf.exe";
#else
    const char* const exe = "dwg2dxf";
#endif
    const fs::path other = root / "other", managed = root / "Chudware" / "tools" / "libredwg" / "bin";
    for (const fs::path& dir : {other, managed}) {
        fs::create_directories(dir);
        std::ofstream(dir / exe) << "x";
        fs::permissions(dir / exe, fs::perms::owner_all);
    }
    struct Restore {
        const char* name;
        std::string old;
        Restore(const char* n, const std::string& value) : name(n) {
            if (const char* v = std::getenv(n)) old = v;
            chudware::test::setEnvironment(name, value.c_str());
        }
        ~Restore() { chudware::test::setEnvironment(name, old.c_str()); }
    } path_env("PATH", other.string()), data_env(chudware::test::appDataEnvironmentVariable(), root.string());
    CHECK(fs::equivalent(chudware::doc::libredwg_tool("dwg2dxf"), managed / exe));
    fs::remove(managed / exe);
    CHECK(fs::equivalent(chudware::doc::libredwg_tool("dwg2dxf"), other / exe));
    fs::remove_all(root);
}

#ifndef _WIN32
TEST_CASE("DWG import keeps an ACIS body that the converter wrote as a proxy") {
    using namespace chudware::doc;
    const fs::path root = tmp("dwg_proxy"), dwg = root / "part.dwg";
    fs::remove_all(root);
    const fs::path bin = root / "Chudware" / "tools" / "libredwg" / "bin";
    fs::create_directories(bin);
    export_bodies({BRepPrimAPI_MakeBox(10.0, 20.0, 30.0).Shape()}, dwg.string(), "dwg");
    const DwgNativeInfo native = read_dwg_native(dwg.string());
    REQUIRE(native.acis.size() == 1);
    // Stands in for dwg2dxf: `-y -o <dxf> <dwg>` writes the body's entity as a proxy.
    std::ofstream(bin / "dwg2dxf")
        << "#!/bin/sh\nprintf '0\\nSECTION\\n2\\nENTITIES\\n0\\nACAD_PROXY_ENTITY\\n5\\n" << std::hex
        << std::uppercase << native.acis[0].handle
        << "\\n8\\n0\\n0\\nENDSEC\\n0\\nEOF\\n' > \"$3\"\n";
    fs::permissions(bin / "dwg2dxf", fs::perms::owner_all);
    const char* const data = chudware::test::appDataEnvironmentVariable();
    const char* const set = std::getenv(data);
    const std::string old = set ? set : "";
    chudware::test::setEnvironment(data, root.string().c_str());
    const auto bodies = import_bodies(dwg.string(), "dwg");
    if (set) chudware::test::setEnvironment(data, old.c_str());
    else chudware::test::unsetEnvironment(data);
    REQUIRE(bodies.size() == 1);
    CHECK(vol(bodies[0].second) == doctest::Approx(6000.0).epsilon(1e-9));
    fs::remove_all(root);
}
#endif

TEST_CASE("the SolidWorks converter starts in its own folder, not the file's") {
    const fs::path root = tmp("converter_cwd");
    fs::remove_all(root);
    fs::create_directories(root / "driver");
    // Reports the folder it runs in as its failure.
    std::ofstream(root / "driver" / "chudware_driver.js")
        << "console.log(JSON.stringify({ok: false, error: 'cwd=' + process.cwd()}));\n";
    std::ofstream(root / "a.sldprt") << "x";
    chudware::test::setEnvironment("CHUDWARE_SLDPRT_ROOT", (root / "driver").string().c_str());
    const bool available = chudware::doc::sldprt_native_unavailable_reason().empty();
    std::string said;
    if (available) {
        try {
            chudware::doc::sldprt_native_export_step((root / "a.sldprt").string());
        } catch (const std::exception& e) {
            said = e.what();
        }
    }
    chudware::test::unsetEnvironment("CHUDWARE_SLDPRT_ROOT");
    if (available) {
        const std::size_t at = said.find("cwd=");
        REQUIRE_MESSAGE(at != std::string::npos, said);
        CHECK(fs::equivalent(said.substr(at + 4), root / "driver"));
    } else {
        MESSAGE("no JavaScript runtime; skipped");
    }
    fs::remove_all(root);
}

TEST_CASE("Inch export writes inch coordinates that re-import at the same size") {
    using namespace chudware::doc;
    const fs::path path = tmp("cube_inch.sat");
    TessOptions tess;
    tess.units = parse_units("in");
    export_bodies({BRepPrimAPI_MakeBox(25.4, 50.8, 12.7).Shape()}, path.string(), "sat", tess);
    int units = 0;
    const auto bodies = import_bodies(path.string(), "sat", nullptr, &units);
    CHECK(units == 1);
    REQUIRE(bodies.size() == 1);
    CHECK(vol(bodies[0].second) == doctest::Approx(25.4 * 50.8 * 12.7).epsilon(1e-9));
    const Bnd_Box box = bounds(bodies[0].second);
    double x0, y0, z0, x1, y1, z1;
    box.Get(x0, y0, z0, x1, y1, z1);
    CHECK(x1 - x0 == doctest::Approx(25.4).epsilon(1e-5));  // bbox includes vertex tolerance
    fs::remove(path);
}

TEST_CASE("DWG drawing text keeps a usable width and polylines stay closed") {
    using namespace chudware::doc;
    if (libredwg_tool("dwg2dxf").empty()) {
        MESSAGE("LibreDWG dwg2dxf not installed (scripts/provision_libredwg.py); skipped");
        return;
    }
    DxfDocument doc;
    doc.add_layer("VISIBLE", 7);
    doc.polylines.push_back({"VISIBLE", {{0, 0}, {10, 0}, {10, 5}, {0, 5}, {0, 0}}, 0.5, ""});
    doc.texts.push_back({"VISIBLE", {5.0, 2.0}, 3.5, "SCALE 1:1", 1, 2});
    const fs::path dwg = tmp("sheet_bits.dwg"), back = tmp("sheet_bits_back.dxf");
    write_dwg(dwg.string(), doc);
    REQUIRE(run_libredwg("dwg2dxf", {"-y", "-o", back.string(), dwg.string()}));
    // Walk the (code, value) pairs of the read-back entities.
    std::ifstream in(back);
    std::string code, value, entity;
    std::map<std::string, std::map<int, std::string>> seen;
    while (std::getline(in, code) && std::getline(in, value)) {
        auto trim = [](std::string s) {
            s.erase(0, s.find_first_not_of(" \r"));
            s.erase(s.find_last_not_of(" \r") + 1);
            return s;
        };
        const int c = std::stoi(trim(code));
        if (c == 0) entity = trim(value);
        else if (entity == "TEXT" || entity == "LWPOLYLINE") seen[entity].emplace(c, trim(value));
    }
    in.close();  // Windows cannot delete an open file
    REQUIRE(seen.count("TEXT") == 1);
    // Width factor 41 defaults to 1 when absent (0 would draw zero-width glyphs).
    CHECK((seen["TEXT"].count(41) == 0 || std::stod(seen["TEXT"][41]) == 1.0));
    CHECK(seen["TEXT"][1] == "SCALE 1:1");
    // Centre/middle alignment keeps (5, 2) as the alignment point; the insertion point is
    // the derived left baseline, left of and below it.
    CHECK(seen["TEXT"][72] == "1");
    CHECK(seen["TEXT"][73] == "2");
    CHECK(std::stod(seen["TEXT"][11]) == doctest::Approx(5.0));
    CHECK(std::stod(seen["TEXT"][21]) == doctest::Approx(2.0));
    CHECK(std::stod(seen["TEXT"][10]) < 5.0);
    CHECK(std::stod(seen["TEXT"][20]) == doctest::Approx(2.0 - 3.5 * 0.5));
    REQUIRE(seen.count("LWPOLYLINE") == 1);
    CHECK((std::stoi(seen["LWPOLYLINE"][70]) & 1) == 1);  // closed
    CHECK(std::stod(seen["LWPOLYLINE"][43]) == doctest::Approx(0.5));
    CHECK(seen["LWPOLYLINE"][8] == "VISIBLE");
    fs::remove(dwg);
    fs::remove(back);
}

TEST_CASE("DXF arc angles outside one turn are reduced and non-finite ones refused") {
    const fs::path path = tmp("arc_angles.dxf");
    const auto arc = [](const char* start, const char* end) {
        return std::string("0\nARC\n8\n0\n10\n0\n20\n0\n30\n0\n40\n1\n50\n") + start + "\n51\n" + end + "\n";
    };
    const auto read = [&](const std::string& entities, std::vector<std::string>& warnings) {
        std::ofstream(path) << "0\nSECTION\n2\nENTITIES\n" << entities << "0\nENDSEC\n0\nEOF\n";
        return chudware::doc::import_bodies(path.string(), "dxf", &warnings);
    };
    std::vector<std::string> warnings;
    auto bodies = read(arc("3600", "-630"), warnings);  // 0 to 90 degrees
    REQUIRE(bodies.size() == 1);
    CHECK(warnings.empty());
    double x0, y0, z0, x1, y1, z1;
    bounds(bodies[0].second).Get(x0, y0, z0, x1, y1, z1);
    CHECK(x0 == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(y1 == doctest::Approx(1.0).epsilon(1e-6));
    bodies = read(arc("1e300", "0") + arc("0", "-1e300") + arc("0", "90"), warnings);
    CHECK(bodies.size() == 1);
    warnings.clear();
    bodies = read(arc("inf", "0") + arc("0", "nan") + arc("0", "90"), warnings);
    CHECK(bodies.size() == 1);
    fs::remove(path);
}

TEST_CASE("DXF import places INSERT blocks, honours OCS and keeps 3D meshes") {
    const fs::path path = tmp("blocks_ocs.dxf");
    {
        std::ofstream dxf(path);
        dxf << "0\nSECTION\n2\nBLOCKS\n"
               // Block B, base (1,0): a 2 mm line and an r=1 circle.
               "0\nBLOCK\n2\nB\n10\n1\n20\n0\n30\n0\n"
               "0\nLINE\n8\n0\n10\n1\n20\n0\n30\n0\n11\n3\n21\n0\n31\n0\n"
               "0\nCIRCLE\n8\n0\n10\n2\n20\n2\n30\n0\n40\n1\n"
               "0\nENDBLK\n0\nENDSEC\n"
               "0\nSECTION\n2\nENTITIES\n"
               // Placed at (10,0), scale 2, rotated 90 deg: line -> (10,0)-(10,4),
               // circle -> centre (6,2) r=2.
               "0\nINSERT\n8\nPARTS\n2\nB\n10\n10\n20\n0\n30\n0\n41\n2\n42\n2\n43\n2\n50\n90\n"
               // Extrusion -Z flips the OCS X axis: centre (5,0) is world (-5,0), and the
               // 0..90 deg arc runs from (-6,0) to (-5,1).
               "0\nARC\n8\n0\n10\n5\n20\n0\n30\n0\n40\n1\n50\n0\n51\n90\n210\n0\n220\n0\n230\n-1\n"
               // A closed tetrahedron of 3DFACEs on layer MESH.
               "0\n3DFACE\n8\nMESH\n10\n0\n20\n0\n30\n20\n11\n0\n21\n10\n31\n20\n12\n10\n22\n0\n32\n20\n13\n10\n23\n0\n33\n20\n"
               "0\n3DFACE\n8\nMESH\n10\n0\n20\n0\n30\n20\n11\n10\n21\n0\n31\n20\n12\n0\n22\n0\n32\n30\n13\n0\n23\n0\n33\n30\n"
               "0\n3DFACE\n8\nMESH\n10\n10\n20\n0\n30\n20\n11\n0\n21\n10\n31\n20\n12\n0\n22\n0\n32\n30\n13\n0\n23\n0\n33\n30\n"
               "0\n3DFACE\n8\nMESH\n10\n0\n20\n10\n30\n20\n11\n0\n21\n0\n31\n20\n12\n0\n22\n0\n32\n30\n13\n0\n23\n0\n33\n30\n"
               "0\n3DSOLID\n8\n0\n"
               "0\nENDSEC\n0\nEOF\n";
    }
    std::vector<std::string> warnings;
    const auto bodies = chudware::doc::import_bodies(path.string(), "dxf", &warnings);
    REQUIRE(bodies.size() == 2);
    const Bnd_Box box = bounds(bodies[0].second);
    double x0, y0, z0, x1, y1, z1;
    box.Get(x0, y0, z0, x1, y1, z1);
    CHECK(x0 == doctest::Approx(-6.0).epsilon(1e-6));
    CHECK(x1 == doctest::Approx(10.0).epsilon(1e-6));
    CHECK(y0 == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(y1 == doctest::Approx(4.0).epsilon(1e-6));
    CHECK(bodies[1].first == "chudware_imp_blocks_ocs_MESH");
    CHECK(vol(bodies[1].second) == doctest::Approx(1000.0 / 6.0).epsilon(1e-6));
    // A data-less 3DSOLID is named, never silently dropped.
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("3DSOLID carries no ACIS data") != std::string::npos);
    fs::remove(path);
}

// --- N-5: a two-solid STEP imports as TWO separate bodies. -----------------------------
TEST_CASE("multi-solid STEP imports as separate bodies") {
    using chudware::doc::doc_import_file;
    fs::path step = tmp("two_solids.step");
    std::vector<TopoDS_Shape> bodies = {
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 10.0, 10.0, 10.0).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(50, 0, 0), 10.0, 10.0, 10.0).Shape()};
    chudware::doc::export_bodies(bodies, step.string(), "step");

    json r = doc_import_file(step.string(), "", false, "");
    CHECK(body_count(r) == 2);  // the bug merged them into one compound body
    // The ordinary exporter supplies only translator-generated product names.
    CHECK(r.at("tree").at("features").at(0).at("params").at("embedded_body_names") ==
          json::array({"Body1", "Body2"}));
    fs::remove(step);
}

TEST_CASE("STEP products follow located solids and keep source ordinals when filtered") {
    using chudware::doc::doc_import_file;
    const fs::path step = tmp("named_solids.step");
    Handle(TDocStd_Document) doc = new TDocStd_Document("BinXCAF");
    const auto tool = XCAFDoc_DocumentTool::ShapeTool(doc->Main());
    const auto assembly = tool->NewShape();
    TDataStd_Name::Set(assembly, "Outer assembly");
    auto add = [&](const std::string& name, int x, int width) {
        const auto shape = BRepPrimAPI_MakeBox(width, 5, 4).Shape();
        const auto part = tool->AddShape(shape, false);
        TDataStd_Name::Set(part, TCollection_ExtendedString(name.c_str()));
        gp_Trsf placement;
        placement.SetTranslation(gp_Vec(x, 0, 0));
        tool->AddComponent(assembly, part, TopLoc_Location(placement));
    };
    add("Hub + collar", 30, 2);
    add("SOLID", 10, 3);
    add("Rail bracket", 20, 4);
    add("<tag>", 40, 5);
    add(std::string(150, 'a'), 50, 6);
    tool->UpdateAssemblies();
    STEPCAFControl_Writer writer;
    REQUIRE(writer.Transfer(doc));
    REQUIRE(writer.Write(step.string().c_str()) == IFSelect_RetDone);

    const auto all = doc_import_file(step.string(), "", false, "step");
    REQUIRE(body_count(all) == 5);
    const auto& params = all.at("tree").at("features").at(0).at("params");
    CHECK(params.at("embedded_body_names") ==
          json::array({"Hub + collar", "Body2", "Rail bracket", "Body4", "Body5"}));
    const auto selected = doc_import_file(step.string(), "", false, "step",
        {{"keep_bodies", json::array({"Rail bracket"})}});
    REQUIRE(body_count(selected) == 1);
    CHECK(selected.at("volume").get<double>() == doctest::Approx(80.0));
    fs::remove(step);
}

// The bodies of a STEP file are those the kernel's own reader gives. Returns the processor time
// each took, ours first.
static std::pair<double, double> check_step_bodies(const fs::path& step, std::size_t count) {
    const auto text = [](const std::vector<TopoDS_Shape>& bodies) {
        std::ostringstream out;
        BRepTools::Write(compound(bodies), out);
        return out.str();
    };
    const std::clock_t start = std::clock();
    STEPControl_Reader plain;
    REQUIRE(plain.ReadFile(step.string().c_str()) == IFSelect_RetDone);
    plain.TransferRoots();
    std::vector<TopoDS_Shape> expected;
    for (const TopoDS_Shape& body : chudware::doc::split_import_bodies(plain.OneShape()))
        expected.push_back(::geom::without_repeated_rims(body));
    const std::clock_t middle = std::clock();
    std::vector<TopoDS_Shape> bodies;
    for (const auto& body : chudware::doc::read_kernel_bodies(step.string(), "step"))
        bodies.push_back(body.second);
    const std::clock_t end = std::clock();
    REQUIRE(bodies.size() == count);
    CHECK(text(bodies) == text(expected));
    return {double(end - middle), double(middle - start)};
}

TEST_CASE("solids repaired at the same time are the ones the kernel's STEP reader gives") {
    // Six parts with curved edges, each placed three times in an assembly, in both units.
    const fs::path step = tmp("repaired_solids.step");
    Handle(TDocStd_Document) doc = new TDocStd_Document("BinXCAF");
    const auto tool = XCAFDoc_DocumentTool::ShapeTool(doc->Main());
    const auto assembly = tool->NewShape();
    std::vector<TopoDS_Shape> placed;
    for (int i = 0; i < 6; ++i) {
        const TopoDS_Shape shape = BRepAlgoAPI_Cut(
            BRepPrimAPI_MakeBox(20.0 + i, 15.0, 8.0).Shape(),
            BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(9, 7, -1), gp_Dir(0.1 * i, 0, 1)), 3.0, 12.0)
                .Shape()).Shape();
        const TopoDS_Shape solid = TopExp_Explorer(shape, TopAbs_SOLID).Current();
        const auto part = tool->AddShape(solid, false);
        for (int k = 0; k < 3; ++k) {
            gp_Trsf at;
            at.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(1, 2, 3)), 0.7 * k);
            at.SetTranslationPart(gp_Vec(40.0 * i, 30.0 * k, 0));
            tool->AddComponent(assembly, part, TopLoc_Location(at));
            placed.push_back(solid.Moved(TopLoc_Location(at)));
        }
    }
    tool->UpdateAssemblies();

    const auto compare = [&] { check_step_bodies(step, placed.size()); };
    for (const auto unit : {UnitsMethods_LengthUnit_Millimeter, UnitsMethods_LengthUnit_Inch}) {
        CAPTURE(static_cast<int>(unit));
        DESTEP_Parameters params;
        params.WriteUnit = unit;
        STEPCAFControl_Writer writer;
        REQUIRE(writer.Transfer(doc, params));
        REQUIRE(writer.Write(step.string().c_str()) == IFSelect_RetDone);
        compare();
    }
    chudware::doc::export_bodies(placed, step.string(), "step");
    compare();
    fs::remove(step);
}

TEST_CASE("a board with very many holes is repaired like any solid, without rereading it per hole") {
    const fs::path step = tmp("many_holes.step");
    constexpr int kSide = 32;
    BRepBuilderAPI_MakeFace face(gp_Pln(), 0, 3.0 * kSide, 0, 3.0 * kSide);
    for (int i = 0; i < kSide * kSide; ++i) {
        // Some loops run the wrong way and some neighbours overlap, for the repair to change.
        const double radius = i % 97 == 5 ? 1.7 : 0.4;
        const gp_Pnt at(3.0 * (i % kSide) + 1.5, 3.0 * (i / kSide) + 1.5, 0);
        TopoDS_Wire loop = BRepBuilderAPI_MakeWire(
            BRepBuilderAPI_MakeEdge(gp_Circ(gp_Ax2(at, gp::DZ()), radius)).Edge());
        if (i % 3) loop.Reverse();
        face.Add(loop);
    }
    std::vector<TopoDS_Shape> bodies{BRepPrimAPI_MakePrism(face.Face(), gp_Vec(0, 0, 1.6)).Shape()};
    for (int i = 0; i < 3; ++i)
        bodies.push_back(BRepPrimAPI_MakeBox(gp_Pnt(6.0 * i, 0, 1.6), 2, 2, 1).Shape());
    for (const bool alone : {false, true}) {
        if (alone) bodies.resize(1);
        STEPControl_Writer writer;
        for (const auto& body : bodies) writer.Transfer(body, STEPControl_AsIs);
        REQUIRE(writer.Write(step.string().c_str()) == IFSelect_RetDone);
        const auto [ours, kernel] = check_step_bodies(step, bodies.size());
        MESSAGE("processor time " << ours / CLOCKS_PER_SEC << " s, the kernel's reader "
                                  << kernel / CLOCKS_PER_SEC << " s");
#ifndef _WIN32  // std::clock is wall time there
        CHECK(ours < 0.8 * kernel);
#endif
    }
    fs::remove(step);
}

// A square plate with `side` x `side` round holes.
static TopoDS_Shape drilled_plate(int side) {
    BRepBuilderAPI_MakeFace face(gp_Pln(), 0, 3.0 * side, 0, 3.0 * side);
    for (int i = 0; i < side * side; ++i) {
        const gp_Pnt at(3.0 * (i % side) + 1.5, 3.0 * (i / side) + 1.5, 0);
        TopoDS_Wire loop = BRepBuilderAPI_MakeWire(
            BRepBuilderAPI_MakeEdge(gp_Circ(gp_Ax2(at, gp::DZ()), 0.8)).Edge());
        loop.Reverse();
        face.Add(loop);
    }
    return BRepPrimAPI_MakePrism(face.Face(), gp_Vec(0, 0, 2)).Shape();
}

TEST_CASE("saving and exporting a plate with very many holes compares no two of them") {
    const TopoDS_Shape plate = drilled_plate(24);
    const auto cpu = [](const auto& work) {
        const std::clock_t start = std::clock();
        work();
        return double(std::clock() - start) / CLOCKS_PER_SEC;
    };
    const double kernel_write = cpu([&] {
        STEPControl_Writer writer;
        std::ostringstream out;
        REQUIRE(writer.Transfer(plate, STEPControl_AsIs) == IFSelect_RetDone);
        REQUIRE(writer.WriteStream(out) == IFSelect_RetDone);
    });
    const double kernel_check = cpu([&] { REQUIRE(BRepCheck_Analyzer(plate).IsValid()); });
    const double save = cpu([&] {
        REQUIRE_FALSE(chudware::doc::stepplus_geometry_step_bytes({plate}).empty());
    });

    const fs::path step = tmp("drilled_plate.step");
    chudware::doc::export_bodies({plate}, step.string(), "step");
    const std::string id =
        chudware::doc::doc_import_file(step.string(), "", false, "step").at("doc_id");
    json exported;
    const double write_and_check = cpu([&] {
        exported = chudware::doc::doc_export_file(id, step.string(), "step", 0.05, 0.35, false, false);
    });
    CHECK(exported.at("validated") == true);
    CHECK(exported.at("valid_solids") == 1);
    chudware::doc::doc_close(id);
    fs::remove(step);
    MESSAGE("processor time: save " << save << " s, the kernel's writer " << kernel_write
            << " s; export " << write_and_check << " s, one check by the kernel " << kernel_check << " s");
#ifndef _WIN32  // std::clock is wall time there
    CHECK(save < 0.8 * kernel_write);
    CHECK(write_and_check < 0.8 * kernel_check);
#endif
}

// geometry.step is written without the kernel's graph of its entities and its second copy of the
// text, which took more memory than the rest together.
TEST_CASE("the STEP snapshot of a save is the kernel's file in much less memory") {
    namespace doc = chudware::doc;
    const auto kernel = [](const std::vector<TopoDS_Shape>& units, bool assembly) {
        STEPControl_Writer writer;
        doc::isolate_step_writer(writer);
        DESTEP_Parameters params;
        params.WriteSchema = DESTEP_Parameters::WriteMode_StepSchema_AP214IS;
        params.WriteUnit = UnitsMethods_LengthUnit_Millimeter;
        if (assembly) REQUIRE(doc::transfer_step_assembly(writer, params, units));
        for (std::size_t i = 0; !assembly && i < units.size(); ++i) {
            doc::choose_step_preparation(writer, {units[i]});
            REQUIRE(writer.Transfer(units[i], STEPControl_AsIs, params, i + 1 == units.size()) ==
                    IFSelect_RetDone);
        }
        std::ostringstream out;
        REQUIRE(writer.WriteStream(out) == IFSelect_RetDone);
        return out.str();
    };
    // Without the time and the numbers that the kernel counts through the life of the process.
    const auto comparable = [](std::string step) {
        const auto time = step.find("','", step.find("FILE_NAME(")) + 3;
        step.erase(time, step.find('\'', time) - time);
        for (const std::string name : {"'Product ", "OCCURRENCE('"})
            for (auto at = step.find(name); at != std::string::npos; at = step.find(name, at + 1)) {
                const auto number = at + name.size();
                step.erase(number, step.find('\'', number) - number);
            }
        return step;
    };
    gp_Trsf aside;
    aside.SetTranslation(gp_Vec(50, 0, 0));
    const TopoDS_Shape plate = drilled_plate(3), box = BRepPrimAPI_MakeBox(4, 5, 6).Shape();
    const TopoDS_Shape face = TopExp_Explorer(box, TopAbs_FACE).Current();
    const TopoDS_Shape moved = box.Moved(TopLoc_Location(aside));
    for (const auto& units : std::vector<std::vector<TopoDS_Shape>>{
             {box}, {plate, box}, {face}, {box, face, moved}})
        CHECK((comparable(doc::stepplus_geometry_step_bytes(units)) == comparable(kernel(units, false))));
    CHECK((comparable(doc::stepplus_geometry_step_bytes({box, plate, moved}, true)) ==
           comparable(kernel({box, plate, moved}, true))));
    CHECK(doc::stepplus_geometry_step_bytes({}).empty());
    CHECK(doc::stepplus_geometry_step_bytes({TopoDS_Shape()}).empty());

    const TopoDS_Shape large = drilled_plate(60);
    std::string ours, theirs;
#if defined(__linux__) && defined(__GLIBC__)
    const auto added_mb = [](const auto& work) {
        const auto kept_mb = [](const std::string& name) {
            std::ifstream status("/proc/self/status");
            for (std::string line; std::getline(status, line);)
                if (line.rfind(name, 0) == 0) return std::stod(line.substr(name.size())) / 1024;
            return 0.0;
        };
        malloc_trim(0);
        std::ofstream("/proc/self/clear_refs") << 5;  // forget the peak so far
        const double before = kept_mb("VmRSS:");
        work();
        return kept_mb("VmHWM:") - before;
    };
    const double ours_mb = added_mb([&] { ours = doc::stepplus_geometry_step_bytes({large}); });
    const double kernel_mb = added_mb([&] { theirs = kernel({large}, false); });
    MESSAGE("MB added: " << ours_mb << ", by the kernel's writer " << kernel_mb);
    CHECK(ours_mb < 0.7 * kernel_mb);
#else
    ours = doc::stepplus_geometry_step_bytes({large});
    theirs = kernel({large}, false);
#endif
    CHECK((comparable(ours) == comparable(theirs)));
}

TEST_CASE("STEP writers of several threads do not change each other's settings") {
    // Two square holes that meet in one corner. Only the kernel's SplitCommonVertex, which every
    // writer runs unless told otherwise, gives each of them a corner of its own.
    const auto corner = [](double x, double y) {
        return TopoDS_Vertex(BRepBuilderAPI_MakeVertex(gp_Pnt(x, y, 0)));
    };
    const TopoDS_Vertex common = corner(10, 10);
    const auto loop = [](const std::vector<TopoDS_Vertex>& at) {
        BRepBuilderAPI_MakeWire wire;
        for (std::size_t i = 0; i < at.size(); ++i)
            wire.Add(BRepBuilderAPI_MakeEdge(at[i], at[(i + 1) % at.size()]).Edge());
        return wire.Wire();
    };
    BRepBuilderAPI_MakeFace face(gp_Pln(), 0, 20, 0, 20);
    face.Add(loop({common, corner(10, 5), corner(5, 5), corner(5, 10)}));
    face.Add(loop({common, corner(10, 15), corner(15, 15), corner(15, 10)}));
    const TopoDS_Shape touching = BRepPrimAPI_MakePrism(face.Face(), gp_Vec(0, 0, 2)).Shape();
    const TopoDS_Shape plain = drilled_plate(4);

    const auto corners = [](const std::string& step) {
        int count = 0;
        for (auto at = step.find("VERTEX_POINT("); at != std::string::npos;
             at = step.find("VERTEX_POINT(", at + 1))
            ++count;
        return count;
    };
    const auto kernel = [&](const TopoDS_Shape& shape, const ShapeProcess::OperationsFlags* steps) {
        STEPControl_Writer writer;
        if (steps) writer.SetShapeProcessFlags(*steps);
        std::ostringstream out;
        REQUIRE(writer.Transfer(shape, STEPControl_AsIs) == IFSelect_RetDone);
        REQUIRE(writer.WriteStream(out) == IFSelect_RetDone);
        return corners(out.str());
    };
    // Without what differs between any two files: the time in the header, and the numbers of the
    // placements, which the kernel counts through the life of the process.
    const auto ours = [](const std::vector<TopoDS_Shape>& bodies) {
        std::string step = chudware::doc::stepplus_geometry_step_bytes(bodies, true);
        step.erase(0, step.find("DATA;"));
        const std::string usage = "NEXT_ASSEMBLY_USAGE_OCCURRENCE('";
        for (auto at = step.find(usage); at != std::string::npos; at = step.find(usage, at + 1)) {
            const auto number = at + usage.size();
            step.erase(number, step.find('\'', number) - number);
        }
        step.erase(std::remove_if(step.begin(), step.end(),
                                  [](char c) { return c == ' ' || c == '\n'; }), step.end());
        return step;
    };
    ShapeProcess::OperationsFlags none, usual;
    none.set(ShapeProcess::Operation::DirectFaces);
    usual.set(ShapeProcess::Operation::DirectFaces);
    usual.set(ShapeProcess::Operation::SplitCommonVertex);
    REQUIRE(kernel(touching, &none) == 22);
    REQUIRE(kernel(touching, &usual) == 24);

    // From ours to the others: a plate that needs no splitting leaves it on for them.
    const std::string plate = ours({plain});
    CHECK(kernel(touching, nullptr) == 24);
    // From the others to ours.
    kernel(plain, &none);
    const std::string split = ours({touching});
    CHECK(corners(split) == 24);
    kernel(plain, &usual);

    // At the same time: a part, a part that needs splitting, and an assembly that repeats one.
    gp_Trsf aside;
    aside.SetTranslation(gp_Vec(50, 0, 0));
    const std::vector<std::vector<TopoDS_Shape>> sets{
        {plain}, {touching}, {plain, plain.Moved(TopLoc_Location(aside))}};
    const std::vector<std::string> expected{plate, split, ours(sets[2])};
    std::atomic<int> different{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 20; ++i)
                if (ours(sets[(t + i) % 3]) != expected[(t + i) % 3]) ++different;
        });
    for (std::thread& thread : threads) thread.join();
    for (const std::string& step : expected) CHECK_FALSE(step.empty());
    CHECK(different == 0);
}

TEST_CASE("compact STEP replies count bodies and omit bulk data without changing geometry") {
    const fs::path step = tmp("compact.step");
    std::vector<TopoDS_Shape> bodies;
    for (int i = 0; i < 65; ++i)
        bodies.push_back(BRepPrimAPI_MakeBox(gp_Pnt(2 * i, 0, 0), 1, 1, 1).Shape());
    chudware::doc::export_bodies(bodies, step.string(), "step");
    const json r = chudware::doc::doc_import_file(step.string(), "", false, "",
                                                   {{"compact_step", true}, {"display_quality", "draft"}});
    CHECK(r.at("display_quality") == "draft");
    fs::remove(step);
    CHECK(r.at("body_count") == 65);
    CHECK(r.at("tess").at("bodies_omitted") == 65);
    CHECK_FALSE(r.at("tess").contains("bodies"));
    CHECK_FALSE(r.contains("tree"));
    CHECK_FALSE(r.contains("owner_map"));
    CHECK(r.at("features").at(0).at("type") == "import");
    CHECK_FALSE(r.at("features").at(0).contains("params"));
    CHECK(r.at("volume").get<double>() == doctest::Approx(65.0));
}

TEST_CASE("a reply that only names the features leaves out the text of an imported mesh") {
    const fs::path stl = tmp("compact_tree.stl");
    chudware::doc::export_bodies({BRepPrimAPI_MakeCylinder(5.0, 10.0).Shape()}, stl.string(), "stl");
    json whole = chudware::doc::doc_import_file(stl.string(), "", false, "");
    json brief = chudware::doc::doc_import_file(stl.string(), "", false, "", {{"compact_tree", true}});
    fs::remove(stl);
    const json feature = whole.at("tree").at("features").at(0);
    CHECK(feature.at("params").at("embedded_brep").get<std::string>().size() > 10000);
    CHECK(brief.at("features") == json::array({{{"id", feature.at("id")}, {"name", feature.at("name")},
                                                {"type", "import"}}}));
    CHECK(brief.at("owner_map_features") == whole.at("owner_map").size());
    CHECK_FALSE(brief.contains("tree"));
    CHECK_FALSE(brief.contains("owner_map"));
    CHECK(brief.dump().size() < 10000);
    CHECK(brief.at("volume") == whole.at("volume"));
    for (const char* key : {"tree", "owner_map", "doc_id", "tess", "rebuild", "model_history"}) whole.erase(key);
    for (const auto& [key, value] : whole.items()) CHECK_MESSAGE(brief.at(key) == value, key);
    // The document itself is complete.
    const json tree = chudware::doc::doc_activate(brief.at("doc_id").get<std::string>()).at("tree");
    CHECK(tree.at("features").at(0).at("params").at("embedded_brep") ==
          feature.at("params").at("embedded_brep"));
}

// A STEP that carries construction wires beside a solid (e.g. an AutoCAD drawing exported
// with its profile lines) must open: the free wire is reference geometry, not an empty body.
TEST_CASE("STEP with free construction wires opens with every body") {
    using chudware::doc::doc_import_file;
    const fs::path step = tmp("solid_and_wire.step");
    const TopoDS_Shape wire = BRepBuilderAPI_MakeWire(
        BRepBuilderAPI_MakeEdge(gp_Pnt(40, 0, 0), gp_Pnt(60, 0, 0)).Edge()).Shape();
    chudware::doc::export_bodies({compound({BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape(), wire})},
                                 step.string(), "step");
    const json r = doc_import_file(step.string(), "", false, "");
    REQUIRE(r.contains("rebuild"));
    for (const json& st : r["rebuild"]["feature_status"])
        CHECK_MESSAGE(st.value("ok", false), st.dump());
    CHECK(r.value("volume", 0.0) == doctest::Approx(1000.0).epsilon(1e-6));
    fs::remove(step);
}

TEST_CASE("a boss that touches the edge of its plate keeps its volume through STEP") {
    // OCCT's reader walks the rim of one boss of this propeller guard twice.
    const auto guard = chudware::doc::import_bodies(
        chudware::source::path("core/tests/fixtures/prop_guard_ring.brep"), "brep");
    REQUIRE(guard.size() == 1);
    const double volume = vol(guard[0].second);
    CHECK(volume == doctest::Approx(13536.55).epsilon(1e-6));
    gp_Trsf turned;
    turned.SetRotation(gp_Ax1(gp_Pnt(200, 0, 0), gp_Dir(0, 1, 1)), 1.0);
    const fs::path path = tmp("guard.step");
    chudware::doc::export_bodies({guard[0].second, guard[0].second.Moved(turned)}, path.string(), "step");
    const auto bodies = chudware::doc::import_bodies(path.string(), "step");
    REQUIRE(bodies.size() == 2);
    for (const auto& body : bodies) {
        CHECK(vol(body.second) == doctest::Approx(volume).epsilon(1e-6));
        CHECK(BRepCheck_Analyzer(body.second).IsValid());
    }

    // A document saved before the import took the second rim out holds the part as OCCT read it.
    STEPControl_Reader reader;
    REQUIRE(reader.ReadFile(path.string().c_str()) == IFSelect_RetDone);
    reader.TransferRoots();
    fs::remove(path);
    const json document = chudware::doc::doc_new("part", "SavedGuard");
    const std::string id = document.at("doc_id").get<std::string>();
    const json params{{"format", "step"}, {"source_path", "guard.step"}, {"embedded_bodies", 2},
                      {"embedded_brep", chudware::doc::shape_to_brep_b64(reader.OneShape())}};
    const json opened = chudware::doc::doc_apply_ops(
        id, -1, json::array({{{"op", "add_feature"},
                              {"feature", {{"type", "import"}, {"name", "Guards"}, {"params", params}}}}}),
        false);
    CHECK(opened.at("exact").at("volume_mm3").get<double>() == doctest::Approx(2 * volume).epsilon(1e-6));
    CHECK(opened.at("exact").at("invalid_bodies").empty());
    chudware::doc::doc_close(id);
}

TEST_CASE("a hole whose rim a face lists twice is taken out of the volume once") {
    // A 20 x 20 x 5 mm plate with an 8 mm hole. The top face names the rim of the hole twice.
    const TopoDS_Shape plate =
        BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(20.0, 20.0, 5.0).Shape(),
                        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(10, 10, -1), gp_Dir(0, 0, 1)), 4.0, 7.0).Shape())
            .Shape();
    BRep_Builder builder;
    TopoDS_Shell shell;
    builder.MakeShell(shell);
    int doubled = 0;
    for (TopExp_Explorer ex(plate, TopAbs_FACE); ex.More(); ex.Next()) {
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        Bnd_Box box;
        BRepBndLib::Add(face, box);
        if (face.NbChildren() < 2 || box.CornerMin().Z() < 4.0) {
            builder.Add(shell, face);
            continue;
        }
        const TopoDS_Wire outline = BRepTools::OuterWire(face);
        TopoDS_Shape twice = face.EmptyCopied();
        for (TopoDS_Iterator wire(face); wire.More(); wire.Next()) {
            builder.Add(twice, wire.Value());
            if (!wire.Value().IsSame(outline)) builder.Add(twice, wire.Value());
        }
        builder.Add(shell, twice);
        ++doubled;
    }
    REQUIRE(doubled == 1);
    shell.Closed(true);
    TopoDS_Solid solid;
    builder.MakeSolid(solid);
    builder.Add(solid, shell);
    REQUIRE_FALSE(BRepCheck_Analyzer(solid).IsValid());

    const fs::path path = tmp("rim_listed_twice.step");
    chudware::doc::export_bodies({solid}, path.string(), "step");
    const auto bodies = chudware::doc::import_bodies(path.string(), "step");
    fs::remove(path);
    REQUIRE(bodies.size() == 1);
    CHECK(vol(bodies[0].second) == doctest::Approx(5.0 * (400.0 - 16.0 * std::acos(-1.0))).epsilon(1e-9));
    CHECK(BRepCheck_Analyzer(bodies[0].second).IsValid());
}

TEST_CASE("mixed STEP and BREP preserve surface bodies after stable solid ordinals") {
    const TopoDS_Shape first = BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape();
    const TopoDS_Shape second =
        BRepPrimAPI_MakeBox(gp_Pnt(20, 0, 0), 2.0, 4.0, 6.0).Shape();
    const TopoDS_Face shell_face =
        BRepBuilderAPI_MakeFace(gp_Pln(gp_Pnt(40, 0, 0), gp_Dir(0, 0, 1)),
                                0.0, 5.0, 0.0, 6.0).Face();
    TopoDS_Shell shell;
    BRep_Builder builder;
    builder.MakeShell(shell);
    builder.Add(shell, shell_face);
    const TopoDS_Face face =
        BRepBuilderAPI_MakeFace(gp_Pln(gp_Pnt(70, 0, 0), gp_Dir(0, 0, 1)),
                                0.0, 2.0, 0.0, 3.0).Face();
    // Surfaces deliberately precede/interleave solids: existing solid body IDs
    // must not shift when the previously discarded surfaces become visible.
    const TopoDS_Compound mixed = compound({shell, first, face, second});
    for (const std::string format : {"step", "brep"}) {
        CAPTURE(format);
        const fs::path path = tmp("mixed_surfaces." + format);
        chudware::doc::export_bodies({mixed}, path.string(), format);
        const auto bodies = chudware::doc::import_bodies(path.string(), format);
        REQUIRE(bodies.size() == 4);
        for (std::size_t i = 0; i < bodies.size(); ++i)
            CHECK(bodies[i].first == "Body" + std::to_string(i + 1));
        CHECK(bodies[0].second.ShapeType() == TopAbs_SOLID);
        CHECK(bodies[1].second.ShapeType() == TopAbs_SOLID);
        CHECK(vol(bodies[0].second) == doctest::Approx(1000.0));
        CHECK(vol(bodies[1].second) == doctest::Approx(48.0));
        GProp_GProps center;
        BRepGProp::VolumeProperties(bodies[1].second, center);
        CHECK(center.CentreOfMass().X() == doctest::Approx(21.0));
        double surface_area = 0.0;
        for (std::size_t i = 2; i < bodies.size(); ++i) {
            CHECK_FALSE(TopExp_Explorer(bodies[i].second, TopAbs_SOLID).More());
            GProp_GProps area;
            BRepGProp::SurfaceProperties(bodies[i].second, area);
            surface_area += area.Mass();
        }
        CHECK(surface_area == doctest::Approx(36.0));
        check_unique_topology(bodies, TopAbs_FACE, 14);
        check_unique_topology(bodies, TopAbs_EDGE, 32);
        const json imported =
            chudware::doc::doc_import_file(path.string(), "", false, format);
        auto check_document = [](const json& response) {
            REQUIRE(body_count(response) == 4);
            const auto& rows = response.at("tess").at("bodies");
            CHECK(rows[0].at("kind") == "solid");
            CHECK(rows[1].at("kind") == "solid");
            CHECK(rows[2].at("kind") == "surface");
            CHECK(rows[3].at("kind") == "surface");
            CHECK(response.at("volume").get<double>() == doctest::Approx(1048.0));
            const json census = chudware::doc::doc_eval_model_integrity(
                response.at("doc_id").get<std::string>(), {{"include_nearest", false}});
            REQUIRE(census.at("solids").size() == 2);
            REQUIRE(census.at("non_solids").size() == 2);
            CHECK(census.at("solids")[0].at("volume_mm3").get<double>() ==
                  doctest::Approx(1000.0));
            CHECK(census.at("solids")[1].at("volume_mm3").get<double>() ==
                  doctest::Approx(48.0));
            CHECK(census.at("non_solids")[0].at("body_id") == 3);
            CHECK(census.at("non_solids")[1].at("body_id") == 4);
            CHECK_FALSE(census.at("complete").get<bool>());
        };
        check_document(imported);
        const fs::path native = tmp("mixed_surfaces_" + format + ".step+");
        chudware::doc::doc_save(imported.at("doc_id").get<std::string>(), native.string());
        fs::remove(path);
        const json reopened = chudware::doc::doc_open(native.string(), false);
        check_document(reopened);
        const json destination = chudware::doc::doc_new("part", "MixedNativeImport");
        const json reimported = chudware::doc::doc_import_file(
            native.string(), destination.at("doc_id").get<std::string>(), false, "");
        check_document(reimported);
        chudware::doc::doc_close(imported.at("doc_id").get<std::string>());
        chudware::doc::doc_close(reopened.at("doc_id").get<std::string>());
        chudware::doc::doc_close(destination.at("doc_id").get<std::string>());
        fs::remove(native);
    }
}

TEST_CASE("mixed BREP keeps free curves and points without duplicating owned topology") {
    const TopoDS_Shape solid = BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape();
    const TopoDS_Face face =
        BRepBuilderAPI_MakeFace(gp_Pln(gp_Pnt(40, 0, 0), gp_Dir(0, 0, 1)),
                                0.0, 5.0, 0.0, 6.0).Face();
    TopoDS_Shell shell;
    BRep_Builder builder;
    builder.MakeShell(shell);
    builder.Add(shell, face);
    const TopoDS_Shape wire = BRepBuilderAPI_MakeWire(
        BRepBuilderAPI_MakeEdge(gp_Pnt(60, 0, 0), gp_Pnt(61, 0, 0)).Edge()).Shape();
    const TopoDS_Shape edge =
        BRepBuilderAPI_MakeEdge(gp_Pnt(70, 0, 0), gp_Pnt(71, 0, 0)).Shape();
    const TopoDS_Shape vertex = BRepBuilderAPI_MakeVertex(gp_Pnt(80, 0, 0)).Shape();
    // New containers around existing members are not new authored geometry.
    TopoDS_Shell overlapping_shell;
    builder.MakeShell(overlapping_shell);
    builder.Add(overlapping_shell, TopExp_Explorer(solid, TopAbs_FACE).Current());
    builder.Add(overlapping_shell, face);
    const TopoDS_Shape overlapping_wire = BRepBuilderAPI_MakeWire(
        TopoDS::Edge(TopExp_Explorer(solid, TopAbs_EDGE).Current())).Shape();
    const TopoDS_Compound mixed = compound({
        overlapping_shell, overlapping_wire, face, wire, solid, shell, edge, vertex,
        TopExp_Explorer(solid, TopAbs_FACE).Current(),
        TopExp_Explorer(solid, TopAbs_SHELL).Current(),
        TopExp_Explorer(face, TopAbs_WIRE).Current(),
        TopExp_Explorer(wire, TopAbs_EDGE).Current(),
        TopExp_Explorer(edge, TopAbs_VERTEX).Current()});
    const fs::path path = tmp("mixed_aliases.brep");
    chudware::doc::export_bodies({mixed}, path.string(), "brep");
    const auto bodies = chudware::doc::import_bodies(path.string(), "brep");
    REQUIRE(bodies.size() == 5);
    CHECK(bodies[0].second.ShapeType() == TopAbs_SOLID);
    CHECK(bodies[1].second.ShapeType() == TopAbs_SHELL);
    CHECK(bodies[2].second.ShapeType() == TopAbs_WIRE);
    CHECK(bodies[3].second.ShapeType() == TopAbs_EDGE);
    CHECK(bodies[4].second.ShapeType() == TopAbs_VERTEX);
    check_unique_topology(bodies, TopAbs_FACE, 7);
    check_unique_topology(bodies, TopAbs_EDGE, 18);
    check_unique_topology(bodies, TopAbs_VERTEX, 17);
    fs::remove(path);

    const fs::path surface_path = tmp("surfaces_only.brep");
    chudware::doc::export_bodies({compound({shell, wire, edge, vertex})},
                                surface_path.string(), "brep");
    const auto surfaces =
        chudware::doc::import_bodies(surface_path.string(), "brep");
    REQUIRE(surfaces.size() == 1);
    CHECK(surfaces.front().second.ShapeType() == TopAbs_COMPOUND);
    CHECK_FALSE(TopExp_Explorer(surfaces.front().second, TopAbs_SOLID).More());
    check_unique_topology(surfaces, TopAbs_FACE, 1);
    check_unique_topology(surfaces, TopAbs_EDGE, 6);
    fs::remove(surface_path);
}

TEST_CASE("every solid of a large IGES file comes back valid and in order") {
    // The reader repairs the parts at the same time; two of them touch.
    const fs::path path = tmp("many_solids.iges");
    std::vector<TopoDS_Shape> parts;
    for (int i = 0; i < 12; ++i)
        parts.push_back(BRepAlgoAPI_Cut(
            BRepPrimAPI_MakeBox(gp_Pnt(i < 2 ? 10.0 * i : 30.0 * i, 0, 0), 10.0, 12.0 + i, 5.0)
                .Shape(),
            BRepPrimAPI_MakeCylinder(
                gp_Ax2(gp_Pnt((i < 2 ? 10.0 * i : 30.0 * i) + 5, 6, -1), gp_Dir(0, 0, 1)),
                2.0, 7.0).Shape()).Shape());
    chudware::doc::export_bodies(parts, path.string(), "iges");
    const auto bodies = chudware::doc::import_bodies(path.string(), "iges");
    REQUIRE(bodies.size() == parts.size());
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        CAPTURE(i);
        CHECK(TopExp_Explorer(bodies[i].second, TopAbs_SOLID).More());
        CHECK(BRepCheck_Analyzer(bodies[i].second).IsValid());
        GProp_GProps props;
        BRepGProp::VolumeProperties(bodies[i].second, props);
        CHECK(props.Mass() == doctest::Approx(5.0 * (10.0 * (12.0 + i) - 4.0 * M_PI)).epsilon(1e-6));
    }
    fs::remove(path);
}

TEST_CASE("an IGES file of a plate with very many holes is read like the kernel's, and quicker") {
    const fs::path path = tmp("many_holes.iges");
    const auto spoiled = [](const TopoDS_Shape& plate) {
        // One more loop inside the second hole of both flat faces.
        BRepTools_ReShape change;
        for (TopExp_Explorer ex(plate, TopAbs_FACE); ex.More(); ex.Next()) {
            if (ex.Current().NbChildren() < 100) continue;
            const TopoDS_Face face = TopoDS::Face(ex.Current().Oriented(TopAbs_FORWARD));
            TopoDS_Iterator loop(face);
            loop.Next();
            gp_Trsf shrink;
            shrink.SetScale(BRepAdaptor_Curve(TopoDS::Edge(
                TopExp_Explorer(loop.Value(), TopAbs_EDGE).Current())).Circle().Location(), 0.5);
            TopoDS_Shape changed = face.EmptyCopied();
            BRep_Builder builder;
            for (TopoDS_Iterator it(face); it.More(); it.Next()) builder.Add(changed, it.Value());
            builder.Add(changed, BRepBuilderAPI_Transform(loop.Value(), shrink, true).Shape());
            change.Replace(face, changed);
        }
        return change.Apply(plate);
    };
    const TopoDS_Shape good = drilled_plate(24);
    for (const bool sound : {true, false}) {
        CAPTURE(sound);
        IGESControl_Writer writer("MM", 1);
        REQUIRE(writer.AddShape(sound ? good : spoiled(good)));
        writer.ComputeModel();
        REQUIRE(writer.Write(path.string().c_str()));
        const auto bodies = chudware::doc::import_bodies(path.string(), "iges");
        std::clock_t start = std::clock();
        IGESControl_Reader reader;
        REQUIRE(reader.ReadFile(path.string().c_str()) == IFSelect_RetDone);
        reader.TransferRoots();
        BRepBuilderAPI_Sewing sewing(0.01);
        sewing.Add(reader.OneShape());
        sewing.Perform();
        ShapeFix_Shape fix(sewing.SewedShape());
        fix.Perform();
        TopExp_Explorer shell(fix.Shape(), TopAbs_SHELL);
        REQUIRE(shell.More());
        const TopoDS_Shape solid = ShapeFix_Solid().SolidFromShell(TopoDS::Shell(shell.Current()));
        const bool valid = BRepCheck_Analyzer(solid).IsValid();
        const double kernel = double(std::clock() - start) / CLOCKS_PER_SEC;
        CHECK(valid == sound);
        REQUIRE(bodies.size() == 1);
        // A solid that is not valid stays the shell that it was read as.
        CHECK(TopExp_Explorer(bodies[0].second, TopAbs_SOLID).More() == valid);
        if (!sound) continue;
        CHECK(BRepCheck_Analyzer(bodies[0].second).IsValid());
        GProp_GProps ours_volume, volume;
        BRepGProp::VolumeProperties(bodies[0].second, ours_volume);
        BRepGProp::VolumeProperties(good, volume);
        CHECK(ours_volume.Mass() == doctest::Approx(volume.Mass()).epsilon(1e-9));
        // An export reads its file back, repairs it and checks it twice.
        start = std::clock();
        chudware::doc::export_bodies({good}, path.string(), "iges");
        const double ours = double(std::clock() - start) / CLOCKS_PER_SEC;
        MESSAGE("processor time " << ours << " s, reading it once with the kernel " << kernel << " s");
#ifndef _WIN32  // std::clock is wall time there
        CHECK(ours < 0.8 * kernel);
#endif
    }
    fs::remove(path);
}

TEST_CASE("IGES shell promotion retains every closed shell and detached surface") {
    const fs::path path = tmp("multiple_shells.iges");
    const TopoDS_Shape first = BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape();
    const TopoDS_Shape second =
        BRepPrimAPI_MakeBox(gp_Pnt(20, 0, 0), 2.0, 4.0, 6.0).Shape();
    const TopoDS_Shape face =
        BRepBuilderAPI_MakeFace(gp_Pln(gp_Pnt(40, 0, 0), gp_Dir(0, 0, 1)),
                                0.0, 5.0, 0.0, 6.0).Shape();
    // Face-mode output exercises import sewing/promotion, not a prebuilt solid.
    IGESControl_Writer writer("MM", 0);
    REQUIRE(writer.AddShape(TopExp_Explorer(first, TopAbs_SHELL).Current()));
    REQUIRE(writer.AddShape(TopExp_Explorer(second, TopAbs_SHELL).Current()));
    REQUIRE(writer.AddShape(face));
    writer.ComputeModel();
    REQUIRE(writer.Write(path.string().c_str()));
    const auto bodies = chudware::doc::import_bodies(path.string(), "iges");
    REQUIRE(bodies.size() == 3);
    CHECK(bodies[0].second.ShapeType() == TopAbs_SOLID);
    CHECK(bodies[1].second.ShapeType() == TopAbs_SOLID);
    CHECK(vol(bodies[0].second) + vol(bodies[1].second) == doctest::Approx(1048.0));
    CHECK_FALSE(TopExp_Explorer(bodies[2].second, TopAbs_SOLID).More());
    GProp_GProps area;
    BRepGProp::SurfaceProperties(bodies[2].second, area);
    CHECK(area.Mass() == doctest::Approx(30.0));
    check_unique_topology(bodies, TopAbs_FACE, 13);
    check_unique_topology(bodies, TopAbs_EDGE, 28);
    fs::remove(path);
}

// --- N-8 + manual import + N-4 round-trip. ---------------------------------------------
TEST_CASE("saved .step+ survives source deletion; open/import route by extension") {
    using chudware::doc::doc_import_file;
    using chudware::doc::doc_open;
    using chudware::doc::doc_save;

    fs::path step = tmp("one_solid.step");
    std::vector<TopoDS_Shape> one = {BRepPrimAPI_MakeBox(12.0, 12.0, 12.0).Shape()};
    chudware::doc::export_bodies(one, step.string(), "step");

    // Manual import: doc_open on a NON-.step+ file imports it as a fresh part doc.
    json opened = doc_open(step.string(), false);
    CHECK(body_count(opened) == 1);

    // Import + bake + save as native .step+.
    json imp = doc_import_file(step.string(), "", false, "");
    const std::string did = imp.at("doc_id").get<std::string>();
    CHECK(body_count(imp) == 1);
    fs::path native = tmp("baked.step+");
    doc_save(did, native.string());

    // DELETE the source STEP — the saved .step+ must still rebuild the body from its
    // embedded geometry (N-8). Reopen and confirm the body is still there.
    fs::remove(step);
    json reopened = doc_open(native.string(), false);
    CHECK(body_count(reopened) == 1);

    // N-4: doc_import_file on a .step+ routes to doc_open (reopens the doc) rather than
    // failing the format sniffer.
    json reimported = doc_import_file(native.string(), "", false, "");
    CHECK(body_count(reimported) == 1);

    fs::remove(native);
}

// A closed mesh of 40,000 triangles makes a document this large. A box with text after it does too, without
// the minutes and the memory of the mesh.
TEST_CASE("a part whose imported geometry makes its document larger than 64 MiB is saved and opens again") {
    using namespace chudware::doc;
    std::string text;
    double height = 30.0;
    // Without the padding of base64 more can follow. The kernel reads to the end of the shape.
    do text = shape_to_brep_b64(BRepPrimAPI_MakeBox(10.0, 20.0, height += 0.125).Shape());
    while (text.back() == '=');
    text.reserve(68'000'000);
    std::uint64_t state = 1;
    while (text.size() < 68'000'000 - 4) {
        state = state * 6364136223846793005u + 1442695040888963407u;
        for (int i = 0; i < 4; ++i)
            text += "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[state >> (58 - 6 * i) & 63];
    }
    const std::string id = doc_new("part", "LargeImport").at("doc_id");
    json params = {{"source_path", "gone.step"}, {"format", "step"}, {"embedded_bodies", 1}};
    params["embedded_brep"] = text;
    doc_apply_ops(id, -1, json::array({{{"op", "add_feature"},
        {"feature", {{"type", "import"}, {"name", "Scan"}, {"params", std::move(params)}}}}}), false);
    const fs::path path = tmp("large_document.step+"), snapshot = tmp("large_document_recovery.step+");
    doc_save(id, snapshot.string(), /*preserve_path=*/true);  // what an autosave writes
    doc_save(id, path.string());
    doc_close(id);
    for (const auto& file : {path, snapshot}) {
        mz_zip_archive zip{};
        REQUIRE(mz_zip_reader_init_file(&zip, file.string().c_str(), 0));
        mz_zip_archive_file_stat stat{};
        REQUIRE(mz_zip_reader_file_stat(&zip, mz_zip_reader_locate_file(&zip, "document.json", nullptr, 0), &stat));
        CHECK(stat.m_uncomp_size > 64u * 1024u * 1024u);
        mz_zip_reader_end(&zip);
        const json opened = doc_open(file.string(), true);
        const std::string again = opened.at("doc_id");
        CHECK(body_count(opened) == 1);
        CHECK(opened.at("exact").at("volume_mm3").get<double>() == doctest::Approx(200.0 * height));
        CHECK((opened.at("tree").at("features").at(0).at("params").at("embedded_brep") == text));
        doc_close(again);
        fs::remove(file);
    }
}

TEST_CASE("modern SolidWorks part becomes native geometry and meshes with Polyhedral-FEA") {
    using chudware::doc::doc_import_file;
    using chudware::doc::doc_open;
    using chudware::doc::doc_save;
    using chudware::doc::export_bodies;
    using chudware::doc::import_bodies;

    const fs::path source = write_modern_solidworks("portable_part", false);
    const auto bodies = import_bodies(source.string(), "sldprt");
    REQUIRE(bodies.size() == 1);
    CHECK(vol(bodies.front().second) == doctest::Approx(1000.0).epsilon(1e-5));

    // The sewn B-rep must reach the display tessellator with a normal-bearing
    // Poly_Triangulation (without it the box renders from recomputed flat normals, and a
    // curved import renders as discrete facets). The normals are DERIVED from the soup, not
    // read from the file: the fixture authors +Z on every face, which is wrong on four of
    // the six, and a 40 deg crease angle keeps a box's faces flat. Composed with the face
    // orientation exactly as core/geom/tessellate.cpp does, every normal must therefore
    // point OUT of the 10 mm box — which is also the winding/orientation contract.
    const gp_Pnt center(5.0, 5.0, 5.0);
    int faces_with_normals = 0;
    for (TopExp_Explorer fx(bodies.front().second, TopAbs_FACE); fx.More(); fx.Next()) {
        const TopoDS_Face face = TopoDS::Face(fx.Current());
        TopLoc_Location loc;
        Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        REQUIRE(!tri.IsNull());
        REQUIRE(tri->HasNormals());
        ++faces_with_normals;
        const double sign = (face.Orientation() == TopAbs_REVERSED) ? -1.0 : 1.0;
        for (int ni = 1; ni <= tri->NbNodes(); ++ni) {
            gp_Pnt node = tri->Node(ni);
            gp_Dir nv = tri->Normal(ni);
            if (!loc.IsIdentity()) {
                node.Transform(loc.Transformation());
                nv.Transform(loc.Transformation());
            }
            const gp_Vec outward(center, node);
            CHECK(sign * gp_Vec(nv).Dot(outward) > 0.0);
            // A box has only 90 deg creases: nothing smooths, so each normal is axis-aligned.
            const double ax = std::abs(nv.X()), ay = std::abs(nv.Y()), az = std::abs(nv.Z());
            CHECK(std::max({ax, ay, az}) == doctest::Approx(1.0).epsilon(1e-6));
        }
    }
    CHECK(faces_with_normals == 6);  // six quads, each one planar face of two triangles

    json imported = doc_import_file(source.string(), "", false, "sldprt");
    REQUIRE(body_count(imported) == 1);
    CHECK(imported.value("import_fidelity", std::string()) == "saved_display_tessellation");
    CHECK(imported.value("editable_as", std::string()) == "baked_brep");
    const std::string doc_id = imported.at("doc_id").get<std::string>();
    const fs::path native = tmp("portable_part.step+");
    doc_save(doc_id, native.string());

    // The native document carries baked B-rep geometry; the proprietary source is provenance,
    // not a runtime dependency.
    fs::remove(source);
    json reopened = doc_open(native.string(), false);
    CHECK(body_count(reopened) == 1);

#ifdef CHUDWARE_WITH_POLYMESH
  const fs::path step = tmp("portable_part.step");
  std::vector<TopoDS_Shape> shapes = {bodies.front().second};
  export_bodies(shapes, step.string(), "step");
  chudware::sim::MeshOptions options;
  options.fineness = 0.4;
  options.order = 1;
  const chudware::sim::MeshOut mesh =
      chudware::sim::mesh_step(step.string(), options);
  REQUIRE_MESSAGE(mesh.ok, mesh.error);
  CHECK(mesh.n_elems > 0);
  CHECK(mesh.n_nodes > 0);
  CHECK(mesh.mesh_type_used == "tet4");
#endif

  fs::remove(native);
#ifdef CHUDWARE_WITH_POLYMESH
  fs::remove(step);
#endif
}

TEST_CASE("modern SolidWorks assembly preserves instances and transforms") {
    const fs::path source = write_modern_solidworks("portable_assembly", true);
    const auto bodies = chudware::doc::import_bodies(source.string(), "sldasm");
    REQUIRE(bodies.size() == 2);
    CHECK(bodies[0].first == "Tetra-1");
    CHECK(bodies[1].first == "Tetra-2");

    std::array<double, 2> center_x{};
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(bodies[i].second, props);
        CHECK(props.Mass() == doctest::Approx(1000.0).epsilon(1e-5));
        center_x[i] = props.CentreOfMass().X();
    }
    json imported = chudware::doc::doc_import_file(source.string(), "", false, "sldasm");
    CHECK(imported.value("component_names", json::array()) ==
          json::array({"Tetra-1", "Tetra-2"}));
    CHECK(center_x[1] - center_x[0] == doctest::Approx(20.0).epsilon(1e-9));
    fs::remove(source);
}

TEST_CASE("mesh sewing preserves disconnected solids and nested cavities") {
    using chudware::doc::MeshData;
    auto cube = [](MeshData& mesh, double x, double y, double z, double side, bool reverse) {
        const std::uint32_t base = static_cast<std::uint32_t>(mesh.vertex_count());
        for (const auto& p : std::array<std::array<double, 3>, 8>{{
                 {{x,y,z}}, {{x+side,y,z}}, {{x+side,y+side,z}}, {{x,y+side,z}},
                 {{x,y,z+side}}, {{x+side,y,z+side}}, {{x+side,y+side,z+side}}, {{x,y+side,z+side}}
             }})
            mesh.verts.insert(mesh.verts.end(), p.begin(), p.end());
        static constexpr std::uint32_t faces[] = {
            0,2,1, 0,3,2, 4,5,6, 4,6,7, 0,1,5, 0,5,4,
            1,2,6, 1,6,5, 2,3,7, 2,7,6, 3,0,4, 3,4,7
        };
        for (std::size_t i = 0; i < sizeof(faces) / sizeof(faces[0]); i += 3) {
            mesh.tris.push_back(base + faces[i]);
            mesh.tris.push_back(base + faces[i + (reverse ? 2 : 1)]);
            mesh.tris.push_back(base + faces[i + (reverse ? 1 : 2)]);
        }
    };
    SUBCASE("separate closed components") {
        MeshData mesh;
        cube(mesh, 0, 0, 0, 2, false);
        cube(mesh, 5, 0, 0, 2, false);
        const TopoDS_Shape shape = chudware::doc::mesh_to_shape(mesh);
        REQUIRE_FALSE(shape.IsNull());
        const auto bodies = chudware::doc::split_import_bodies(shape);
        REQUIRE(bodies.size() == 2);
        CHECK(vol(shape) == doctest::Approx(16.0).epsilon(1e-8));
        Bnd_Box bounds;
        BRepBndLib::Add(shape, bounds);
        double x0,y0,z0,x1,y1,z1;
        bounds.Get(x0,y0,z0,x1,y1,z1);
        CHECK(x1 - x0 == doctest::Approx(7.0).epsilon(1e-6));
    }
    SUBCASE("inner closed shell remains a cavity") {
        MeshData mesh;
        cube(mesh, 0, 0, 0, 10, false);
        cube(mesh, 3, 3, 3, 4, true);
        const TopoDS_Shape shape = chudware::doc::mesh_to_shape(mesh);
        REQUIRE_FALSE(shape.IsNull());
        CHECK(BRepCheck_Analyzer(shape).IsValid());
        CHECK(chudware::doc::split_import_bodies(shape).size() == 1);
        CHECK(vol(shape) == doctest::Approx(936.0).epsilon(1e-8));
    }
}

// The flat sides of a perforated plate become one face each, with every hole of facets in it. The
// kernel's check of such a face looks for each corner among all its edges, more than twenty
// thousand here, which took over a minute.
TEST_CASE("mesh_to_shape checks a plate with hundreds of faceted holes in seconds") {
    constexpr int kCells = 18, kSides = 64, kQuarter = kSides / 4;
    constexpr double kPitch = 10.0, kR = 3.0, kH = 5.0, kPi = 3.14159265358979323846;
    chudware::doc::MeshData mesh;
    const auto corner = [&](int i, int j, int top) {
        return static_cast<std::uint32_t>(2 * (i * (kCells + 1) + j) + top);
    };
    for (int i = 0; i <= kCells; ++i)
        for (int j = 0; j <= kCells; ++j)
            for (const double z : {0.0, kH})
                mesh.verts.insert(mesh.verts.end(), {i * kPitch, j * kPitch, z});
    const auto add = [&](std::uint32_t a, std::uint32_t b, std::uint32_t c, bool flip) {
        mesh.tris.insert(mesh.tris.end(), {a, flip ? c : b, flip ? b : c});
    };
    for (int i = 0; i < kCells; ++i)
        for (int j = 0; j < kCells; ++j) {
            const std::uint32_t rim = static_cast<std::uint32_t>(mesh.verts.size() / 3);
            for (int k = 0; k < kSides; ++k) {
                const double a = 2.0 * kPi * k / kSides;
                for (const double z : {0.0, kH})
                    mesh.verts.insert(mesh.verts.end(), {(i + 0.5) * kPitch + kR * std::cos(a),
                                                         (j + 0.5) * kPitch + kR * std::sin(a), z});
            }
            const auto at = [&](int k, int top) {
                return rim + static_cast<std::uint32_t>(2 * (k % kSides) + top);
            };
            for (int top = 0; top < 2; ++top) {
                const std::uint32_t corners[4] = {corner(i + 1, j + 1, top), corner(i, j + 1, top),
                                                  corner(i, j, top), corner(i + 1, j, top)};
                for (int k = 0; k < kSides; ++k) {
                    const int q = k / kQuarter;
                    add(corners[q], at(k + 1, top), at(k, top), top == 0);
                    if (k % kQuarter == 0) add(corners[(q + 3) % 4], corners[q], at(k, top), top == 0);
                }
            }
            for (int k = 0; k < kSides; ++k) {
                add(at(k, 0), at(k, 1), at(k + 1, 0), false);
                add(at(k + 1, 0), at(k, 1), at(k + 1, 1), false);
            }
        }
    const auto side = [&](std::uint32_t a, std::uint32_t b) {  // a -> b with the plate on the left
        add(a, b, b + 1, false);
        add(a, b + 1, a + 1, false);
    };
    for (int i = 0; i < kCells; ++i) {
        side(corner(i, 0, 0), corner(i + 1, 0, 0));
        side(corner(kCells, i, 0), corner(kCells, i + 1, 0));
        side(corner(i + 1, kCells, 0), corner(i, kCells, 0));
        side(corner(0, i + 1, 0), corner(0, i, 0));
    }

    const std::clock_t begin = std::clock();
    const TopoDS_Shape shape = chudware::doc::mesh_to_shape(mesh);
    const double volume = geom::exact_volume(shape);
    const double seconds = double(std::clock() - begin) / CLOCKS_PER_SEC;
    int faces = 0;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) ++faces;
    CHECK(faces == 6 + kCells * kCells * kSides);
    const double hole = 0.5 * kSides * std::sin(2.0 * kPi / kSides) * kR * kR;
    CHECK(volume == doctest::Approx(kCells * kCells * (kPitch * kPitch - hole) * kH).epsilon(1e-6));
    MESSAGE("processor seconds: ", seconds);
    CHECK(seconds < 25.0);
}

// The sewing limit only applies to soups that need sewing: a closed tetrahedron over the limit
// still takes the direct solid lane, while the same soup opened is refused rather than sewn.
TEST_CASE("mesh_to_shape refuses to sew an open soup over the sewing limit") {
    using chudware::doc::MeshData;
    using chudware::doc::mesh_to_shape;
    MeshData closed;
    closed.verts = {0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3};
    closed.tris = {0, 2, 1, 0, 1, 3, 0, 3, 2, 1, 2, 3};
    const TopoDS_Shape solid = mesh_to_shape(closed, 1);
    REQUIRE_FALSE(solid.IsNull());
    CHECK(TopExp_Explorer(solid, TopAbs_SOLID).More());
    CHECK(vol(solid) == doctest::Approx(1.0).epsilon(1e-9));

    MeshData open = closed;
    open.tris.resize(open.tris.size() - 3);
    try {
        mesh_to_shape(open, 2);
        FAIL("an open soup over the sewing limit was sewn");
    } catch (const chudware::doc::OpError& e) {
        CHECK(e.code == "mesh_too_large");
        CHECK(e.detail.at("triangles") == 3);
        CHECK(e.detail.at("limit") == 2);
    }
    const TopoDS_Shape shell = mesh_to_shape(open, 3);
    REQUIRE_FALSE(shell.IsNull());
    CHECK_FALSE(TopExp_Explorer(shell, TopAbs_SOLID).More());
}

// A closed, round mesh: no two triangles in one plane.
static chudware::doc::MeshData torus_mesh(std::uint32_t rings, std::uint32_t sides) {
    chudware::doc::MeshData torus;
    for (std::uint32_t i = 0; i < rings; ++i)
        for (std::uint32_t j = 0; j < sides; ++j) {
            const double a = 6.283185307179586 * i / rings, b = 6.283185307179586 * j / sides;
            const double tube = 15 + std::sin(3 * a + 2 * b), r = 40 + tube * std::cos(b);
            torus.verts.insert(torus.verts.end(), {r * std::cos(a), r * std::sin(a), tube * std::sin(b)});
            const std::uint32_t i1 = (i + 1) % rings, j1 = (j + 1) % sides;
            torus.tris.insert(torus.tris.end(), {i * sides + j, i1 * sides + j, i1 * sides + j1,
                                                 i * sides + j, i1 * sides + j1, i * sides + j1});
        }
    return torus;
}

// The kernel's check kept 13 KB for each face of an imported mesh until it was done.
TEST_CASE("a mesh of many curved triangles becomes a solid in little memory") {
    const auto torus = torus_mesh(100, 100);
#ifdef __linux__
    const auto peak_mb = [] {
        std::ifstream status("/proc/self/status");
        for (std::string line; std::getline(status, line);)
            if (line.rfind("VmHWM:", 0) == 0) return std::stod(line.substr(6)) / 1024;
        return 0.0;
    };
    std::ofstream("/proc/self/clear_refs") << 5;  // forget the peak so far
    const double before = peak_mb();
#endif
    const TopoDS_Shape solid = chudware::doc::mesh_to_shape(torus);
#ifdef __linux__
    const double added = peak_mb() - before;
    MESSAGE("MB added: ", added);
    CHECK(added < 150);  // about 300 with the kernel's check over the whole solid
#endif
    CHECK(TopExp_Explorer(solid, TopAbs_SOLID).More());
    int faces = 0;
    for (TopExp_Explorer ex(solid, TopAbs_FACE); ex.More(); ex.Next()) ++faces;
    CHECK(faces > 19'000);
    CHECK(::geom::brep_valid(solid));
    // One face in the middle loses an edge.
    BRep_Builder builder;
    TopoDS_Shell shell;
    builder.MakeShell(shell);
    int i = 0;
    for (TopExp_Explorer ex(solid, TopAbs_FACE); ex.More(); ex.Next()) {
        if (i++ != 12'345) { builder.Add(shell, ex.Current()); continue; }
        TopoDS_Wire wire;
        builder.MakeWire(wire);
        TopExp_Explorer edge(ex.Current(), TopAbs_EDGE);
        for (edge.Next(); edge.More(); edge.Next()) builder.Add(wire, edge.Current());
        TopoDS_Shape face = ex.Current().EmptyCopied();
        builder.Add(face, wire);
        builder.Add(shell, face);
    }
    TopoDS_Solid bad;
    builder.MakeSolid(bad);
    builder.Add(bad, shell);
    REQUIRE_FALSE(BRepCheck_Analyzer(bad).IsValid());
    CHECK_FALSE(::geom::brep_valid(bad));
}

// The body of a large scan can need more memory than the computer has. The import says so before it
// builds anything, and lets through what fits.
TEST_CASE("a mesh whose body does not fit in the free memory is refused before it is built") {
    namespace governor = chudware::governor;
    using chudware::doc::MeshMemory;
    using chudware::doc::OpError;
    static constexpr std::uint64_t kGb = 1ull << 30;
    struct Probe {
        governor::HostMemoryProbe previous;
        explicit Probe(governor::HostMemoryProbe probe)
            : previous(governor::set_host_memory_probe(probe)) {}
        ~Probe() { governor::set_host_memory_probe(previous); }
    };
    const auto refused = [](MeshMemory& memory, std::size_t triangles) {
        try {
            memory.admit(triangles, triangles, triangles * 3 / 2);
            return false;
        } catch (const OpError& e) {
            CHECK(e.code == "mesh_too_large");
            CHECK(e.detail.at("reason") == "memory");
            CHECK(e.detail.at("triangles") == triangles);
            CHECK(e.detail.at("needed_bytes") > e.detail.at("free_bytes"));
            CHECK(std::string(e.what()).find("mesh reference") != std::string::npos);
            return true;
        }
    };
    {
        Probe probe([] { return governor::HostMem{8 * kGb, 2 * kGb}; });
        if (governor::free_bytes() != 2 * kGb) return;  // limited from outside, or switched off
        MeshMemory one;
        CHECK_FALSE(refused(one, 100'000));  // measured: 1.7 GB with the autosave after it
        CHECK(refused(one, 1'000'000));  // the same mesh, counted again
        CHECK_FALSE(refused(one, 100'000));
        one.next_mesh();
        CHECK(refused(one, 100'000));  // two such bodies do not fit
        const char* set = std::getenv("CHUDWARE_GOVERNOR");
        const std::string previous = set ? set : "";
        chudware::test::setOrUnsetEnvironment("CHUDWARE_GOVERNOR", "0");
        MeshMemory unlimited;
        CHECK_FALSE(refused(unlimited, 1'000'000));
        chudware::test::setOrUnsetEnvironment("CHUDWARE_GOVERNOR", set ? previous.c_str() : nullptr);
    }
    Probe probe([] { return governor::HostMem{8 * kGb, kGb / 4}; });
    REQUIRE(governor::free_bytes() == kGb);  // what a small import may always try
    const auto torus = torus_mesh(200, 200);
    const std::uint64_t before = governor::process_rss_bytes();
    const std::clock_t started = std::clock();
    MeshMemory memory;
    CHECK_THROWS_AS(chudware::doc::mesh_to_shape(torus, chudware::doc::kAnyMeshSize, &memory), OpError);
    CHECK(double(std::clock() - started) / CLOCKS_PER_SEC < 5.0);
    CHECK(governor::process_rss_bytes() < before + 200'000'000);
}

// A faceted cylinder wound INSIDE-OUT — exactly the shape a SolidWorks saved-display import
// arrived in (signed volume -374963 mm³ on a 375017 mm³ spacer, so eval_mass was 28% wrong).
// mesh_to_shape must hand back a solid with POSITIVE volume, merge each coplanar facet set
// into ONE planar face (each wall quad's two triangles, each cap's 48-triangle fan — a cap
// left as 48 slivers is how a topology result's clamped end face came back as a 3.6 mm²
// pick), and give the curved wall smooth per-vertex normals while keeping the 90 deg
// wall/cap crease flat.
TEST_CASE("mesh_to_shape re-orients an inverted soup, merges coplanar facets, smooths its wall") {
    using chudware::doc::MeshData;
    using chudware::doc::mesh_to_shape;

    constexpr int kSides = 48;
    constexpr double kR = 10.0, kH = 20.0, kPi = 3.14159265358979323846;
    MeshData mesh;
    // Rim vertices (bottom 0..N-1, top N..2N-1) plus the two cap centres.
    for (int ring = 0; ring < 2; ++ring)
        for (int i = 0; i < kSides; ++i) {
            const double a = 2.0 * kPi * i / kSides;
            mesh.verts.insert(mesh.verts.end(),
                              {kR * std::cos(a), kR * std::sin(a), ring ? kH : 0.0});
        }
    const std::uint32_t c_bot = 2 * kSides, c_top = 2 * kSides + 1;
    mesh.verts.insert(mesh.verts.end(), {0.0, 0.0, 0.0});
    mesh.verts.insert(mesh.verts.end(), {0.0, 0.0, kH});
    // INWARD winding throughout (the outward version of each triangle has b/c swapped).
    for (int i = 0; i < kSides; ++i) {
        const std::uint32_t b0 = i, b1 = (i + 1) % kSides;
        const std::uint32_t t0 = kSides + b0, t1 = kSides + b1;
        mesh.tris.insert(mesh.tris.end(), {b0, t0, b1});
        mesh.tris.insert(mesh.tris.end(), {b1, t0, t1});
        mesh.tris.insert(mesh.tris.end(), {c_bot, b0, b1});
        mesh.tris.insert(mesh.tris.end(), {c_top, t1, t0});
    }

    const TopoDS_Shape shape = mesh_to_shape(mesh);
    REQUIRE(!shape.IsNull());
    CHECK(TopExp_Explorer(shape, TopAbs_SOLID).More());
    CHECK(BRepCheck_Analyzer(shape).IsValid());
    const double expect = 0.5 * kSides * std::sin(2.0 * kPi / kSides) * kR * kR * kH;
    CHECK(vol(shape) == doctest::Approx(expect).epsilon(1e-6));  // POSITIVE: re-oriented

    // Normals, composed with the face orientation the way core/geom/tessellate.cpp does.
    // Wall faces: horizontal, radial to within one facet pitch, CONTINUOUS across the facet
    // boundary (one normal per rim position, shared by both adjacent facets — that C0
    // normal field IS smooth shading) and genuinely averaged rather than flat. Cap faces:
    // the 90 deg crease kept them purely axial, so a box-like edge stays sharp.
    const double pitch = 2.0 * kPi / kSides;
    using PosKey = std::array<long long, 3>;
    std::map<PosKey, gp_Vec> wall_normal;  // welded wall position -> its one shared normal
    int wall_faces = 0, cap_faces = 0, triangles = 0;
    double max_tilt = 0.0;  // biggest angle between a node normal and its own facet normal
    for (TopExp_Explorer fx(shape, TopAbs_FACE); fx.More(); fx.Next()) {
        const TopoDS_Face face = TopoDS::Face(fx.Current());
        TopLoc_Location loc;
        Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        REQUIRE(!tri.IsNull());
        REQUIRE(tri->HasNormals());
        const double sign = (face.Orientation() == TopAbs_REVERSED) ? -1.0 : 1.0;
        bool wall = true;
        for (int ni = 1; ni <= tri->NbNodes(); ++ni)
            wall = wall && std::abs(tri->Normal(ni).Z()) < 1e-6;
        wall ? ++wall_faces : ++cap_faces;
        for (int ti = 1; ti <= tri->NbTriangles(); ++ti) {
            ++triangles;
            int idx[3];
            tri->Triangle(ti).Get(idx[0], idx[1], idx[2]);
            gp_Pnt p[3];
            gp_Vec n[3];
            for (int k = 0; k < 3; ++k) {
                p[k] = tri->Node(idx[k]);
                gp_Dir nv = tri->Normal(idx[k]);
                if (!loc.IsIdentity()) {
                    p[k].Transform(loc.Transformation());
                    nv.Transform(loc.Transformation());
                }
                n[k] = gp_Vec(sign * nv.X(), sign * nv.Y(), sign * nv.Z());
                // Outward: away from the body centre.
                CHECK(n[k].Dot(gp_Vec(gp_Pnt(0.0, 0.0, kH / 2.0), p[k])) > 1e-9);
            }
            // The facet's own flat normal, under the same winding the tessellator emits.
            gp_Vec flat = gp_Vec(p[0], p[1]).Crossed(gp_Vec(p[0], p[2])) * sign;
            flat.Normalize();
            for (int k = 0; k < 3; ++k) max_tilt = std::max(max_tilt, n[k].Angle(flat));
            if (!wall) {
                for (int k = 0; k < 3; ++k)
                    CHECK(std::abs(n[k].Z()) == doctest::Approx(1.0).epsilon(1e-6));
                continue;
            }
            for (int k = 0; k < 3; ++k) {
                const double r = std::hypot(p[k].X(), p[k].Y());
                CHECK(r == doctest::Approx(kR).epsilon(1e-9));
                CHECK(n[k].Dot(gp_Vec(p[k].X() / r, p[k].Y() / r, 0.0)) > std::cos(pitch));
                const PosKey key{std::llround(p[k].X() * 1e6), std::llround(p[k].Y() * 1e6),
                                 std::llround(p[k].Z() * 1e6)};
                const auto seen = wall_normal.emplace(key, n[k]);
                if (!seen.second) CHECK(seen.first->second.Angle(n[k]) < 1e-6);
            }
        }
    }
    CHECK(wall_faces == kSides);  // one planar face per wall quad
    CHECK(cap_faces == 2);        // one planar face per cap fan
    CHECK(triangles == 4 * kSides);  // every source triangle still displayed
    // Both rim rings, each welded position carrying exactly ONE normal.
    CHECK(static_cast<int>(wall_normal.size()) == 2 * kSides);
    CHECK(max_tilt > 0.1 * pitch);

    // The import stays editable: a through bore cut across both merged caps leaves a valid
    // solid with exactly the bore's volume removed, and it survives the embedded-BREP blob a
    // saved .step+ rebuilds the import from.
    const TopoDS_Shape bore =
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0.0, 0.0, -1.0), gp_Dir(0.0, 0.0, 1.0)), 4.0,
                                 kH + 2.0)
            .Shape();
    BRepAlgoAPI_Cut cut(shape, bore);
    REQUIRE(cut.IsDone());
    const TopoDS_Shape bored = cut.Shape();
    CHECK(BRepCheck_Analyzer(bored).IsValid());
    CHECK(vol(bored) == doctest::Approx(expect - kPi * 16.0 * kH).epsilon(1e-6));
    const TopoDS_Shape reopened =
        chudware::doc::brep_b64_to_shape(chudware::doc::shape_to_brep_b64(bored));
    REQUIRE(!reopened.IsNull());
    CHECK(vol(reopened) == doctest::Approx(vol(bored)).epsilon(1e-12));
    TopTools_IndexedMapOfShape bored_faces, reopened_faces;
    TopExp::MapShapes(bored, TopAbs_FACE, bored_faces);
    TopExp::MapShapes(reopened, TopAbs_FACE, reopened_faces);
    CHECK(reopened_faces.Extent() == bored_faces.Extent());

    // An open soup (one triangle missing) keeps the sewing lane: a shell, never a solid.
    MeshData open = mesh;
    open.tris.resize(open.tris.size() - 3);
    const TopoDS_Shape shell = mesh_to_shape(open);
    REQUIRE(!shell.IsNull());
    CHECK_FALSE(TopExp_Explorer(shell, TopAbs_SOLID).More());
}

TEST_CASE("DXF HEADER units scale imported geometry into millimetres") {
    for (const auto [units, expected] : std::vector<std::pair<int, double>>{
             {0, 2.0}, {1, 50.8}, {6, 2000.0}}) {
        const fs::path path = tmp("units_" + std::to_string(units) + ".dxf");
        {
            std::ofstream dxf(path);
            dxf << "0\nSECTION\n2\nHEADER\n9\n$INSUNITS\n70\n" << units
                << "\n0\nENDSEC\n0\nSECTION\n2\nENTITIES\n"
                   "0\nLINE\n10\n3\n20\n0\n11\n5\n21\n0\n"
                   "0\nENDSEC\n0\nEOF\n";
        }
        const auto bodies = chudware::doc::import_bodies(path.string(), "dxf");
        REQUIRE(bodies.size() == 1);
        const auto edges = TopExp_Explorer(bodies.front().second, TopAbs_EDGE);
        REQUIRE(edges.More());
        TopoDS_Vertex a, b;
        TopExp::Vertices(TopoDS::Edge(edges.Current()), a, b);
        CHECK(BRep_Tool::Pnt(a).Distance(BRep_Tool::Pnt(b)) ==
              doctest::Approx(expected).epsilon(1e-6));
        fs::remove(path);
    }
}

TEST_CASE("mesh exports refuse only wholly empty triangle sets") {
    const TopoDS_Shape wire =
        BRepBuilderAPI_MakeEdge(gp_Pnt(0, 0, 0), gp_Pnt(10, 0, 0)).Shape();
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10, 10, 10).Shape();
    for (const std::string& fmt : {"obj", "ply", "gltf", "glb"}) {
        const fs::path path = tmp("wire_export." + fmt);
        fs::remove(path);
        try {
            chudware::doc::export_bodies({wire}, path.string(), fmt);
            FAIL("zero-triangle export succeeded");
        } catch (const chudware::doc::OpError& e) {
            CHECK(e.code == "export_failed");
            CHECK_FALSE(fs::exists(path));
        }
        chudware::doc::export_bodies({box, wire}, path.string(), fmt);
        const auto mesh = chudware::doc::read_mesh(path.string(), fmt);
        CHECK(mesh.triangle_count() > 0);
        fs::remove(path);
        if (fmt == "gltf") {
            fs::path bin = path;
            fs::remove(bin.replace_extension(".bin"));
        }
    }
}

TEST_CASE("STL reads weld coincident nodes and drop degenerate facets") {
    // Binary: a box exports as 12 facets over 8 corners.
    const fs::path binary = tmp("weld_box.stl");
    chudware::doc::export_bodies({BRepPrimAPI_MakeBox(10, 20, 30).Shape()}, binary.string(), "stl");
    const auto box = chudware::doc::read_mesh(binary.string(), "stl");
    CHECK(box.triangle_count() == 12);
    CHECK(box.vertex_count() == 8);
    fs::remove(binary);

    // ASCII: -0 welds with 0, and a facet with a repeated corner is dropped.
    const fs::path ascii = tmp("weld_ascii.stl");
    {
        std::ofstream os(ascii);
        os << "solid t\n"
              "facet normal 0 0 1\nouter loop\nvertex 0 0 0\nvertex 1 0 0\nvertex 0 1 0\nendloop\nendfacet\n"
              "facet normal 0 0 1\nouter loop\nvertex 1 0 -0\nvertex 1 1 0\nvertex 0 1 0\nendloop\nendfacet\n"
              "facet normal 0 0 1\nouter loop\nvertex 0 0 0\nvertex 0 0 0\nvertex 1 1 0\nendloop\nendfacet\n"
              "endsolid t\n";
    }
    const auto sheet = chudware::doc::read_mesh(ascii.string(), "stl");
    CHECK(sheet.triangle_count() == 2);
    CHECK(sheet.vertex_count() == 4);
    for (std::uint32_t index : sheet.tris) CHECK(index < sheet.vertex_count());
    fs::remove(ascii);

    // Binary whose header starts with "solid", as several exporters write it.
    const fs::path solid_header = tmp("weld_solid_header.stl");
    {
        std::string bytes(80, ' ');
        bytes.replace(0, 11, "solid fixed");
        const std::uint32_t count = 1;
        bytes.append(reinterpret_cast<const char*>(&count), 4);
        const float facet[12] = {0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0};
        bytes.append(reinterpret_cast<const char*>(facet), sizeof facet);
        bytes.append(2, '\0');
        std::ofstream(solid_header, std::ios::binary) << bytes;
    }
    const auto one = chudware::doc::read_mesh(solid_header.string(), "stl");
    REQUIRE(one.triangle_count() == 1);
    CHECK(one.vertex_count() == 3);
    CHECK(*std::max_element(one.verts.begin(), one.verts.end()) == doctest::Approx(3.0));
    fs::remove(solid_header);
}

TEST_CASE("glTF export and import release their XCAF documents") {
    // An XCAF document left registered with the application is kept until exit,
    // shapes and triangulations included.
    const Handle(XCAFApp_Application) app = XCAFApp_Application::GetApplication();
    const int before = app->NbDocuments();
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10.0, 20.0, 30.0).Shape();
    for (const std::string& fmt : {"gltf", "glb"}) {
        const fs::path path = tmp("released_doc." + fmt);
        for (int round = 0; round < 3; ++round) {
            chudware::doc::export_bodies({box}, path.string(), fmt);
            CHECK(chudware::doc::read_mesh(path.string(), fmt).triangle_count() > 0);
        }
        fs::remove(path);
        if (fmt == "gltf") {
            fs::path bin = path;
            fs::remove(bin.replace_extension(".bin"));
        }
    }
    CHECK(app->NbDocuments() == before);
}

TEST_CASE("glTF reader converts metres to mm and writer converts mm to metres") {
    const fs::path external = tmp("external_meters.gltf");
    {
        std::ofstream os(external);
        os << R"GLTF({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],
            "nodes":[{"mesh":0}],"meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":1}]}],
            "buffers":[{"byteLength":42,"uri":"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAzczMPQAAAAAAAAAAAAAAAM3MzD0AAAAAAAABAAIA"}],
            "bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36,"target":34962},
                           {"buffer":0,"byteOffset":36,"byteLength":6,"target":34963}],
            "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3",
                          "min":[0,0,0],"max":[0.1,0.1,0]},
                         {"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"}]})GLTF";
    }
    const auto external_mesh = chudware::doc::read_mesh(external.string(), "gltf");
    REQUIRE(external_mesh.triangle_count() == 1);
    CHECK(*std::max_element(external_mesh.verts.begin(), external_mesh.verts.end()) ==
          doctest::Approx(100.0).epsilon(1e-5));
    fs::remove(external);

    const TopoDS_Shape box = BRepPrimAPI_MakeBox(100.0, 40.0, 20.0).Shape();
    for (const std::string& fmt : {"gltf", "glb"}) {
        const fs::path path = tmp("meters_export." + fmt);
        chudware::doc::export_bodies({box}, path.string(), fmt);
        const auto mesh = chudware::doc::read_mesh(path.string(), fmt);
        REQUIRE(mesh.triangle_count() > 0);
        CHECK(*std::max_element(mesh.verts.begin(), mesh.verts.end()) ==
              doctest::Approx(100.0).epsilon(1e-5));
        fs::remove(path);
        if (fmt == "gltf") {
            fs::path bin = path;
            fs::remove(bin.replace_extension(".bin"));
        }
}
}

TEST_CASE("a 3MF that expands past its limits is refused before it is read") {
    const fs::path path = tmp("limits.3mf");
    const auto write = [&](const std::vector<std::pair<std::string, std::string>>& entries) {
        fs::remove(path);
        mz_zip_archive zip{};
        REQUIRE(mz_zip_writer_init_file(&zip, path.string().c_str(), 0));
        for (const auto& [name, data] : entries)
            REQUIRE(mz_zip_writer_add_mem(&zip, name.c_str(), data.data(), data.size(), MZ_BEST_COMPRESSION));
        REQUIRE(mz_zip_writer_finalize_archive(&zip));
        REQUIRE(mz_zip_writer_end(&zip));
    };
    const auto refused = [&] {
        try {
            chudware::doc::read_mesh_raw(path.string(), "3mf");
        } catch (const std::exception& e) {
            return std::string(e.what());
        }
        return std::string();
    };
    const std::string blanks(4 << 20, ' ');
    write({{"3D/3dmodel.model", blanks}});
    CHECK(refused().find("compression ratio limit") != std::string::npos);

    write(std::vector<std::pair<std::string, std::string>>(4097, {"a", ""}));
    CHECK(refused().find("entry count limit") != std::string::npos);

    // The same bomb stating a small size, in both of its headers.
    write({{"3D/3dmodel.model", blanks}});
    std::string raw(static_cast<std::size_t>(fs::file_size(path)), '\0');
    std::ifstream(path, std::ios::binary).read(raw.data(), static_cast<std::streamsize>(raw.size()));
    for (const auto& [signature, offset] :
         {std::pair<std::string, std::size_t>{"PK\x03\x04", 22}, {"PK\x01\x02", 24}}) {
        const std::size_t at = raw.find(signature);
        REQUIRE(at != std::string::npos);
        raw.replace(at + offset, 4, std::string("\x00\x10\x00\x00", 4));
    }
    std::ofstream(path, std::ios::binary).write(raw.data(), static_cast<std::streamsize>(raw.size()));
    CHECK(refused().find("damaged entry") != std::string::npos);

    std::ofstream(path, std::ios::binary) << "not a zip";
    CHECK(refused().find("not a valid 3MF") != std::string::npos);
    fs::remove(path);
}

#ifdef CHUDWARE_WITH_LIB3MF
TEST_CASE("3MF model units scale the raw mesh to document millimetres") {
    const fs::path path = tmp("inch_model.3mf");
    const std::string model =
        R"XML(<?xml version="1.0" encoding="UTF-8"?>
<model unit="inch" xml:lang="en-US"
 xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02">
 <resources><object id="1" type="model" name="Inch tetra"><mesh>
  <vertices><vertex x="0" y="0" z="0"/><vertex x="2" y="0" z="0"/>
    <vertex x="0" y="2" z="0"/><vertex x="0" y="0" z="2"/></vertices>
  <triangles><triangle v1="0" v2="2" v3="1"/><triangle v1="0" v2="1" v3="3"/>
    <triangle v1="0" v2="3" v3="2"/><triangle v1="1" v2="2" v3="3"/></triangles>
 </mesh></object></resources><build><item objectid="1"/></build>
</model>)XML";
    const std::string types =
        R"XML(<?xml version="1.0" encoding="UTF-8"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
 <Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>
 <Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/>
</Types>)XML";
    const std::string rels =
        R"XML(<?xml version="1.0" encoding="UTF-8"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
 <Relationship Target="/3D/3dmodel.model" Id="rel0"
  Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/>
</Relationships>)XML";
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, path.string().c_str(), 0));
    for (const auto& [name, data] :
         std::vector<std::pair<std::string, std::string>>{
             {"[Content_Types].xml", types},
             {"_rels/.rels", rels},
             {"3D/3dmodel.model", model}}) {
        REQUIRE(mz_zip_writer_add_mem(
            &zip, name.c_str(), data.data(), data.size(), MZ_DEFAULT_COMPRESSION));
    }
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    REQUIRE(mz_zip_writer_end(&zip));
    const auto meshes = chudware::doc::read_mesh_raw(path.string(), "3mf");
    REQUIRE(meshes.size() == 1);
    CHECK(meshes[0].second.triangle_count() == 4);
    CHECK(*std::max_element(meshes[0].second.verts.begin(),
                            meshes[0].second.verts.end()) ==
          doctest::Approx(50.8).epsilon(1e-6));
    fs::remove(path);
}
#endif

#ifdef CHUDWARE_WITH_OPENNURBS
// .3dm goes through the lazily loaded openNURBS plugin (libchudware_3dm beside this binary).
TEST_CASE("3DM export round-trips named float32 meshes through the openNURBS plugin") {
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10.0, 20.0, 30.0).Shape();
    const TopoDS_Shape cyl = BRepPrimAPI_MakeCylinder(
        gp_Ax2(gp_Pnt(40, 0, 0), gp_Dir(0, 0, 1)), 4.0, 12.0).Shape();
    const fs::path path = tmp("plugin_roundtrip.3dm");
    fs::remove(path);
    chudware::doc::export_bodies({box, cyl}, path.string(), "3dm");
    REQUIRE(fs::exists(path));

    const auto raw = chudware::doc::read_mesh_raw(path.string(), "3dm");
    REQUIRE(raw.size() == 2);
    CHECK(raw[0].first == "Body1");
    CHECK(raw[1].first == "Body2");
    for (const auto& [name, mesh] : raw) {
        CHECK(mesh.triangle_count() > 0);
        // Every coordinate was stored as float32 and widened back exactly.
        for (double v : mesh.verts) CHECK(static_cast<double>(static_cast<float>(v)) == v);
        for (uint32_t i : mesh.tris) CHECK(i < mesh.vertex_count());
    }
    CHECK(*std::max_element(raw[0].second.verts.begin(), raw[0].second.verts.end()) ==
          doctest::Approx(30.0).epsilon(1e-6));

    const auto bodies = chudware::doc::import_bodies(path.string(), "3dm");
    REQUIRE(bodies.size() == 2);
    CHECK(bodies[0].first == "Body1");
    CHECK(vol(bodies[0].second) == doctest::Approx(6000.0).epsilon(1e-6));
    fs::remove(path);

    const fs::path junk = tmp("not_rhino.3dm");
    { std::ofstream(junk, std::ios::binary) << "not a rhino file"; }
    try {
        chudware::doc::read_mesh_raw(junk.string(), "3dm");
        FAIL("junk .3dm read succeeded");
    } catch (const chudware::doc::OpError& e) {
        CHECK(e.code == "import_failed");
        CHECK(std::string(e.what()).find("could not read Rhino file") != std::string::npos);
    }
    fs::remove(junk);
}
#endif

TEST_CASE("native input boundary: PLY rejects malformed properties before mesh consumers") {
    using namespace chudware::doc;
    const fs::path path = tmp("ply_boundary.ply");
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove(path); }
    } cleanup{path};
    auto fixture = [](const std::string& encoding, const std::string& vertex_props,
                      const std::string& face_props, const std::string& body,
                      const std::string& vertices = "3", const std::string& faces = "1") {
        return "ply\nformat " + encoding + " 1.0\nelement vertex " + vertices + "\n" +
               vertex_props + "element face " + faces + "\n" + face_props + "end_header\n" + body;
    };
    const std::string xyz = "property float x\nproperty float y\nproperty float z\n";
    const std::string face = "property list uchar int vertex_indices\n";
    auto reject = [&](const std::string& bytes) {
        std::ofstream(path, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        try {
            (void)read_mesh(path.string(), "ply");
            FAIL("unsafe PLY reached the raw mesh consumer");
        } catch (const OpError& error) {
            CHECK(error.code == "import_failed");
            CHECK(std::string(error.what()).find("PLY:") != std::string::npos);
        }
        CHECK_THROWS_AS(import_bodies(path.string(), "ply"), OpError);
    };
    for (const std::string& face_row : {
             std::string("3 0 1 3"), std::string("3 0 1 -1"), std::string("-1"),
             std::string("3 0 1"), std::string("3 0 1 0.5"), std::string("999999999"),
             std::string("3 0 1 nan")})
        reject(fixture("ascii", xyz, face, "0 0 0\n1 0 0\n0 1 0\n" + face_row + "\n"));
    reject(fixture("ascii", xyz, face, "0 0 0\n1 0 0\n0 1 inf\n3 0 1 2\n"));
    reject(fixture("ascii", xyz, face, "", "-1"));
    reject(fixture("ascii", xyz, face, "", "10000001"));
    reject(fixture("ascii", "property mystery x\nproperty float y\nproperty float z\n",
                   face, "0 0 0\n1 0 0\n0 1 0\n3 0 1 2\n"));
    reject(fixture("ascii", xyz, "property list float int vertex_indices\n",
                   "0 0 0\n1 0 0\n0 1 0\n3 0 1 2\n"));
    reject(fixture("ascii", xyz, "property list uchar float vertex_indices\n",
                   "0 0 0\n1 0 0\n0 1 0\n3 0 1 2\n"));

    auto le = [](uint64_t value, std::size_t width) {
        std::string bytes;
        for (std::size_t i = 0; i < width; ++i)
            bytes.push_back(static_cast<char>((value >> (8 * i)) & 255));
        return bytes;
    };
    auto real = [&](float value) {
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return le(bits, 4);
    };
    std::string binary_vertices;
    for (float value : {0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f})
        binary_vertices += real(value);
    // Every supported scalar width must reject a short terminal field, not merely EOF.
    for (const auto& [type, width] : std::vector<std::pair<std::string, std::size_t>>{
             {"uchar", 1}, {"short", 2}, {"float", 4}, {"double", 8}}) {
        for (std::size_t remaining = 0; remaining < width; ++remaining) {
            const std::string props = "property uchar x\nproperty uchar y\nproperty " + type + " z\n";
            reject(fixture("binary_little_endian", props, face,
                           std::string(2 + remaining, '\0'), "1", "0"));
        }
    }
    reject(fixture("binary_little_endian", xyz, face, std::string(1, '\0'), "1", "0"));
    for (uint32_t index : {3u, UINT32_MAX})
        reject(fixture("binary_little_endian", xyz, face,
                       binary_vertices + le(3, 1) + le(0, 4) + le(1, 4) + le(index, 4)));
    for (const std::string& count_type : {std::string("uchar"), std::string("int")}) {
        const std::size_t width = count_type == "uchar" ? 1 : 4;
        const std::string props = "property list " + count_type + " int vertex_indices\n";
        reject(fixture("binary_little_endian", xyz, props, binary_vertices + le(3, width) + le(0, 4)));
        if (width == 4) {
            reject(fixture("binary_little_endian", xyz, props, binary_vertices + le(UINT32_MAX, 4)));
            reject(fixture("binary_little_endian", xyz, props, binary_vertices + le(1000001, 4)));
        }
        for (std::size_t remaining = 0; remaining < width; ++remaining)
            reject(fixture("binary_little_endian", xyz, props,
                           binary_vertices + std::string(remaining, '\0')));
    }
    // Skipped list properties need the same complete byte admission as vertex_indices.
    reject(fixture("binary_little_endian", xyz,
                   face + "property list uchar double ignored\n",
                   binary_vertices + le(3, 1) + le(0, 4) + le(1, 4) + le(2, 4) + le(1, 1) + le(0, 7)));
    MeshData unsafe;
    unsafe.verts = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    unsafe.tris = {0, 1, 3};
    CHECK_THROWS_AS(mesh_to_shape(unsafe), OpError);
    unsafe.tris = {0, 1, 2};
    unsafe.verts[0] = std::numeric_limits<double>::infinity();
    CHECK_THROWS_AS(mesh_to_shape(unsafe), OpError);
    std::string nonfinite = binary_vertices;
    nonfinite.replace(0, 4, real(std::numeric_limits<float>::infinity()));
    reject(fixture("binary_little_endian", xyz, face,
                   nonfinite + le(3, 1) + le(0, 4) + le(1, 4) + le(2, 4)));
    unsafe.verts = {0, 0, 0};
    unsafe.tris = {0, 0};  // incomplete triangles must fail even before triangle_count().
    CHECK_THROWS_AS(mesh_to_shape(unsafe), OpError);
}

TEST_CASE("native input boundary: valid PLY property layouts import and round-trip") {
    using namespace chudware::doc;
    const fs::path path = tmp("ply_valid_boundary.ply"), roundtrip = tmp("ply_boundary_roundtrip.ply");
    struct Cleanup {
        fs::path a, b;
        ~Cleanup() { fs::remove(a); fs::remove(b); }
    } cleanup{path, roundtrip};
    const std::string props = "property float x\nproperty float y\nproperty float z\n"
                              "property uchar colour\nproperty list uchar float extra\n";
    const std::string face_props = "property uchar material\nproperty list uchar float extra\n"
                                   "property list uchar int vertex_indices\nproperty uchar group\n";
    const std::array<std::array<float, 3>, 4> vertices{{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    const std::array<std::array<uint32_t, 3>, 4> faces{{{0, 2, 1}, {0, 1, 3}, {0, 3, 2}, {1, 2, 3}}};
    for (bool binary : {false, true}) {
        std::ofstream out(path, std::ios::binary);
        out << "ply\nformat " << (binary ? "binary_little_endian" : "ascii")
            << " 1.0\nelement vertex 4\n" << props << "element face 4\n" << face_props << "end_header\n";
        auto le = [&](uint32_t value, std::size_t width) {
            for (std::size_t i = 0; i < width; ++i) out.put(static_cast<char>((value >> (8 * i)) & 255));
        };
        auto real = [&](float value) {
            uint32_t bits;
            std::memcpy(&bits, &value, sizeof(bits));
            le(bits, 4);
        };
        for (const auto& vertex : vertices) {
            if (binary) {
                for (float value : vertex) real(value);
                le(127, 1); le(1, 1); real(9);
            } else out << vertex[0] << ' ' << vertex[1] << ' ' << vertex[2] << " 127 1 9\n";
        }
        for (const auto& indices : faces) {
            if (binary) {
                le(5, 1); le(1, 1); real(9); le(3, 1);
                for (uint32_t index : indices) le(index, 4);
                le(7, 1);
            } else out << "5 1 9 3 " << indices[0] << ' ' << indices[1] << ' ' << indices[2] << " 7\n";
        }
        out.close();
        const auto mesh = read_mesh(path.string(), "ply");
        CHECK(mesh.vertex_count() == 4);
        CHECK(mesh.triangle_count() == 4);
        const auto bodies = import_bodies(path.string(), "ply");
        REQUIRE(bodies.size() == 1);
        CHECK(BRepCheck_Analyzer(bodies[0].second).IsValid());
        CHECK(vol(bodies[0].second) == doctest::Approx(1.0 / 6.0));
        export_bodies({bodies[0].second}, roundtrip.string(), "ply");
        const auto reread = import_bodies(roundtrip.string(), "ply");
        REQUIRE(reread.size() == 1);
        CHECK(vol(reread[0].second) == doctest::Approx(1.0 / 6.0));
    }
}

TEST_CASE("native input boundary: DXF arrays admit 4x4 and reject cumulative expansion") {
    using namespace chudware::doc;
    const fs::path path = tmp("dxf_array_boundary.dxf");
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove(path); }
    } cleanup{path};
    auto write = [&](const std::string& cols, const std::string& rows, int nested, int roots) {
        std::ofstream out(path);
        out << "0\nSECTION\n2\nBLOCKS\n0\nBLOCK\n2\nB0\n10\n0\n20\n0\n30\n0\n"
               "0\nLINE\n10\n0\n20\n0\n30\n0\n11\n1\n21\n0\n31\n0\n0\nENDBLK\n";
        for (int i = 1; i <= nested; ++i)
            out << "0\nBLOCK\n2\nB" << i << "\n10\n0\n20\n0\n30\n0\n0\nINSERT\n2\nB"
                << i - 1 << "\n70\n" << cols << "\n71\n" << rows << "\n0\nENDBLK\n";
        out << "0\nENDSEC\n0\nSECTION\n2\nENTITIES\n";
        for (int i = 0; i < roots; ++i)
            out << "0\nINSERT\n2\nB" << nested << "\n70\n" << cols << "\n71\n" << rows
                << "\n44\n2\n45\n2\n";
        out << "0\nENDSEC\n0\nEOF\n";
    };
    write("4", "4", 0, 1);
    const auto bodies = import_bodies(path.string(), "dxf");
    REQUIRE(bodies.size() == 1);
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(bodies[0].second, TopAbs_EDGE, edges);
    CHECK(edges.Extent() == 16);
    double x0, y0, z0, x1, y1, z1;
    bounds(bodies[0].second).Get(x0, y0, z0, x1, y1, z1);
    CHECK(x0 == doctest::Approx(0).epsilon(1e-6));
    CHECK(x1 == doctest::Approx(7).epsilon(1e-6));
    CHECK(y1 == doctest::Approx(6).epsilon(1e-6));
    for (const auto& dimensions : std::vector<std::pair<std::string, std::string>>{
             {"32767", "32767"}, {"9223372036854775807", "2"},
             {"184467440737095516160", "2"}, {"-1", "4"}, {"4garbage", "4"}}) {
        write(dimensions.first, dimensions.second, 0, 1);
        CHECK_THROWS_AS(import_bodies(path.string(), "dxf"), OpError);
    }
    write("16", "16", 2, 1);
    CHECK_THROWS_AS(import_bodies(path.string(), "dxf"), OpError);
    write("200", "200", 0, 3);
    CHECK_THROWS_AS(import_bodies(path.string(), "dxf"), OpError);
}
