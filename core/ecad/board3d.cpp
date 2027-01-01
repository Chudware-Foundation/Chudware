// Native board -> 3D — see board3d.h.

#include "ecad/board3d.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <regex>
#include <string>
#include <utility>
#include <vector>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <GProp_GProps.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <Interface_Static.hxx>
#include <Message_Messenger.hxx>
#include <Quantity_Color.hxx>
#include <STEPCAFControl_Controller.hxx>
#include <STEPCAFControl_Writer.hxx>
#include <ShapeAnalysis_FreeBounds.hxx>
#include <ShapeProcess.hxx>
#include <TColStd_SequenceOfReal.hxx>
#include <TDF_Label.hxx>
#include <TDataStd_Name.hxx>
#include <TDocStd_Document.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_DataMapOfShapeInteger.hxx>
#include <TopTools_HSequenceOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Wire.hxx>
#include <XCAFApp_Application.hxx>
#include <XCAFDoc_ColorTool.hxx>
#include <XCAFDoc_DocumentTool.hxx>
#include <XCAFDoc_ShapeTool.hxx>
#include <XSControl_TransferWriter.hxx>
#include <XSControl_WorkSession.hxx>
#include <gp.hxx>
#include <gp_Ax1.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include "ecad/ops.h"
#include "ecad/schema.h"
#include "util/exchange_init.h"

