// core/cam/model.cpp — CAM data-model serialization + enum tables.
#include "cam/model.h"
#include "cam/session.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <unordered_map>

namespace chudware {
namespace cam {

// ─────────────────────────────────────────────────────── enum string tables ──
namespace {
template <typename E>
const char* lookup(const std::vector<std::pair<E, const char*>>& tbl, E v) {
    for (auto& e : tbl) if (e.first == v) return e.second;
    return tbl.empty() ? "" : tbl.front().second;
}
template <typename E>
E lookup_rev(const std::vector<std::pair<E, const char*>>& tbl, const std::string& s, E dflt) {
    for (auto& e : tbl) if (s == e.second) return e.first;
    return dflt;
}
// User-facing enum fields are refused, never silently defaulted: a misspelled value would
// otherwise machine something other than what was asked for.
template <typename E>
E lookup_strict(const std::vector<std::pair<E, const char*>>& tbl, const std::string& s,
                const char* field, const char* extra_note = "") {
    for (auto& e : tbl) if (s == e.second) return e.first;
    std::string valid;
    json names = json::array();
    for (auto& e : tbl) {
        valid += (valid.empty() ? "" : "|") + std::string(e.second);
        names.push_back(e.second);
    }
    throw OpError("invalid_op", std::string("unknown ") + field + " '" + s + "'; use " + valid +
                                    extra_note,
                  json{{"field", field}, {"value", s}, {"valid", names}});
}
std::string enum_word(const json& j, const char* field) {
    if (!j.is_string())
        throw OpError("invalid_op", std::string(field) + " must be a string, got " + j.dump(),
                      json{{"field", field}, {"value", j}});
    std::string s = j.get<std::string>();
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

const std::vector<std::pair<StockType, const char*>> kStock = {
    {StockType::BoxOffset, "box_offset"}, {StockType::Box, "box"},
    {StockType::CylinderOffset, "cylinder_offset"}, {StockType::Cylinder, "cylinder"},
    {StockType::FromSolid, "from_solid"}};

const std::vector<std::pair<MachineKind, const char*>> kMachine = {
    {MachineKind::Mill3, "mill3"}, {MachineKind::Mill4, "mill4"}, {MachineKind::Mill5, "mill5"},
    {MachineKind::Router, "router"}, {MachineKind::Lathe, "lathe"},
    {MachineKind::MillTurn, "millturn"}, {MachineKind::Laser, "laser"},
    {MachineKind::Plasma, "plasma"}, {MachineKind::Waterjet, "waterjet"}};

const std::vector<std::pair<ToolType, const char*>> kTool = {
    {ToolType::EndmillFlat, "endmill_flat"}, {ToolType::EndmillBall, "endmill_ball"},
    {ToolType::EndmillBull, "endmill_bull"}, {ToolType::ChamferMill, "chamfer_mill"},
    {ToolType::FaceMill, "face_mill"}, {ToolType::VBit, "vbit"}, {ToolType::SlotMill, "slot_mill"},
    {ToolType::DovetailMill, "dovetail_mill"}, {ToolType::ThreadMill, "thread_mill"},
    {ToolType::Drill, "drill"}, {ToolType::SpotDrill, "spot_drill"},
    {ToolType::CenterDrill, "center_drill"}, {ToolType::Tap, "tap"}, {ToolType::Reamer, "reamer"},
    {ToolType::BoringBar, "boring_bar"}, {ToolType::TurningGeneral, "turning_general"},
    {ToolType::GroovingTool, "grooving_tool"}, {ToolType::ThreadingTool, "threading_tool"},
    {ToolType::PartingTool, "parting_tool"}, {ToolType::BoringBarID, "boring_bar_id"},
    {ToolType::LaserHead, "laser_head"}, {ToolType::PlasmaTorch, "plasma_torch"},
    {ToolType::WaterjetHead, "waterjet_head"}, {ToolType::Probe, "probe"}};

const std::vector<std::pair<OpType, const char*>> kOp = {
    {OpType::Face, "face"}, {OpType::Contour2D, "contour2d"}, {OpType::Pocket2D, "pocket2d"},
    {OpType::Slot, "slot"}, {OpType::Adaptive2D, "adaptive2d"}, {OpType::Engrave, "engrave"},
    {OpType::Chamfer2D, "chamfer2d"}, {OpType::Trace, "trace"}, {OpType::Bore2D, "bore2d"},
    {OpType::Drill, "drill"}, {OpType::ThreadMill, "thread_mill"},
    {OpType::AdaptiveClear3D, "adaptive_clear3d"}, {OpType::Pocket3D, "pocket3d"},
    {OpType::Parallel3D, "parallel3d"}, {OpType::Contour3D, "contour3d"},
    {OpType::Scallop3D, "scallop3d"}, {OpType::Pencil3D, "pencil3d"},
    {OpType::Radial3D, "radial3d"}, {OpType::SpiralFinish3D, "spiral_finish3d"},
    {OpType::TurnFace, "turn_face"}, {OpType::TurnRough, "turn_rough"},
    {OpType::TurnFinish, "turn_finish"}, {OpType::TurnGroove, "turn_groove"},
    {OpType::TurnThread, "turn_thread"}, {OpType::TurnPart, "turn_part"},
    {OpType::TurnDrill, "turn_drill"}, {OpType::Cut2D, "cut2d"}, {OpType::Probe, "probe"},
    {OpType::RotaryWrap, "rotary_wrap"}, {OpType::Rotary4, "rotary4"},
    {OpType::Swarf, "swarf"}, {OpType::MultiAxisFinish, "multiaxis_finish"}};

const std::vector<std::pair<MoveKind, const char*>> kMove = {
    {MoveKind::Rapid, "rapid"}, {MoveKind::Lead, "lead"}, {MoveKind::Cut, "cut"},
    {MoveKind::Plunge, "plunge"}, {MoveKind::Arc, "arc"}, {MoveKind::Retract, "retract"},
    {MoveKind::Dwell, "dwell"}, {MoveKind::ToolChange, "tool_change"}};

const std::vector<std::pair<LeadType, const char*>> kLead = {
    {LeadType::None, "none"}, {LeadType::Line, "line"}, {LeadType::Arc, "arc"},
    {LeadType::Tangent, "tangent"}};

const std::vector<std::pair<RampType, const char*>> kRamp = {
    {RampType::Plunge, "plunge"}, {RampType::ZigZag, "zigzag"}, {RampType::Helix, "helix"},
    {RampType::Profile, "profile"}};

const std::vector<std::pair<CutPattern, const char*>> kPattern = {
    {CutPattern::Zigzag, "zigzag"}, {CutPattern::OneWay, "oneway"}, {CutPattern::Spiral, "spiral"},
    {CutPattern::Concentric, "concentric"}, {CutPattern::MorphedSpiral, "morphed_spiral"},
    {CutPattern::Radial, "radial"}};

const std::vector<std::pair<CutDirection, const char*>> kDir = {
    {CutDirection::Climb, "climb"}, {CutDirection::Conventional, "conventional"}};

// Left/Right are the engine's historical names for outside/inside; to_string writes the
// descriptive names and every spelling below reads back.
const std::vector<std::pair<CompSide, const char*>> kComp = {
    {CompSide::On, "on"}, {CompSide::Left, "outside"}, {CompSide::Right, "inside"}};
const std::vector<std::pair<CompSide, const char*>> kCompRead = {
    {CompSide::On, "on"}, {CompSide::On, "center"}, {CompSide::On, "centre"},
    {CompSide::Left, "outside"}, {CompSide::Left, "left"},
    {CompSide::Right, "inside"}, {CompSide::Right, "right"}};

const std::vector<std::pair<KinematicsType, const char*>> kKin = {
    {KinematicsType::None, "none"}, {KinematicsType::TableTable, "table_table"},
    {KinematicsType::HeadTable, "head_table"}, {KinematicsType::HeadHead, "head_head"}};

const std::vector<std::pair<WorkholdingKind, const char*>> kHold = {
    {WorkholdingKind::ThreeJawChuck, "three_jaw_chuck"}, {WorkholdingKind::FourJawChuck, "four_jaw_chuck"},
    {WorkholdingKind::Collet, "collet"}, {WorkholdingKind::BetweenCenters, "between_centers"}};
}  // namespace

const char* to_string(StockType v) { return lookup(kStock, v); }
const char* to_string(MachineKind v) { return lookup(kMachine, v); }
const char* to_string(ToolType v) { return lookup(kTool, v); }
const char* to_string(OpType v) { return lookup(kOp, v); }
const char* to_string(MoveKind v) { return lookup(kMove, v); }
const char* to_string(LeadType v) { return lookup(kLead, v); }
const char* to_string(RampType v) { return lookup(kRamp, v); }
const char* to_string(CutPattern v) { return lookup(kPattern, v); }
const char* to_string(CutDirection v) { return lookup(kDir, v); }
const char* to_string(CompSide v) { return lookup(kComp, v); }
const char* to_string(KinematicsType v) { return lookup(kKin, v); }
const char* to_string(WorkholdingKind v) { return lookup(kHold, v); }

StockType stock_type_from_string(const std::string& s) { return lookup_rev(kStock, s, StockType::BoxOffset); }
MachineKind machine_kind_from_string(const std::string& s) { return lookup_rev(kMachine, s, MachineKind::Mill3); }
ToolType tool_type_from_string(const std::string& s) { return lookup_rev(kTool, s, ToolType::EndmillFlat); }
OpType op_type_from_string(const std::string& s) { return lookup_rev(kOp, s, OpType::Contour2D); }
MoveKind move_kind_from_string(const std::string& s) { return lookup_rev(kMove, s, MoveKind::Cut); }
LeadType lead_type_from_string(const std::string& s) { return lookup_rev(kLead, s, LeadType::Arc); }
RampType ramp_type_from_string(const std::string& s) { return lookup_rev(kRamp, s, RampType::Helix); }
CutPattern cut_pattern_from_string(const std::string& s) { return lookup_rev(kPattern, s, CutPattern::Zigzag); }
CutDirection cut_direction_from_string(const std::string& s) { return lookup_rev(kDir, s, CutDirection::Climb); }
CompSide comp_side_from_string(const std::string& s) {
    return lookup_strict(kCompRead, s, "comp_side",
                         " (outside keeps the material: a region's outer boundary is cut "
                         "outside it and its holes inside them; left/right are synonyms of "
                         "outside/inside)");
}
KinematicsType kinematics_type_from_string(const std::string& s) {
    return lookup_rev(kKin, s, KinematicsType::None);
}
WorkholdingKind workholding_kind_from_string(const std::string& s) {
    return lookup_rev(kHold, s, WorkholdingKind::ThreeJawChuck);
}

std::string tool_class(ToolType t) {
    switch (t) {
        case ToolType::EndmillBall: return "ballmill";
        case ToolType::EndmillBull: return "bullmill";
        case ToolType::FaceMill: case ToolType::SlotMill: return "face";
        case ToolType::ChamferMill: case ToolType::VBit: case ToolType::DovetailMill: return "chamfer";
        case ToolType::ThreadMill: return "thread";
        case ToolType::Drill: case ToolType::SpotDrill: case ToolType::CenterDrill:
        case ToolType::Reamer: case ToolType::BoringBar: return "drill";
        case ToolType::Tap: return "tap";
        case ToolType::TurningGeneral: case ToolType::GroovingTool: case ToolType::ThreadingTool:
        case ToolType::PartingTool: case ToolType::BoringBarID: return "turning";
        case ToolType::LaserHead: return "laser";
        case ToolType::PlasmaTorch: return "plasma";
        case ToolType::WaterjetHead: return "waterjet";
        case ToolType::Probe: return "probe";
        default: return "endmill";
    }
}

// ───────────────────────────────────────────────────────── geometry helpers ──
static double num(const json& j, double d = 0) { return j.is_number() ? j.get<double>() : d; }

Vec2 vec2_from_json(const json& j) {
    if (j.is_array() && j.size() >= 2) return {num(j[0]), num(j[1])};
    if (j.is_object()) return {num(j.value("x", json(0.0))), num(j.value("y", json(0.0)))};
    return {};
}
Vec3 vec3_from_json(const json& j) {
    if (j.is_array() && j.size() >= 3) return {num(j[0]), num(j[1]), num(j[2])};
    if (j.is_array() && j.size() == 2) return {num(j[0]), num(j[1]), 0};
    if (j.is_object())
        return {num(j.value("x", json(0.0))), num(j.value("y", json(0.0))), num(j.value("z", json(0.0)))};
    return {};
}
json to_json(const Vec2& v) { return json::array({v.x, v.y}); }
json to_json(const Vec3& v) { return json::array({v.x, v.y, v.z}); }

Path2 path2_from_json(const json& j) {
    Path2 p;
    if (j.is_array()) for (auto& e : j) p.push_back(vec2_from_json(e));
    return p;
}
json to_json(const Path2& p) {
    json a = json::array();
    for (auto& v : p) a.push_back(to_json(v));
    return a;
}
Region region_from_json(const json& j) {
    Region r;
    if (j.is_object()) {
        r.outer = path2_from_json(j.value("outer", json::array()));
        if (j.contains("holes")) for (auto& h : j["holes"]) r.holes.push_back(path2_from_json(h));
    } else if (j.is_array()) {
        r.outer = path2_from_json(j);  // bare polygon = region with no holes
    }
    return r;
}
json to_json(const Region& r) {
    json holes = json::array();
    for (auto& h : r.holes) holes.push_back(to_json(h));
    return json{{"outer", to_json(r.outer)}, {"holes", holes}};
}
TriMesh trimesh_from_json(const json& j) {
    TriMesh m;
    if (!j.is_object()) return m;
    // verts: flat [x,y,z,...] or [[x,y,z],...]
    if (j.contains("verts")) {
        const json& v = j["verts"];
        if (v.is_array() && !v.empty() && v[0].is_number()) {
            for (size_t i = 0; i + 2 < v.size(); i += 3) m.verts.push_back({num(v[i]), num(v[i + 1]), num(v[i + 2])});
        } else if (v.is_array()) {
            for (auto& e : v) m.verts.push_back(vec3_from_json(e));
        }
    }
    if (j.contains("tris")) {
        const json& t = j["tris"];
        if (t.is_array() && !t.empty() && t[0].is_number()) {
            for (size_t i = 0; i + 2 < t.size(); i += 3)
                m.tris.push_back({(int)t[i].get<int>(), (int)t[i + 1].get<int>(), (int)t[i + 2].get<int>()});
        } else if (t.is_array()) {
            for (auto& e : t)
                if (e.is_array() && e.size() >= 3) m.tris.push_back({e[0].get<int>(), e[1].get<int>(), e[2].get<int>()});
        }
    }
    // A mesh copied from a shortened reply keeps triangles whose corners were cut off.
    for (const auto& t : m.tris)
        for (const int corner : t)
            if (corner < 0 || corner >= (int)m.verts.size())
                throw std::invalid_argument("mesh is incomplete: a triangle uses vertex " + std::to_string(corner) +
                                            ", but there are " + std::to_string(m.verts.size()) + " vertices");
    return m;
}
json to_json(const TriMesh& m) {
    json v = json::array(), t = json::array();
    for (auto& p : m.verts) { v.push_back(p.x); v.push_back(p.y); v.push_back(p.z); }
    for (auto& tr : m.tris) { t.push_back(tr[0]); t.push_back(tr[1]); t.push_back(tr[2]); }
    return json{{"verts", std::move(v)}, {"tris", std::move(t)}};
}

// ────────────────────────────────────────────────────────────────── Stock ──
json Stock::to_json() const {
    json j{{"type", cam::to_string(type)}, {"min", cam::to_json(min)}, {"max", cam::to_json(max)},
           {"off_xy", off_xy}, {"off_ztop", off_ztop}, {"off_zbot", off_zbot},
           {"base", cam::to_json(base)}, {"radius", radius}, {"height", height},
           {"off_radial", off_radial}, {"off_axial", off_axial}, {"material", material},
           {"lineage_id", lineage_id}, {"parent_lineage_id", parent_lineage_id}};
    if (!solid->verts.empty()) j["solid"] = cam::to_json(*solid);
    return j;
}
Stock Stock::from_json(const json& j) {
    Stock s;
    s.type = stock_type_from_string(j.value("type", std::string("box_offset")));
    if (j.contains("min")) s.min = vec3_from_json(j["min"]);
    if (j.contains("max")) s.max = vec3_from_json(j["max"]);
    s.off_xy = num(j.value("off_xy", json(0.0)));
    s.off_ztop = num(j.value("off_ztop", json(0.0)));
    s.off_zbot = num(j.value("off_zbot", json(0.0)));
    if (j.contains("base")) s.base = vec3_from_json(j["base"]);
    s.radius = num(j.value("radius", json(0.0)));
    s.height = num(j.value("height", json(0.0)));
    s.off_radial = num(j.value("off_radial", json(0.0)));
    s.off_axial = num(j.value("off_axial", json(0.0)));
    if (j.contains("solid")) s.solid = trimesh_from_json(j["solid"]);
    s.material = j.value("material", std::string("aluminum"));
    s.lineage_id = j.value("lineage_id", std::string());
    s.parent_lineage_id = j.value("parent_lineage_id", std::string());
    return s;
}

// ──────────────────────────────────────────────────────────────────── WCS ──
json WCS::to_json() const {
    return json{{"origin", cam::to_json(origin)}, {"x_dir", cam::to_json(x_dir)},
                {"z_dir", cam::to_json(z_dir)}, {"offset", offset}, {"offset_sub", offset_sub}};
}
WCS WCS::from_json(const json& j) {
    WCS w;
    if (j.contains("origin")) w.origin = vec3_from_json(j["origin"]);
    if (j.contains("x_dir")) w.x_dir = vec3_from_json(j["x_dir"]);
    if (j.contains("z_dir")) w.z_dir = vec3_from_json(j["z_dir"]);
    w.offset = j.value("offset", 54);
    w.offset_sub = j.value("offset_sub", 0);
    return w;
}

// ────────────────────────────────────────────────────────────────── Machine ──
json speed_dial_to_json(const std::vector<std::pair<double, double>>& dial) {
    json a = json::array();
    for (const auto& d : dial) a.push_back(json::array({d.first, d.second}));
    return a;
}
std::vector<std::pair<double, double>> speed_dial_from_json(const json& j) {
    std::vector<std::pair<double, double>> dial;
    if (!j.is_array()) return dial;
    for (const auto& e : j)
        if (e.is_array() && e.size() >= 2 && e[0].is_number() && e[1].is_number())
            dial.emplace_back(e[0].get<double>(), e[1].get<double>());
    std::sort(dial.begin(), dial.end(),
              [](const auto& a, const auto& b) { return a.second < b.second; });
    return dial;
}

const std::pair<double, double>* nearest_speed_dial(const Machine& m, double rpm) {
    const std::pair<double, double>* best = nullptr;
    for (const auto& d : m.speed_dial)
        if (!best || std::fabs(d.second - rpm) < std::fabs(best->second - rpm)) best = &d;
    return best;
}

json Machine::to_json() const {
    json j{{"kind", cam::to_string(kind)}, {"name", name}, {"travel", cam::to_json(travel)},
           {"rapid_xy", rapid_xy}, {"rapid_z", rapid_z}, {"max_rpm", max_rpm},
           {"min_rpm", min_rpm}, {"max_feed", max_feed}, {"tool_change_s", tool_change_s},
           {"accel", accel}, {"has_coolant", has_coolant}, {"has_flood", has_flood},
           {"has_mist", has_mist}, {"has_through", has_through}, {"kerf", kerf},
           {"rotary_axis", rotary_axis}, {"rotary_center", rotary_center},
           {"kinematics", kinematics.to_json()}};
    if (!speed_dial.empty()) j["speed_dial"] = speed_dial_to_json(speed_dial);
    return j;
}
Machine Machine::from_json(const json& j) {
    Machine m;
    m.kind = machine_kind_from_string(j.value("kind", std::string("mill3")));
    m.name = j.value("name", m.name);
    if (j.contains("travel")) m.travel = vec3_from_json(j["travel"]);
    m.rapid_xy = num(j.value("rapid_xy", json(m.rapid_xy)), m.rapid_xy);
    m.rapid_z = num(j.value("rapid_z", json(m.rapid_z)), m.rapid_z);
    m.max_rpm = num(j.value("max_rpm", json(m.max_rpm)), m.max_rpm);
    m.min_rpm = num(j.value("min_rpm", json(m.min_rpm)), m.min_rpm);
    if (j.contains("speed_dial")) m.speed_dial = speed_dial_from_json(j["speed_dial"]);
    m.max_feed = num(j.value("max_feed", json(m.max_feed)), m.max_feed);
    m.tool_change_s = num(j.value("tool_change_s", json(m.tool_change_s)), m.tool_change_s);
    m.accel = num(j.value("accel", json(0.0)));
    // Coolant is opt-in on routers and cutting heads: most have none, and an M8 there
    // switches whatever relay is wired to it.
    const bool coolant_default = m.kind != MachineKind::Router && m.kind != MachineKind::Laser &&
                                 m.kind != MachineKind::Plasma && m.kind != MachineKind::Waterjet;
    m.has_coolant = j.value("has_coolant", coolant_default);
    m.has_flood = j.value("has_flood", m.has_coolant);
    m.has_mist = j.value("has_mist", m.has_coolant);
    m.has_through = j.value("has_through", false);
    m.kerf = num(j.value("kerf", json(0.0)));
    m.rotary_axis = j.value("rotary_axis", std::string("A"));
    m.rotary_center = num(j.value("rotary_center", json(0.0)));
    if (j.contains("kinematics") && j["kinematics"].is_object())
        m.kinematics = Kinematics::from_json(j["kinematics"]);
    return m;
}

json RotaryAxis::to_json() const {
    return json{{"letter", letter}, {"direction", cam::to_json(direction)},
                {"point", cam::to_json(point)}, {"min_deg", min_deg}, {"max_deg", max_deg},
                {"continuous", continuous}};
}
RotaryAxis RotaryAxis::from_json(const json& j) {
    RotaryAxis a;
    a.letter = j.value("letter", std::string());
    if (j.contains("direction")) a.direction = vec3_from_json(j["direction"]);
    if (j.contains("point")) a.point = vec3_from_json(j["point"]);
    a.min_deg = num(j.value("min_deg", json(a.min_deg)), a.min_deg);
    a.max_deg = num(j.value("max_deg", json(a.max_deg)), a.max_deg);
    a.continuous = j.value("continuous", false);
    return a;
}
json Kinematics::to_json() const {
    return json{{"type", cam::to_string(type)}, {"primary", primary.to_json()},
                {"secondary", secondary.to_json()}, {"tcp", tcp}};
}
Kinematics Kinematics::from_json(const json& j) {
    Kinematics k;
    k.type = kinematics_type_from_string(j.value("type", std::string("none")));
    if (j.contains("primary") && j["primary"].is_object())
        k.primary = RotaryAxis::from_json(j["primary"]);
    if (j.contains("secondary") && j["secondary"].is_object())
        k.secondary = RotaryAxis::from_json(j["secondary"]);
    k.tcp = j.value("tcp", false);
    return k;
}

// ────────────────────────────────────────────────────────────────────── Tool ──
json Tool::to_json() const {
    json j{{"number", number}, {"name", name}, {"type", cam::to_string(type)},
           {"diameter", diameter}, {"corner_radius", corner_radius}, {"tip_angle", tip_angle},
           {"flutes", flutes}, {"flute_length", flute_length},
           {"shoulder_length", shoulder_length}, {"overall_length", overall_length},
           {"shank_diameter", shank_diameter}, {"taper_angle", taper_angle},
           {"thread_pitch", thread_pitch}, {"lead_angle", lead_angle},
           {"holder_diameter", holder_diameter},
           {"holder_length", holder_length}, {"pocket", pocket},
           {"tool_material", tool_material}, {"cutting_overrides", cutting_overrides}};
    if (!insert.empty()) j["insert"] = insert;
    if (!head.empty()) j["head"] = head;
    return j;
}
Tool Tool::from_json(const json& j) {
    Tool t;
    t.number = j.value("number", 1);
    t.name = j.value("name", std::string());
    t.type = tool_type_from_string(j.value("type", std::string("endmill_flat")));
    t.diameter = num(j.value("diameter", json(t.diameter)), t.diameter);
    t.corner_radius = num(j.value("corner_radius", json(0.0)));
    t.tip_angle = num(j.value("tip_angle", json(0.0)));
    t.flutes = j.value("flutes", 2);
    t.flute_length = num(j.value("flute_length", json(t.flute_length)), t.flute_length);
    t.shoulder_length = num(j.value("shoulder_length", json(t.shoulder_length)), t.shoulder_length);
    t.overall_length = num(j.value("overall_length", json(t.overall_length)), t.overall_length);
    t.shank_diameter = num(j.value("shank_diameter", json(t.shank_diameter)), t.shank_diameter);
    t.taper_angle = num(j.value("taper_angle", json(0.0)));
    t.thread_pitch = num(j.value("thread_pitch", json(0.0)));
    t.lead_angle = num(j.value("lead_angle", json(0.0)));
    t.holder_diameter = num(j.value("holder_diameter", json(t.holder_diameter)), t.holder_diameter);
    t.holder_length = num(j.value("holder_length", json(t.holder_length)), t.holder_length);
    t.pocket = j.value("pocket", 0);
    t.tool_material = j.value("tool_material", std::string("carbide"));
    if (j.contains("cutting_overrides") && j["cutting_overrides"].is_object())
        t.cutting_overrides = j["cutting_overrides"];
    if (j.contains("insert") && j["insert"].is_object()) t.insert = j["insert"];
    if (j.contains("head") && j["head"].is_object()) t.head = j["head"];
    return t;
}

const Tool* ToolLibrary::find(int number) const {
    for (auto& t : tools) if (t.number == number) return &t;
    return nullptr;
}
json ToolLibrary::to_json() const {
    json a = json::array();
    for (auto& t : tools) a.push_back(t.to_json());
    return json{{"tools", a}};
}
ToolLibrary ToolLibrary::from_json(const json& j) {
    ToolLibrary lib;
    const json& a = j.is_array() ? j : j.value("tools", json::array());
    for (auto& e : a) lib.tools.push_back(Tool::from_json(e));
    return lib;
}

// ─────────────────────────────────────────────────────── Heights/Lead/Ramp ──
json Heights::to_json() const {
    return json{{"clearance", clearance}, {"retract", retract}, {"top", top}, {"bottom", bottom}};
}
Heights Heights::from_json(const json& j) {
    Heights h;
    h.clearance = num(j.value("clearance", json(h.clearance)), h.clearance);
    h.retract = num(j.value("retract", json(h.retract)), h.retract);
    h.top = num(j.value("top", json(h.top)), h.top);
    h.bottom = num(j.value("bottom", json(h.bottom)), h.bottom);
    return h;
}
json Lead::to_json() const {
    return json{{"type", cam::to_string(type)}, {"radius", radius}, {"length", length},
                {"angle", angle}, {"feed_scale", feed_scale}};
}
Lead Lead::from_json(const json& j) {
    Lead l;
    // Shorthands: "none"/0/false/null switch the lead off, a type name keeps the default
    // size, a positive number is an arc lead of that radius.
    if (j.is_null() || (j.is_boolean() && !j.get<bool>())) { l.type = LeadType::None; return l; }
    if (j.is_boolean()) return l;
    if (j.is_number()) {
        const double r = j.get<double>();
        if (!(r >= 0))
            throw OpError("invalid_op", "lead radius must be >= 0", json{{"lead", j}});
        if (r == 0) l.type = LeadType::None;
        else l.radius = r;
        return l;
    }
    if (j.is_string()) {
        l.type = lookup_strict(kLead, enum_word(j, "lead type"), "lead type");
        return l;
    }
    if (!j.is_object())
        throw OpError("invalid_op", "lead_in/lead_out must be an object, a type name, a radius "
                                    "or false; got " + j.dump(), json{{"lead", j}});
    l.type = lookup_strict(kLead, enum_word(j.value("type", json("arc")), "lead type"),
                           "lead type");
    l.radius = num(j.value("radius", json(l.radius)), l.radius);
    l.length = num(j.value("length", json(l.length)), l.length);
    l.angle = num(j.value("angle", json(l.angle)), l.angle);
    l.feed_scale = num(j.value("feed_scale", json(1.0)), 1.0);
    return l;
}
json Ramp::to_json() const {
    return json{{"type", cam::to_string(type)}, {"angle", angle}, {"diameter", diameter},
                {"clearance", clearance}};
}
Ramp Ramp::from_json(const json& j) {
    Ramp r;
    r.type = lookup_strict(kRamp, enum_word(j.value("type", json("helix")), "ramp type"),
                           "ramp type");
    r.angle = num(j.value("angle", json(r.angle)), r.angle);
    r.diameter = num(j.value("diameter", json(0.0)));
    r.clearance = num(j.value("clearance", json(r.clearance)), r.clearance);
    return r;
}

// ─────────────────────────────────────────────────────────────── Operation ──
json Operation::to_json() const {
    json j = settings_json();
    j["geometry"] = *geometry;
    return j;
}
json Operation::settings_json() const {
    json j{
        {"id", id}, {"name", name}, {"type", cam::to_string(type)}, {"suppressed", suppressed},
        {"tool_number", tool_number}, {"heights", heights.to_json()},
        {"stepover", stepover}, {"stepdown", stepdown}, {"stock_to_leave", stock_to_leave},
        {"stock_to_leave_axial", stock_to_leave_axial}, {"tolerance", tolerance},
        {"pattern", cam::to_string(pattern)}, {"direction", cam::to_string(direction)},
        {"angle", angle}, {"multi_depth", multi_depth}, {"arc_blend_linking", arc_blend_linking},
        {"lead_in", lead_in.to_json()}, {"lead_out", lead_out.to_json()}, {"ramp", ramp.to_json()},
        {"rpm", rpm}, {"feed", feed}, {"plunge", plunge}, {"lead_feed", lead_feed},
        {"ramp_feed", ramp_feed}, {"spindle_dir", spindle_dir}, {"coolant", coolant},
        {"surface_speed_mode", surface_speed_mode},
        {"comp_side", cam::to_string(comp_side)}, {"comp_in_control", comp_in_control},
        {"tab_count", tab_count}, {"tab_height", tab_height}, {"tab_width", tab_width},
        {"finish_passes", finish_passes}, {"roughing_passes_step", roughing_passes_step},
        {"cycle", cycle}, {"peck", peck}, {"dwell", dwell}, {"break_chip", break_chip},
        {"tip_through", tip_through},
        {"css", css}, {"max_turn_rpm", max_turn_rpm}, {"turn_clearance", turn_clearance},
        {"infeed", infeed}, {"thread_pitch", thread_pitch}, {"thread_depth", thread_depth},
        {"thread_passes", thread_passes}, {"id_op", id_op}, {"back_turn", back_turn},
        {"chamfer", chamfer}, {"thread_starts", thread_starts}, {"thread_taper", thread_taper},
        {"thread_angle", thread_angle}, {"infeed_angle", infeed_angle}, {"infeed_mode", infeed_mode},
        {"slow_radius", slow_radius}, {"slow_feed_scale", slow_feed_scale},
        {"passes", passes}, {"pierce_delay", pierce_delay}, {"pierce_height", pierce_height},
        {"cut_height", cut_height}, {"kerf_override", kerf_override}, {"power", power},
        {"feed_rate", feed_rate},
        {"extra", extra}};
    if (wcs) j["wcs"] = wcs->to_json();
    return j;
}
Operation Operation::from_json(const json& j) {
    Operation o;
    o.id = j.value("id", std::string());
    o.name = j.value("name", std::string());
    o.type = lookup_strict(kOp, enum_word(j.value("type", json("contour2d")), "operation type"),
                           "operation type");
    o.suppressed = j.value("suppressed", false);
    o.tool_number = j.value("tool_number", 1);
    if (j.contains("wcs")) o.wcs = WCS::from_json(j["wcs"]);
    if (j.contains("heights")) o.heights = Heights::from_json(j["heights"]);
    o.stepover = num(j.value("stepover", json(0.0)));
    o.stepdown = num(j.value("stepdown", json(0.0)));
    o.stock_to_leave = num(j.value("stock_to_leave", json(0.0)));
    o.stock_to_leave_axial = num(j.value("stock_to_leave_axial", json(0.0)));
    o.tolerance = num(j.value("tolerance", json(o.tolerance)), o.tolerance);
    o.pattern = lookup_strict(kPattern, enum_word(j.value("pattern", json("zigzag")), "pattern"),
                              "pattern");
    o.direction = lookup_strict(kDir, enum_word(j.value("direction", json("climb")), "direction"),
                                "direction");
    o.angle = num(j.value("angle", json(0.0)));
    o.multi_depth = j.value("multi_depth", true);
    o.arc_blend_linking = j.value("arc_blend_linking", true);
    if (j.contains("lead_in")) o.lead_in = Lead::from_json(j["lead_in"]);
    if (j.contains("lead_out")) o.lead_out = Lead::from_json(j["lead_out"]);
    if (j.contains("ramp")) {
        if (!j["ramp"].is_object())
            throw OpError("invalid_op", "ramp must be an object such as {\"type\":\"helix\","
                                        "\"diameter\":1.5}", json{{"ramp", j["ramp"]}});
        o.ramp = Ramp::from_json(j["ramp"]);
    }
    o.rpm = num(j.value("rpm", json(0.0)));
    if (o.rpm < 0)
        throw OpError("invalid_op", "operation rpm must be non-negative; use spindle_dir for direction",
                      json{{"rpm", o.rpm}});
    o.feed = num(j.value("feed", json(0.0)));
    o.plunge = num(j.value("plunge", json(0.0)));
    o.lead_feed = num(j.value("lead_feed", json(0.0)));
    o.ramp_feed = num(j.value("ramp_feed", json(0.0)));
    o.spindle_dir = j.value("spindle_dir", 1);
    o.coolant = j.value("coolant", std::string("flood"));
    o.surface_speed_mode = j.value("surface_speed_mode", std::string("rpm"));
    o.comp_side = comp_side_from_string(enum_word(j.value("comp_side", json("on")), "comp_side"));
    o.comp_in_control = j.value("comp_in_control", false);
    o.tab_count = j.value("tab_count", 0);
    o.tab_height = num(j.value("tab_height", json(0.0)));
    o.tab_width = num(j.value("tab_width", json(0.0)));
    o.finish_passes = j.value("finish_passes", 0);
    o.roughing_passes_step = num(j.value("roughing_passes_step", json(0.0)));
    o.cycle = j.value("cycle", std::string("drill"));
    o.peck = num(j.value("peck", json(0.0)));
    o.dwell = num(j.value("dwell", json(0.0)));
    o.break_chip = num(j.value("break_chip", json(0.0)));
    o.tip_through = num(j.value("tip_through", json(0.0)));
    o.css = num(j.value("css", json(0.0)));
    o.max_turn_rpm = num(j.value("max_turn_rpm", json(o.max_turn_rpm)), o.max_turn_rpm);
    o.turn_clearance = num(j.value("turn_clearance", json(o.turn_clearance)), o.turn_clearance);
    o.infeed = num(j.value("infeed", json(0.0)));
    o.thread_pitch = num(j.value("thread_pitch", json(0.0)));
    o.thread_depth = num(j.value("thread_depth", json(0.0)));
    o.thread_passes = j.value("thread_passes", 0);
    o.id_op = j.value("id_op", false);
    o.back_turn = j.value("back_turn", false);
    o.chamfer = num(j.value("chamfer", json(0.0)));
    o.thread_starts = j.value("thread_starts", 1);
    o.thread_taper = num(j.value("thread_taper", json(0.0)));
    o.thread_angle = num(j.value("thread_angle", json(o.thread_angle)), o.thread_angle);
    o.infeed_angle = num(j.value("infeed_angle", json(0.0)));
    o.infeed_mode = j.value("infeed_mode", o.infeed_mode);
    if (o.infeed_mode != "constant_area" && o.infeed_mode != "constant_depth")
        throw OpError("invalid_op", "infeed_mode must be constant_area or constant_depth",
                      json{{"infeed_mode", o.infeed_mode}});
    o.slow_radius = num(j.value("slow_radius", json(0.0)));
    o.slow_feed_scale = num(j.value("slow_feed_scale", json(o.slow_feed_scale)), o.slow_feed_scale);
    o.passes = j.value("passes", 1);
    o.pierce_delay = num(j.value("pierce_delay", json(0.0)));
    o.pierce_height = num(j.value("pierce_height", json(0.0)));
    o.cut_height = num(j.value("cut_height", json(0.0)));
    o.kerf_override = num(j.value("kerf_override", json(0.0)));
    o.power = num(j.value("power", json(0.0)));
    o.feed_rate = num(j.value("feed_rate", json(0.0)));
    if (j.contains("geometry") && j["geometry"].is_object()) o.geometry = j["geometry"];
    if (j.contains("extra") && j["extra"].is_object()) o.extra = j["extra"];
    return o;
}

// ──────────────────────────────────────────────────────────── Move/Toolpath ──
json Move::to_json() const {
    json j{{"kind", cam::to_string(kind)}, {"to", cam::to_json(to)}};
    if (kind == MoveKind::Arc) { j["ccw"] = ccw; j["center"] = cam::to_json(center); }
    if (feed > 0) j["feed"] = feed;
    if (spindle_rpm > 0) j["rpm"] = spindle_rpm;
    if (dwell_s > 0) j["dwell_s"] = dwell_s;
    if (std::fabs(axis.x) > 1e-12 || std::fabs(axis.y) > 1e-12 || std::fabs(axis.z - 1) > 1e-12)
        j["axis"] = cam::to_json(axis);
    if (mark) j["mark"] = true;
    return j;
}
Move Move::from_json(const json& j) {
    Move m;
    m.kind = move_kind_from_string(j.value("kind", std::string("cut")));
    if (j.contains("to")) m.to = vec3_from_json(j["to"]);
    m.ccw = j.value("ccw", false);
    if (j.contains("center")) m.center = vec3_from_json(j["center"]);
    m.feed = num(j.value("feed", json(0.0)));
    m.spindle_rpm = j.value("rpm", 0);
    m.dwell_s = num(j.value("dwell_s", json(0.0)));
    if (j.contains("axis")) m.axis = vec3_from_json(j["axis"]);
    m.mark = j.value("mark", false);
    return m;
}
json Toolpath::summary_json() const {
    return json{{"op_id", op_id}, {"tool_number", tool_number},
                {"cut_length", cut_length}, {"rapid_length", rapid_length},
                {"cycle_time_s", cycle_time_s}, {"bbox_min", cam::to_json(bbox_min)},
                {"bbox_max", cam::to_json(bbox_max)}, {"warnings", warnings}};
}
json Toolpath::to_json() const {
    json j = summary_json();
    json& mv = j["moves"] = json::array();
    for (auto& m : moves) mv.push_back(m.to_json());
    return j;
}
json Toolpath::packed_moves() const {
    std::string kinds;
    json to = json::array(), centers = json::array(), feeds = json::array(), dwells = json::array();
    kinds.reserve(moves.size());
    to.get_ref<json::array_t&>().reserve(moves.size() * 3);
    for (const Move& m : moves) {
        switch (m.kind) {
            case MoveKind::Rapid: kinds += 'R'; break;
            case MoveKind::Lead: kinds += 'L'; break;
            case MoveKind::Cut: kinds += 'C'; break;
            case MoveKind::Plunge: kinds += 'P'; break;
            case MoveKind::Arc: kinds += m.ccw ? '3' : '2'; break;
            case MoveKind::Retract: kinds += 'U'; break;
            case MoveKind::Dwell: kinds += 'D'; break;
            case MoveKind::ToolChange: kinds += 'T'; break;
        }
        for (const double v : {m.to.x, m.to.y, m.to.z}) to.push_back(v);
        if (m.kind == MoveKind::Arc)
            for (const double v : {m.center.x, m.center.y, m.center.z}) centers.push_back(v);
        if (m.kind == MoveKind::Dwell) dwells.push_back(m.dwell_s);
        const double feed = m.feed > 0 ? m.feed : 0.0;
        if (!feeds.empty() && feeds.back() == feed) {
            json& count = feeds[feeds.size() - 2];
            count = count.get<std::size_t>() + 1;
        } else {
            feeds.push_back(std::size_t{1});
            feeds.push_back(feed);
        }
    }
    return json{{"kinds", std::move(kinds)}, {"to", std::move(to)}, {"centers", std::move(centers)},
                {"feeds", std::move(feeds)}, {"dwells", std::move(dwells)}};
}
Toolpath Toolpath::from_json(const json& j) {
    Toolpath t;
    t.op_id = j.value("op_id", std::string());
    t.tool_number = j.value("tool_number", 0);
    if (j.contains("moves")) for (auto& m : j["moves"]) t.moves.push_back(Move::from_json(m));
    t.cut_length = num(j.value("cut_length", json(0.0)));
    t.rapid_length = num(j.value("rapid_length", json(0.0)));
    t.cycle_time_s = num(j.value("cycle_time_s", json(0.0)));
    if (j.contains("bbox_min")) t.bbox_min = vec3_from_json(j["bbox_min"]);
    if (j.contains("bbox_max")) t.bbox_max = vec3_from_json(j["bbox_max"]);
    if (j.contains("warnings")) for (auto& w : j["warnings"]) t.warnings.push_back(w.get<std::string>());
    return t;
}

// ──────────────────────────────────────────────────────────── Workholding ──
json Workholding::to_json() const {
    if (!declared) return json::object();
    return json{{"kind", cam::to_string(kind)}, {"grip_radius", grip_radius_mm},
                {"body_face_z", body_face_z_mm}, {"jaw_length", jaw_length_mm},
                {"safety_margin", safety_margin_mm}, {"tailstock", tailstock},
                {"tailstock_z", tailstock_z_mm}, {"tailstock_radius", tailstock_radius_mm}};
}
Workholding Workholding::from_json(const json& j) {
    Workholding w;
    if (!j.is_object() || j.empty()) return w;
    w.declared = true;
    w.kind = workholding_kind_from_string(j.value("kind", std::string("three_jaw_chuck")));
    w.grip_radius_mm = num(j.value("grip_radius", json(0.0)));
    w.body_face_z_mm = num(j.value("body_face_z", json(0.0)));
    w.jaw_length_mm = num(j.value("jaw_length", json(0.0)));
    w.safety_margin_mm = num(j.value("safety_margin", json(w.safety_margin_mm)), w.safety_margin_mm);
    w.tailstock = j.value("tailstock", false) || w.kind == WorkholdingKind::BetweenCenters;
    w.tailstock_z_mm = num(j.value("tailstock_z", json(0.0)));
    w.tailstock_radius_mm = num(j.value("tailstock_radius", json(0.0)));
    return w;
}

// ───────────────────────────────────────────────────────────── Setup/Job ──
json Setup::to_json() const {
    json ops = json::array();
    for (auto& o : operations) ops.push_back(o.to_json());
    return json{{"id", id}, {"name", name}, {"machine", machine.to_json()},
                {"stock", stock.to_json()}, {"wcs", wcs.to_json()},
                {"workholding", workholding.to_json()},
                {"model_bodies", model_bodies}, {"operations", std::move(ops)}};
}
Setup Setup::from_json(const json& j) {
    Setup s;
    s.id = j.value("id", std::string());
    s.name = j.value("name", std::string("Setup1"));
    if (j.contains("machine")) s.machine = Machine::from_json(j["machine"]);
    if (j.contains("stock")) s.stock = Stock::from_json(j["stock"]);
    if (j.contains("wcs")) s.wcs = WCS::from_json(j["wcs"]);
    if (j.contains("workholding") && j["workholding"].is_object())
        s.workholding = Workholding::from_json(j["workholding"]);
    if (j.contains("model_bodies")) for (auto& b : j["model_bodies"]) s.model_bodies.push_back(b.get<std::string>());
    if (j.contains("operations")) for (auto& o : j["operations"]) s.operations.push_back(Operation::from_json(o));
    return s;
}
json Job::to_json() const {
    json sj = json::array();
    for (auto& s : setups) sj.push_back(s.to_json());
    return json{{"id", id}, {"name", name}, {"units", units}, {"tools", tools.to_json()},
                {"setups", std::move(sj)}, {"post", post}, {"post_options", post_options}, {"part", part}};
}
Job Job::from_json(const json& j) {
    Job job;
    job.id = j.value("id", std::string());
    job.name = j.value("name", std::string("CAM Job"));
    job.units = j.value("units", std::string("mm"));
    if (j.contains("tools")) job.tools = ToolLibrary::from_json(j["tools"]);
    if (j.contains("setups")) for (auto& s : j["setups"]) job.setups.push_back(Setup::from_json(s));
    job.post = j.value("post", std::string("grbl"));
    if (j.contains("post_options") && j["post_options"].is_object()) job.post_options = j["post_options"];
    if (j.contains("part") && j["part"].is_object()) job.part = j["part"];
    return job;
}

std::string stock_problem(const Stock& s) {
    auto fmt = [](double v) {
        char b[32];
        std::snprintf(b, sizeof(b), "%g", v);
        return std::string(b);
    };
    const std::pair<const char*, double> allowances[] = {
        {"off_xy", s.off_xy}, {"off_ztop", s.off_ztop}, {"off_zbot", s.off_zbot},
        {"off_radial", s.off_radial}, {"off_axial", s.off_axial}};
    for (const auto& [name, v] : allowances)
        if (!std::isfinite(v) || v < 0) return std::string("stock ") + name + " must be >= 0 mm (got " + fmt(v) + ")";
    if (s.material.empty()) return "stock needs a material (cam_materials lists them)";
    if (s.type == StockType::Box || s.type == StockType::BoxOffset) {
        const bool unresolved = s.type == StockType::BoxOffset && s.min.x == 0 && s.min.y == 0 &&
                                s.min.z == 0 && s.max.x == 0 && s.max.y == 0 && s.max.z == 0;
        if (unresolved) return "";
        const char* axis[] = {"X", "Y", "Z"};
        const double lo[] = {s.min.x, s.min.y, s.min.z}, hi[] = {s.max.x, s.max.y, s.max.z};
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(lo[i]) || !std::isfinite(hi[i]) || !(hi[i] > lo[i]))
                return std::string("stock box has no size in ") + axis[i] + ": max " + fmt(hi[i]) +
                       " must be above min " + fmt(lo[i]);
    } else if (s.type == StockType::Cylinder ||
               (s.type == StockType::CylinderOffset && (s.radius != 0 || s.height != 0))) {
        if (!(s.radius > 0) || !std::isfinite(s.radius)) return "stock cylinder radius must be > 0 mm";
        if (!(s.height > 0) || !std::isfinite(s.height)) return "stock cylinder height must be > 0 mm";
    }
    return "";
}

std::string tool_problem(const Tool& t) {
    const std::string tn = "T" + std::to_string(t.number) + ": ";
    if (t.number < 1) return "tool number must be 1 or more (got " + std::to_string(t.number) + ")";
    if (!(t.diameter > 0) || !std::isfinite(t.diameter)) return tn + "diameter must be > 0 mm";
    if (t.corner_radius < 0 || t.corner_radius > t.diameter * 0.5 + 1e-9)
        return tn + "corner radius must be between 0 and half the diameter";
    if (t.tip_angle < 0 || t.tip_angle >= 180) return tn + "tip angle must be from 0 up to 180 degrees";
    if (t.flutes < 0) return tn + "flutes must be 0 or more";
    const std::pair<const char*, double> lengths[] = {
        {"flute length", t.flute_length}, {"shoulder length", t.shoulder_length},
        {"overall length", t.overall_length}, {"shank diameter", t.shank_diameter},
        {"holder diameter", t.holder_diameter}, {"holder length", t.holder_length}};
    for (const auto& [name, v] : lengths)
        if (!std::isfinite(v) || v < 0) return tn + name + " must be >= 0 mm";
    if (t.overall_length > 0 && t.flute_length > t.overall_length + 1e-9)
        return tn + "flute length is longer than the whole tool";
    if (t.overall_length > 0 && t.shoulder_length > t.overall_length + 1e-9)
        return tn + "shoulder length is longer than the whole tool";
    return "";
}

}  // namespace cam
}  // namespace chudware