namespace chudware::ecad {

using nlohmann::json;

namespace {

constexpr double kPi = 3.14159265358979323846;

double num(const json& v, double fallback = 0.0) {
    return v.is_number() ? v.get<double>() : fallback;
}

std::pair<double, double> xy(const json& v) {
    return (v.is_array() && v.size() >= 2) ? std::pair<double, double>{num(v[0]), num(v[1])}
                                           : std::pair<double, double>{0.0, 0.0};
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// --------------------------------------------------------------------------- outline

std::vector<TopoDS_Edge> outline_edges(const json& board) {
    std::vector<TopoDS_Edge> edges;
    const json outline = board.value("outline", json::object());
    for (const auto& shp : outline.value("shapes", json::array())) {
        const std::string type = shp.value("type", std::string());
        try {
            if (type == "line") {
                const auto a = xy(shp.value("p1", json())), b = xy(shp.value("p2", json()));
                if (std::hypot(b.first - a.first, b.second - a.second) < 1e-6) continue;
                edges.push_back(BRepBuilderAPI_MakeEdge(gp_Pnt(a.first, a.second, 0),
                                                        gp_Pnt(b.first, b.second, 0)));
            } else if (type == "rect") {
                const auto a = xy(shp.value("p1", json())), b = xy(shp.value("p2", json()));
                const gp_Pnt c[4] = {gp_Pnt(a.first, a.second, 0), gp_Pnt(b.first, a.second, 0),
                                     gp_Pnt(b.first, b.second, 0), gp_Pnt(a.first, b.second, 0)};
                for (int i = 0; i < 4; ++i)
                    edges.push_back(BRepBuilderAPI_MakeEdge(c[i], c[(i + 1) % 4]));
            } else if (type == "arc" || type == "circle") {
                const auto c = xy(shp.value("center", json()));
                const double r = num(shp.value("radius", json(0.0)));
                if (r <= 1e-6) continue;
                const gp_Circ circ(gp_Ax2(gp_Pnt(c.first, c.second, 0), gp::DZ()), r);
                if (type == "circle") {
                    edges.push_back(BRepBuilderAPI_MakeEdge(circ));
                } else {
                    // DRC walks an arc from a0 to a1; the same set of points either way round.
                    double a0 = num(shp.value("a0", json(0.0))) * kPi / 180.0;
                    double a1 = num(shp.value("a1", json(0.0))) * kPi / 180.0;
                    if (a1 < a0) std::swap(a0, a1);
                    if (a1 - a0 < 1e-9) continue;
                    edges.push_back(BRepBuilderAPI_MakeEdge(circ, a0, a1));
                }
            }
        } catch (const Standard_Failure&) {
            // a degenerate shape: skip it, the wire builder reports any gap it leaves
        }
    }
    return edges;
}

double face_area(const TopoDS_Shape& face) {
    GProp_GProps props;
    BRepGProp::SurfaceProperties(face, props);
    return std::abs(props.Mass());
}

TopoDS_Shape extrude(const TopoDS_Shape& face, double z0, double height) {
    gp_Trsf lift;
    lift.SetTranslation(gp_Vec(0, 0, z0));
    const TopoDS_Shape placed = BRepBuilderAPI_Transform(face, lift, true).Shape();
    return BRepPrimAPI_MakePrism(placed, gp_Vec(0, 0, height)).Shape();
}

// The board slab: the largest closed outline loop, less every loop inside it.
TopoDS_Shape board_slab(const json& board, double thickness, json& warnings) {
    const std::vector<TopoDS_Edge> edges = outline_edges(board);
    if (edges.empty()) return {};
    Handle(TopTools_HSequenceOfShape) in = new TopTools_HSequenceOfShape();
    for (const auto& e : edges) in->Append(e);
    Handle(TopTools_HSequenceOfShape) wires;
    ShapeAnalysis_FreeBounds::ConnectEdgesToWires(in, 0.01, Standard_False, wires);
    std::vector<std::pair<double, TopoDS_Shape>> faces;
    int open = 0;
    for (int i = 1; i <= wires->Length(); ++i) {
        const TopoDS_Wire wire = TopoDS::Wire(wires->Value(i));
        if (!wire.Closed()) {
            ++open;
            continue;
        }
        BRepBuilderAPI_MakeFace mf(wire, Standard_True);
        if (!mf.IsDone()) {
            ++open;
            continue;
        }
        faces.push_back({face_area(mf.Face()), mf.Face()});
    }
    if (open)
        warnings.push_back(std::to_string(open) +
                           " Edge.Cuts outline piece(s) do not close and were left out");
    if (faces.empty()) return {};
    std::sort(faces.begin(), faces.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    TopoDS_Shape slab = extrude(faces.front().second, 0.0, thickness);
    if (faces.size() > 1) {
        TopTools_ListOfShape args, tools;
        args.Append(slab);
        for (std::size_t i = 1; i < faces.size(); ++i)
            tools.Append(extrude(faces[i].second, -1.0, thickness + 2.0));
        BRepAlgoAPI_Cut cut;
        cut.SetArguments(args);
        cut.SetTools(tools);
        cut.Build();
        if (cut.IsDone()) slab = cut.Shape();
        else warnings.push_back("board cutouts could not be cut; the slab is uncut");
    }
    return slab;
}

TopoDS_Shape fallback_slab(const json& board, double thickness, json& warnings) {
    double x0 = std::numeric_limits<double>::infinity(), y0 = x0, x1 = -x0, y1 = -x0;
    for (const auto& fp : board.value("footprints", json::array()))
        for (const auto& pad : fp.value("pads", json::array())) {
            const auto [x, y] = schema::pad_world(fp, pad);
            x0 = std::min(x0, x);
            y0 = std::min(y0, y);
            x1 = std::max(x1, x);
            y1 = std::max(y1, y);
        }
    if (!(x1 >= x0)) return {};
    warnings.push_back("the board has no closed Edge.Cuts outline; the slab is the parts' extent "
                       "plus 2 mm. Draw the outline (ecad_make_board / pcb_set_outline) for the "
                       "real shape");
    return BRepPrimAPI_MakeBox(gp_Pnt(x0 - 2.0, y0 - 2.0, 0.0), x1 - x0 + 4.0, y1 - y0 + 4.0,
                               thickness)
        .Shape();
}

// --------------------------------------------------------------------------- holes

TopoDS_Shape drill_tool(double x, double y, double diameter, double thickness) {
    return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x, y, -1.0), gp::DZ()), diameter / 2.0,
                                    thickness + 2.0)
        .Shape();
}

// --------------------------------------------------------------------------- components

struct LocalBox {
    double x0 = std::numeric_limits<double>::infinity();
    double y0 = std::numeric_limits<double>::infinity();
    double x1 = -std::numeric_limits<double>::infinity();
    double y1 = -std::numeric_limits<double>::infinity();
    void add(double x, double y) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    }
    bool valid() const { return x1 > x0 && y1 > y0; }
};

LocalBox graphics_box(const json& fp, const std::string& suffix) {
    LocalBox box;
    for (const auto& g : fp.value("graphics", json::array())) {
        const std::string layer = g.value("layer", std::string());
        if (layer.size() < suffix.size() ||
            layer.compare(layer.size() - suffix.size(), suffix.size(), suffix) != 0)
            continue;
        const std::string type = g.value("type", std::string());
        if (type == "text") continue;
        for (const char* key : {"p1", "p2", "mid"})
            if (g.contains(key) && g[key].is_array()) {
                const auto [x, y] = xy(g[key]);
                box.add(x, y);
            }
        for (const char* key : {"pts", "points"})
            if (g.contains(key) && g[key].is_array() && type != "circle" && type != "arc")
                for (const auto& p : g[key]) {
                    const auto [x, y] = xy(p);
                    box.add(x, y);
                }
        if (g.contains("center") && g.contains("radius")) {
            const auto [cx, cy] = xy(g["center"]);
            const double r = num(g["radius"]);
            box.add(cx - r, cy - r);
            box.add(cx + r, cy + r);
        }
    }
    return box;
}

LocalBox pads_box(const json& fp) {
    LocalBox box;
    for (const auto& pad : fp.value("pads", json::array())) {
        const auto [px, py] = xy(pad.value("pos", json()));
        const json size = pad.value("size", json::array());
        const double w = size.is_array() && !size.empty() ? num(size[0]) : 0.5;
        const double h = size.is_array() && size.size() > 1 ? num(size[1]) : w;
        const double a = num(pad.value("angle", json(0.0))) * kPi / 180.0;
        const double hx = std::abs(std::cos(a)) * w / 2 + std::abs(std::sin(a)) * h / 2;
        const double hy = std::abs(std::sin(a)) * w / 2 + std::abs(std::cos(a)) * h / 2;
        box.add(px - hx, py - hy);
        box.add(px + hx, py + hy);
    }
    return box;
}

bool has(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

// Body height (mm) above the board, from the footprint name; 0 = no body.
double component_height(const json& fp) {
    const std::string id = lower(fp.value("fpid", std::string()));
    const std::string name = id.substr(id.find(':') == std::string::npos ? 0 : id.find(':') + 1);
    for (const char* none : {"mountinghole", "fiducial", "testpoint", "test_point", "nettie",
                             "logo", "solderjumper", "jumper_"})
        if (has(name, none)) return 0.0;
    std::smatch m;
    // Electrolytic cans name "<diameter>x<height>"; many packages carry an explicit "H<mm>".
    static const std::regex elec(R"(elec_[0-9.]+x([0-9.]+))");
    static const std::regex explicit_h(R"((?:^|[_-])h([0-9]+(?:\.[0-9]+)?)(?:mm)?(?:$|[_-]))");
    if (std::regex_search(name, m, elec)) return std::stod(m[1].str());
    if (std::regex_search(name, m, explicit_h)) return std::stod(m[1].str());
    struct Family { const char* key; double height; };
    static const Family families[] = {
        {"esp32", 3.2},  {"wroom", 3.2},    {"wrover", 3.2},   {"rf_module", 3.0},
        {"usb_c", 3.3},  {"usb_micro", 2.6}, {"usb", 3.5},     {"pinheader", 8.5},
        {"pinsocket", 8.5}, {"terminalblock", 10.0}, {"jst", 6.0}, {"molex", 6.0},
        {"barrel", 11.0}, {"battery", 5.0}, {"sw_push", 3.5},  {"sw_", 3.5},
        {"button", 3.5}, {"buzzer", 7.5},   {"to-220", 9.0},   {"to-92", 4.5},
        {"to-252", 2.4}, {"to-263", 4.5},   {"sot-223", 1.8},  {"sot-89", 1.6},
        {"sot-23", 1.1}, {"sc-70", 1.0},    {"sot-363", 1.0},  {"sod-123", 1.15},
        {"sod-323", 0.9}, {"sod-523", 0.7}, {"d_sma", 2.3},    {"d_smb", 2.3},
        {"d_smc", 2.6},  {"soic", 1.75},    {"so-", 1.75},     {"tssop", 1.2},
        {"msop", 1.1},   {"ssop", 1.75},    {"vssop", 1.0},    {"qfn", 0.9},
        {"dfn", 0.9},    {"son", 0.9},      {"lga", 1.0},      {"lqfp", 1.6},
        {"tqfp", 1.2},   {"qfp", 2.5},      {"bga", 1.2},      {"crystal", 0.9},
        {"oscillator", 1.0}, {"led_d3", 5.3}, {"led_d5", 8.6}, {"inductor", 3.0},
        {"l_bourns", 4.0}, {"connector", 6.0}, {"conn_", 6.0},
    };
    for (const auto& f : families)
        if (has(name, f.key)) return f.height;
    // Chip passives and LEDs by their size code.
    struct Chip { const char* code; double height; };
    static const Chip chips[] = {{"01005", 0.2}, {"0201", 0.3},  {"0402", 0.4}, {"0603", 0.55},
                                 {"0805", 0.75}, {"1206", 0.85}, {"1210", 1.0}, {"1812", 1.2},
                                 {"2010", 0.65}, {"2512", 0.65}};
    for (const auto& c : chips)
        if (has(name, c.code)) return has(name, "l_") ? c.height * 1.4 : c.height;
    return fp.value("attr", std::string()) == "tht" ? 5.0 : 1.0;
}

// Box body of one footprint in world coordinates, or a null shape.
TopoDS_Shape component_body(const json& fp, double thickness, double height) {
    LocalBox box = graphics_box(fp, ".Fab");
    if (!box.valid()) {
        box = graphics_box(fp, ".CrtYd");
        if (box.valid()) {
            const double mx = std::min(0.25, (box.x1 - box.x0) / 4.0);
            const double my = std::min(0.25, (box.y1 - box.y0) / 4.0);
            box.x0 += mx;
            box.x1 -= mx;
            box.y0 += my;
            box.y1 -= my;
        }
    }
    if (!box.valid()) box = pads_box(fp);
    if (!box.valid()) return {};
    const bool bottom = fp.value("side", std::string("top")) == "bottom";
    const double w = box.x1 - box.x0, h = box.y1 - box.y0;
    const double cx = (box.x0 + box.x1) / 2.0;
    const double cy = bottom ? -(box.y0 + box.y1) / 2.0 : (box.y0 + box.y1) / 2.0;
    const double z0 = bottom ? -height : thickness;
    TopoDS_Shape shape =
        BRepPrimAPI_MakeBox(gp_Pnt(cx - w / 2.0, cy - h / 2.0, z0), w, h, height).Shape();
    const auto [px, py] = xy(fp.value("pos", json()));
    const double angle = num(fp.value("angle", json(0.0))) * kPi / 180.0;
    gp_Trsf rotate, move;
    rotate.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp::DZ()), angle);
    move.SetTranslation(gp_Vec(px, py, 0));
    return BRepBuilderAPI_Transform(shape, move * rotate, true).Shape();
}

}  // namespace

Board3d build_board_3d(const json& board) {
    Board3d model;
    const json stackup = board.value("stackup", json::object());
    model.thickness = std::max(0.2, num(stackup.value("thickness", json(1.6)), 1.6));
    const double t = model.thickness;

    TopoDS_Shape slab = board_slab(board, t, model.warnings);
    if (slab.IsNull()) slab = fallback_slab(board, t, model.warnings);
    if (slab.IsNull())
        throw OpError("invalid_op",
                      "ecad_to_3d: the board has no Edge.Cuts outline and no parts to size one from",
                      {{"reason", "empty board"}});

    // Every drilled hole goes through the slab in one boolean.
    TopTools_ListOfShape tools;
    int holes = 0;
    for (const auto& fp : board.value("footprints", json::array()))
        for (const auto& pad : fp.value("pads", json::array())) {
            const json drill = pad.value("drill", json());
            const double d = drill.is_object() ? num(drill.value("diameter", json(0.0))) : num(drill);
            if (d <= 0.0) continue;
            const auto [x, y] = schema::pad_world(fp, pad);
            const double slot = drill.is_object() ? num(drill.value("width", json(0.0))) : 0.0;
            tools.Append(drill_tool(x, y, slot > 0 ? std::min(d, slot) : d, t));
            ++holes;
        }
    const json vias = board.value("vias", json::array());
    constexpr std::size_t kMaxViaHoles = 3000;
    if (vias.size() <= kMaxViaHoles) {
        for (const auto& v : vias) {
            const double d = num(v.value("drill", json(0.0)));
            if (d <= 0.0) continue;
            const auto [x, y] = xy(v.value("at", json()));
            tools.Append(drill_tool(x, y, d, t));
            ++holes;
        }
    } else {
        model.warnings.push_back(std::to_string(vias.size()) +
                                 " vias: their holes are left out of the 3D board to keep it light");
    }
    if (holes) {
        TopTools_ListOfShape args;
        args.Append(slab);
        BRepAlgoAPI_Cut cut;
        cut.SetArguments(args);
        cut.SetTools(tools);
        cut.SetRunParallel(Standard_True);
        cut.Build();
        if (cut.IsDone() && !cut.Shape().IsNull()) slab = cut.Shape();
        else model.warnings.push_back("drill holes could not be cut; the board is undrilled");
    }
    // A boolean result is a compound; the board is its one solid.
    for (TopExp_Explorer ex(slab, TopAbs_SOLID); ex.More(); ex.Next()) {
        slab = ex.Current();
        break;
    }
    BoardBody board_body;
    board_body.name = "Board";
    board_body.kind = "board";
    board_body.color[0] = 0.05;
    board_body.color[1] = 0.33;
    board_body.color[2] = 0.17;
    board_body.shape = slab;
    model.bodies.push_back(board_body);

    int skipped = 0;
    for (const auto& fp : board.value("footprints", json::array())) {
        const double height = component_height(fp);
        if (height <= 0.0) continue;
        TopoDS_Shape body;
        try {
            body = component_body(fp, t, height);
        } catch (const Standard_Failure&) {
            body.Nullify();
        }
        if (body.IsNull()) {
            ++skipped;
            continue;
        }
        BoardBody b;
        b.name = fp.value("ref", fp.value("id", std::string("U?")));
        b.kind = "component";
        const std::string fpid = lower(fp.value("fpid", std::string()));
        struct Rgb { double r, g, b; };
        Rgb rgb{0.16, 0.16, 0.17};  // moulded package
        if (has(fpid, "usb") || has(fpid, "esp32") || has(fpid, "wroom") ||
            has(fpid, "rf_module") || has(fpid, "crystal"))
            rgb = {0.72, 0.72, 0.74};  // metal can / shield
        else if (has(fpid, "led"))
            rgb = {0.85, 0.85, 0.80};
        else if (has(fpid, ":c_") || has(fpid, "capacitor"))
            rgb = {0.62, 0.48, 0.30};  // ceramic chip capacitor
        else if (has(fpid, "pinheader") || has(fpid, "pinsocket") || has(fpid, "jst") ||
                 has(fpid, "terminalblock") || has(fpid, "conn"))
            rgb = {0.10, 0.10, 0.11};
        b.color[0] = rgb.r;
        b.color[1] = rgb.g;
        b.color[2] = rgb.b;
        b.shape = body;
        model.bodies.push_back(b);
    }
    if (skipped)
        model.warnings.push_back(std::to_string(skipped) +
                                 " footprint(s) had no outline or pads to size a body from");
    return model;
}

namespace {

// Whether two loops of one face meet in a corner.
bool loops_touch(const TopoDS_Shape& shape) {
    for (TopExp_Explorer face(shape, TopAbs_FACE); face.More(); face.Next()) {
        TopTools_DataMapOfShapeInteger loop_of;
        int loop = 0;
        for (TopoDS_Iterator wire(face.Current()); wire.More(); wire.Next(), ++loop)
            for (TopExp_Explorer corner(wire.Value(), TopAbs_VERTEX); corner.More();
                 corner.Next()) {
                const int* other = loop_of.Seek(corner.Current());
                if (other && *other != loop) return true;
                loop_of.Bind(corner.Current(), loop);
            }
    }
    return false;
}

}  // namespace

void write_board_step(const Board3d& model, const std::string& path) {
    // Registers OCCT's STEP tables once, under a lock: concurrent first use corrupts the heap.
    chudware::init_exchange_translators();
    Handle(TDocStd_Document) doc;
    XCAFApp_Application::GetApplication()->NewDocument("MDTV-XCAF", doc);
    // The XCAF document is registered with the application until closed, error paths included.
    struct CloseDoc {
        Handle(TDocStd_Document)& doc;
        ~CloseDoc() {
            if (!doc.IsNull() && doc->IsOpened()) XCAFApp_Application::GetApplication()->Close(doc);
        }
    } close_doc{doc};
    Handle(XCAFDoc_ShapeTool) shapes = XCAFDoc_DocumentTool::ShapeTool(doc->Main());
    Handle(XCAFDoc_ColorTool) colors = XCAFDoc_DocumentTool::ColorTool(doc->Main());
    for (const BoardBody& body : model.bodies) {
        const TDF_Label label = shapes->AddShape(body.shape, Standard_False);
        TDataStd_Name::Set(label, TCollection_ExtendedString(body.name.c_str(), Standard_True));
        colors->SetColor(label, Quantity_Color(body.color[0], body.color[1], body.color[2],
                                               Quantity_TOC_RGB),
                         XCAFDoc_ColorSurf);
    }
    STEPCAFControl_Writer writer;
    // By default the writer also compares every two loops of a face to separate those that share a
    // corner, which takes the square of the number of holes. Leave that out when none do.
    if (std::none_of(model.bodies.begin(), model.bodies.end(),
                     [](const BoardBody& body) { return loops_touch(body.shape); })) {
        // All STEP writers of the process take their steps from one controller: use another.
        writer.ChangeWriter().WS()->SetController(new STEPCAFControl_Controller);
        ShapeProcess::OperationsFlags steps;
        steps.set(ShapeProcess::Operation::DirectFaces);
        writer.SetShapeProcessFlags(steps);
    }
    // OCCT prints transfer statistics to stdout by default; nothing there is useful here.
    Handle(Message_Messenger) quiet = new Message_Messenger();
    quiet->ChangePrinters().Clear();
    writer.ChangeWriter().WS()->TransferWriter()->FinderProcess()->SetMessenger(quiet);
    writer.SetNameMode(Standard_True);
    writer.SetColorMode(Standard_True);
    if (!writer.Transfer(doc, STEPControl_AsIs))
        throw OpError("io_error", "ecad_to_3d: STEP transfer failed", {{"path", path}});
    if (writer.Write(path.c_str()) != IFSelect_RetDone)
        throw OpError("io_error", "ecad_to_3d: cannot write the STEP file", {{"path", path}});
}

}  // namespace chudware::ecad
