// Operation and setup inspectors of the Manufacture tree. The operation editor works on a copy
// of the engine's own field values and sends back only the ones that were changed.
#include "imgui.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../core/app_state.h"
#include "../../ui_theme.h"
#include "../feature_tree.h"
#include "../metrics.h"
#include "cam_internal.h"

namespace ui {
namespace camui {

namespace {

using nlohmann::json;

enum class Kind { Number, Int, Bool, Choice };

// One editable operation field. `key` is a path into the operation JSON ("heights.top").
// `ops` lists the operation types whose generator reads it; "*" is every type, a leading "-"
// every type but those listed.
struct Field {
    const char* key;
    const char* label;
    Kind kind;
    const char* unit;      // number suffix, or "value|value" for a choice ("" = automatic)
    const char* ops;
    const char* tip;
};
struct Group {
    const char* title;
    bool open;
    std::vector<Field> fields;
};

#define MESH_OPS "adaptive_clear3d pocket3d parallel3d contour3d scallop3d pencil3d radial3d spiral_finish3d"
#define RAMP_OPS "pocket2d slot adaptive2d bore2d pocket3d adaptive_clear3d"
#define LEAD_OPS "contour2d chamfer2d contour3d cut2d"
#define TURN_CUTS "turn_face turn_rough turn_finish turn_groove turn_part"

const std::vector<Group>& groups() {
    static const std::vector<Group> all = {
        {"Speeds", true, {
            {"rpm", "Spindle", Kind::Number, "rpm", "-cut2d probe", "0 = from the cutting data"},
            {"feed", "Feed", Kind::Number, "mm/min", "-cut2d", "0 = from the cutting data"},
            {"feed_rate", "Cutting feed", Kind::Number, "mm/min", "cut2d", "0 = from the cutting data"},
            {"plunge", "Plunge feed", Kind::Number, "mm/min",
             "-cut2d turn_face turn_rough turn_finish turn_thread", "0 = from the cutting data"},
            {"ramp_feed", "Ramp feed", Kind::Number, "mm/min", RAMP_OPS, "0 = from the cutting data"},
            {"surface_speed_mode", "Spindle mode", Kind::Choice, "rpm|css", TURN_CUTS,
             "css holds the surface speed as the diameter changes"},
            {"css", "Surface speed", Kind::Number, "m/min", TURN_CUTS, "0 = from the cutting data"},
            {"max_turn_rpm", "Spindle limit", Kind::Number, "rpm", TURN_CUTS, "Fastest spindle speed in css mode"},
            {"coolant", "Coolant", Kind::Choice, "off|flood|mist|air|through", "-cut2d probe",
             "Posted only when the machine has it"}}},
        {"Heights", true, {
            {"heights.top", "Top", Kind::Number, "mm", "*", "Z where cutting starts, in part coordinates"},
            {"heights.bottom", "Bottom", Kind::Number, "mm", "*", "Z where cutting ends, in part coordinates"},
            {"heights.clearance", "Clearance", Kind::Number, "mm", "*", "Z for moves between operations"},
            {"heights.retract", "Retract", Kind::Number, "mm", "*", "Z for moves within the operation"}}},
        {"Passes", true, {
            {"stepover", "Stepover", Kind::Number, "mm",
             "face pocket2d adaptive2d bore2d pocket3d adaptive_clear3d parallel3d scallop3d radial3d "
             "spiral_finish3d rotary4 multiaxis_finish turn_groove", "0 = from the cutting data"},
            {"stepdown", "Stepdown", Kind::Number, "mm",
             "face contour2d pocket2d slot adaptive2d bore2d engrave trace contour3d pocket3d "
             "adaptive_clear3d turn_face turn_rough rotary_wrap rotary4 swarf", "0 = from the cutting data"},
            {"multi_depth", "Several depths", Kind::Bool, "", "rotary_wrap swarf", "Step down by the stepdown"},
            {"stock_to_leave", "Leave on walls", Kind::Number, "mm",
             "contour2d pocket2d adaptive2d bore2d " MESH_OPS
             " rotary4 swarf multiaxis_finish turn_rough turn_finish turn_groove", "Allowance for a later finish pass"},
            {"stock_to_leave_axial", "Leave on floors", Kind::Number, "mm",
             "face contour2d pocket2d slot adaptive2d bore2d contour3d pocket3d adaptive_clear3d "
             "rotary_wrap turn_rough", "Allowance for a later finish pass"},
            {"tolerance", "Tolerance", Kind::Number, "mm",
             MESH_OPS " rotary_wrap multiaxis_finish turn_rough turn_finish", "Largest deviation from the part"},
            {"pattern", "Pattern", Kind::Choice, "zigzag|oneway", "face parallel3d", "oneway lifts and returns after every pass"},
            {"angle", "Pass angle", Kind::Number, "deg", "face parallel3d multiaxis_finish", "Direction of the passes"},
            {"direction", "Direction", Kind::Choice, "climb|conventional",
             "contour2d chamfer2d pocket2d adaptive2d bore2d thread_mill contour3d pocket3d adaptive_clear3d cut2d", ""},
            {"arc_blend_linking", "Smooth links", Kind::Bool, "", "adaptive2d pocket3d adaptive_clear3d",
             "Join passes with arcs"},
            {"finish_passes", "Spring passes", Kind::Int, "", "contour2d turn_groove", "Extra passes at final size"},
            {"passes", "Repeat cut", Kind::Int, "", "cut2d", "Passes over the same line"}}},
        {"Side, leads and tabs", false, {
            {"comp_side", "Cutter side", Kind::Choice, "outside|inside|on", "contour2d chamfer2d cut2d swarf",
             "outside keeps the part: outlines are cut outside, holes inside"},
            {"comp_in_control", "Compensate in control", Kind::Bool, "", "contour2d turn_finish",
             "The machine offsets the cutter (G41/G42)"},
            {"lead_in.type", "Lead in", Kind::Choice, "none|line|arc|tangent", LEAD_OPS, ""},
            {"lead_in.radius", "Lead in radius", Kind::Number, "mm", LEAD_OPS, ""},
            {"lead_in.length", "Lead in length", Kind::Number, "mm", LEAD_OPS " swarf", ""},
            {"lead_out.type", "Lead out", Kind::Choice, "none|line|arc|tangent", LEAD_OPS, ""},
            {"lead_out.radius", "Lead out radius", Kind::Number, "mm", LEAD_OPS, ""},
            {"lead_out.length", "Lead out length", Kind::Number, "mm", LEAD_OPS, ""},
            {"tab_count", "Holding tabs", Kind::Int, "", "contour2d", "Tabs per outline on the last depth"},
            {"tab_height", "Tab height", Kind::Number, "mm", "contour2d", ""},
            {"tab_width", "Tab width", Kind::Number, "mm", "contour2d", ""}}},
        {"Entry", false, {
            {"ramp.type", "Entry", Kind::Choice, "helix|zigzag|profile|plunge", RAMP_OPS, "How the cutter goes down into the stock"},
            {"ramp.angle", "Ramp angle", Kind::Number, "deg", RAMP_OPS, ""},
            {"ramp.diameter", "Helix diameter", Kind::Number, "mm", RAMP_OPS, "Reduced when the pocket is smaller"}}},
        {"Hole cycle", true, {
            {"cycle", "Cycle", Kind::Choice, "drill|peck|chipbreak|tap|rigidtap|ream|bore|spot|backbore", "drill", ""},
            {"cycle", "Cycle", Kind::Choice, "drill|peck|chipbreak|tap", "turn_drill", ""},
            {"peck", "Peck depth", Kind::Number, "mm", "drill turn_drill turn_part", ""},
            {"break_chip", "Chip-break lift", Kind::Number, "mm", "drill turn_drill", ""},
            {"tip_through", "Break through", Kind::Number, "mm", "drill turn_drill", "Extra depth so the tip clears the hole"},
            {"dwell", "Dwell", Kind::Number, "s", "drill turn_drill turn_groove turn_part", "Pause at the bottom"},
            {"thread_pitch", "Thread pitch", Kind::Number, "mm", "drill turn_drill", "For tapping cycles"}}},
        {"Thread", true, {
            {"thread_pitch", "Pitch", Kind::Number, "mm", "thread_mill turn_thread", ""},
            {"extra.diameter", "Major diameter", Kind::Number, "mm", "thread_mill", ""},
            {"extra.external", "External thread", Kind::Bool, "01", "thread_mill", ""},
            {"thread_depth", "Depth", Kind::Number, "mm", "turn_thread", "0 = from the pitch"},
            {"thread_passes", "Passes", Kind::Int, "", "turn_thread", "0 = automatic"},
            {"thread_starts", "Starts", Kind::Int, "", "turn_thread", ""},
            {"thread_taper", "Taper", Kind::Number, "mm", "turn_thread", "Radius change from start to end"},
            {"thread_angle", "Form angle", Kind::Number, "deg", "turn_thread", ""},
            {"infeed_angle", "Infeed angle", Kind::Number, "deg", "turn_thread", "0 = straight in"},
            {"infeed_mode", "Infeed", Kind::Choice, "constant_area|constant_depth", "turn_thread", ""},
            {"cycle", "Posted as", Kind::Choice, "|longhand", "turn_thread", "Automatic uses the controller's threading cycle"}}},
        {"Turning", true, {
            {"id_op", "Inside the bore", Kind::Bool, "", "turn_rough turn_finish turn_groove turn_thread", ""},
            {"back_turn", "Cut away from the chuck", Kind::Bool, "", "turn_rough turn_finish turn_thread", ""},
            {"turn_clearance", "Clearance", Kind::Number, "mm", TURN_CUTS " turn_drill", "Gap for moves between passes"},
            {"infeed", "Infeed per pass", Kind::Number, "mm", "turn_groove turn_thread", "0 = automatic"},
            {"chamfer", "Edge chamfer", Kind::Number, "mm", "turn_groove turn_part", ""},
            {"extra.part_x", "Part-off position", Kind::Number, "mm", "turn_part", "Z where the part is cut off"},
            {"slow_radius", "Slow inside radius", Kind::Number, "mm", "turn_part", "Reduced feed near the centre"},
            {"slow_feed_scale", "Slow feed factor", Kind::Number, "x", "turn_part", ""},
            {"cycle", "Posted as", Kind::Choice, "|canned", "turn_rough", "canned posts G71/G70 on controllers that have it"}}},
        {"Cutting head", true, {
            {"power", "Power", Kind::Number, "of 1", "cut2d", "Laser power from 0 to 1; 0 leaves it to the machine"},
            {"kerf_override", "Kerf", Kind::Number, "mm", "cut2d", "0 = the cutting head's own"},
            {"pierce_delay", "Pierce time", Kind::Number, "s", "cut2d", ""},
            {"pierce_height", "Pierce height", Kind::Number, "mm", "cut2d", ""},
            {"cut_height", "Cut height", Kind::Number, "mm", "cut2d", ""}}},
        {"This operation", true, {
            {"extra.vcarve", "V-carve", Kind::Bool, "01", "engrave", "Fill closed areas, deeper where they are wider"},
            {"extra.width", "Slot width", Kind::Number, "mm", "slot", "0 = the cutter diameter"},
            {"extra.width", "Chamfer width", Kind::Number, "mm", "chamfer2d", ""},
            {"extra.tip_offset", "Tip offset", Kind::Number, "mm", "chamfer2d", "Keeps the sharp tip off the edge"},
            {"extra.probe_dist", "Probe travel", Kind::Number, "mm", "probe", ""},
            {"extra.wrap_radius", "Cylinder radius", Kind::Number, "mm", "rotary_wrap", ""},
            {"extra.strategy", "Strategy", Kind::Choice, "finish|rough", "rotary4", ""},
            {"extra.pattern", "Pattern", Kind::Choice, "lines|spiral", "rotary4", ""},
            {"extra.stock_radius", "Stock radius", Kind::Number, "mm", "rotary4", "0 = from the stock"},
            {"extra.axis_mode", "Tool axis", Kind::Choice, "normal|toward_point|away_from_point|fixed",
             "multiaxis_finish", ""},
            {"extra.axis_point", "Axis point", Kind::Number, "vec", "multiaxis_finish", "For the two point modes"},
            {"extra.axis", "Fixed axis", Kind::Number, "vec", "multiaxis_finish", "For the fixed mode"},
            {"extra.lead_deg", "Lead angle", Kind::Number, "deg", "multiaxis_finish", ""},
            {"extra.max_tilt_deg", "Largest tilt", Kind::Number, "deg", "multiaxis_finish", ""}}},
    };
    return all;
}

bool applies(const char* ops, const std::string& type) {
    if (ops[0] == '*') return true;
    const bool except = ops[0] == '-';
    const std::string list = " " + std::string(except ? ops + 1 : ops) + " ";
    return (list.find(" " + type + " ") != std::string::npos) != except;
}

json::json_pointer pointerOf(const char* key) {
    std::string p = "/" + std::string(key);
    std::replace(p.begin(), p.end(), '.', '/');
    return json::json_pointer(p);
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    size_t at = 0;
    for (size_t bar; (bar = s.find('|', at)) != std::string::npos; at = bar + 1)
        out.push_back(s.substr(at, bar - at));
    out.push_back(s.substr(at));
    return out;
}

// The values being edited, and the operation + job revision they were read from.
struct {
    std::string op;
    int revision = -1;
    json values;
} edit;

void drawField(const Field& f) {
    const auto ptr = pointerOf(f.key);
    const json now = edit.values.contains(ptr) ? edit.values[ptr] : json();
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", f.label);
    if (f.tip[0] && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", f.tip);
    ImGui::TableNextColumn();
    ImGui::PushID(f.key);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (f.kind == Kind::Bool) {
        const bool flag = std::strcmp(f.unit, "01") == 0;   // stored as 0 | 1
        bool on = now.is_boolean() ? now.get<bool>() : now.is_number() && now.get<double>() != 0;
        if (ImGui::Checkbox("##v", &on)) edit.values[ptr] = flag ? json(on ? 1 : 0) : json(on);
    } else if (f.kind == Kind::Int) {
        int v = now.is_number() ? now.get<int>() : 0;
        if (ImGui::InputInt("##v", &v)) edit.values[ptr] = std::max(0, v);
    } else if (f.kind == Kind::Choice) {
        const std::vector<std::string> options = split(f.unit);
        const std::string value = now.is_string() ? now.get<std::string>() : options.front();
        const auto shown = [](const std::string& o) { return o.empty() ? "automatic" : o.c_str(); };
        if (ui::beginCombo("##v", shown(value))) {
            for (const std::string& o : options)
                if (ImGui::Selectable(shown(o), o == value)) edit.values[ptr] = o;
            ui::endCombo();
        }
    } else if (std::strcmp(f.unit, "vec") == 0) {
        float v[3] = {0, 0, 0};
        if (now.is_array() && now.size() == 3)
            for (int i = 0; i < 3; ++i) v[i] = now[i].get<float>();
        if (ImGui::InputFloat3("##v", v, "%.3f")) edit.values[ptr] = {v[0], v[1], v[2]};
    } else {
        double v = now.is_number() ? now.get<double>() : 0.0;
        const bool automatic = v == 0 && std::strncmp(f.tip, "0 = ", 4) == 0;
        const std::string format = automatic ? "automatic" : "%.6g " + std::string(f.unit);
        if (ImGui::InputDouble("##v", &v, 0.0, 0.0, format.c_str())) edit.values[ptr] = v;
    }
    ImGui::PopID();
}

// What the user changed, as an update_operation payload.
json changes(const json& original) {
    json out = json::object();
    for (auto it = edit.values.begin(); it != edit.values.end(); ++it)
        if (!original.contains(it.key()) || original[it.key()] != it.value()) out[it.key()] = it.value();
    return out;
}

void autofillFeeds(AppState& st, const CamSetupRow& setup, const CamOpRow& op) {
    const std::string material = setup.stock.value("material", std::string("aluminum"));
    const std::string id = op.id;
    callAsync(st, "cam_feeds",
              {{"doc_id", docId()}, {"setup_id", setup.id},
               {"tool_number", edit.values.value("tool_number", op.tool_number)}, {"material", material}},
              "looking up feeds...", [id, material](const json& r) {
        if (edit.op != id) return;
        for (const char* key : {"rpm", "feed", "plunge", "stepover", "stepdown"})
            if (r.contains(key) && r[key].is_number()) edit.values[key] = r[key];
        setStatus("feeds filled from the cutting data (" + material + "); Apply keeps them");
    });
}

}  // namespace

bool beginFieldTable(const char* id) {
    if (!ImGui::BeginTable(id, 2)) return false;
    ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthStretch, 0.36f);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.64f);
    return true;
}

void drawOperationInspector(AppState& st) {
    const CamSetupRow* setupRow = selectedSetup();
    const CamOpRow* opRow = selectedOp();
    if (!setupRow || !opRow || !opRow->detail.is_object()) return;
    const CamSetupRow setup = *setupRow;   // an edit below reloads the rows
    const CamOpRow op = *opRow;
    if (edit.op != op.id || edit.revision != mirror().revision()) {
        edit.op = op.id;
        edit.revision = mirror().revision();
        edit.values = op.detail;
    }

    fmSectionDivider("Operation");
    char name[96];
    std::snprintf(name, sizeof(name), "%s", edit.values.value("name", std::string()).c_str());
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##cam_op_name", op.type.c_str(), name, sizeof(name)))
        edit.values["name"] = std::string(name);

    // Tool
    const int number = edit.values.value("tool_number", 0);
    std::string toolLabel = "T" + std::to_string(number) + "  (not in the job)";
    for (const auto& t : mirror().tools())
        if (t.number == number) toolLabel = "T" + std::to_string(number) + "  " + t.name;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ui::beginCombo("##cam_op_tool", toolLabel.c_str())) {
        for (const auto& t : mirror().tools()) {
            const std::string label = "T" + std::to_string(t.number) + "  " + t.name;
            if (ImGui::Selectable(label.c_str(), t.number == number)) edit.values["tool_number"] = t.number;
        }
        ui::endCombo();
    }

    const json patch = changes(op.detail);
    const float gap = ui::metrics::camBtnGap();
    const ImVec2 half((ImGui::GetContentRegionAvail().x - gap) * 0.5f, ui::metrics::camBtnH());
    const bool wait = busy();
    if (wait) ImGui::BeginDisabled();
    const bool noFeeds = op.type == "probe";
    if (noFeeds) ImGui::BeginDisabled();
    if (ImGui::Button("Fill feeds", half)) autofillFeeds(st, setup, op);
    if (noFeeds) ImGui::EndDisabled();
    ImGui::SameLine(0.0f, gap);
    if (patch.empty()) ImGui::BeginDisabled();
    if (ImGui::Button("Apply##op", half) &&
        applyOps(st, json::array({{{"op", "update_operation"}, {"op_id", op.id}, {"operation", patch}}}))) {
        selectOp(op.id);
        setStatus("operation updated — regenerate required");
    }
    if (patch.empty()) ImGui::EndDisabled();
    if (wait) ImGui::EndDisabled();

    for (const Group& group : groups()) {
        const bool any = std::any_of(group.fields.begin(), group.fields.end(),
                                     [&](const Field& f) { return applies(f.ops, op.type); });
        if (!any) continue;
        if (!ImGui::CollapsingHeader(group.title, group.open ? ImGuiTreeNodeFlags_DefaultOpen : 0)) continue;
        if (beginFieldTable(group.title)) {
            for (const Field& f : group.fields)
                if (applies(f.ops, op.type)) drawField(f);
            ImGui::EndTable();
        }
    }
}

// ───────────────────────────────────────────────────────────────── setup ──
namespace {

struct {
    std::string setup;
    int revision = -1;
    char name[64] = "";
    int offset = 54;
    int offsetSub = 0;
    bool held = false;       // workholding declared
    int hold = 0;
    float grip = 0, face = 0, jaw = 0, margin = 2;
    bool tailstock = false;
    float tailZ = 0, tailR = 0;
} se;

const char* const kHolds[] = {"three_jaw_chuck", "four_jaw_chuck", "collet", "between_centers"};
const char* const kHoldNames[] = {"3-jaw chuck", "4-jaw chuck", "Collet", "Between centres"};

struct {
    std::vector<json> rows;
    bool asked = false;
    int pick = -1;
} templates;

float numberOf(const json& j, const char* key, float fallback = 0) {
    return j.is_object() && j.contains(key) && j[key].is_number() ? j[key].get<float>() : fallback;
}

void loadSetup(const CamSetupRow& s) {
    if (se.setup == s.id && se.revision == mirror().revision()) return;
    se.setup = s.id;
    se.revision = mirror().revision();
    std::snprintf(se.name, sizeof(se.name), "%s", s.name.c_str());
    se.offset = (int)numberOf(s.wcs, "offset", 54);
    se.offsetSub = (int)numberOf(s.wcs, "offset_sub");
    const json& w = s.workholding;
    se.held = w.is_object() && !w.empty();
    se.hold = 0;
    const std::string kind = se.held ? w.value("kind", std::string()) : std::string();
    for (int i = 0; i < 4; ++i) if (kind == kHolds[i]) se.hold = i;
    se.grip = numberOf(w, "grip_radius");
    se.face = numberOf(w, "body_face_z");
    se.jaw = numberOf(w, "jaw_length");
    se.margin = numberOf(w, "safety_margin", 2);
    se.tailstock = se.held && w.value("tailstock", false);
    se.tailZ = numberOf(w, "tailstock_z");
    se.tailR = numberOf(w, "tailstock_radius");
}

void labelCell(const char* text) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", text);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
}
void lengthCell(const char* label, const char* id, float* v) {
    labelCell(label);
    ImGui::InputFloat(id, v, 0.0f, 0.0f, "%.2f mm");
}

void drawTemplates(AppState& st, const CamSetupRow& s) {
    if (!templates.asked) {
        templates.asked = true;
        st.rpc.call("cam_library_list", {{"kind", "template"}}, [](const core::RpcResult& r) {
            templates.rows.clear();
            if (r.ok && r.result.contains("templates"))
                for (const auto& t : r.result["templates"]) templates.rows.push_back(t);
        });
    }
    if (templates.rows.empty()) return;
    const auto label = [](const json& t) {
        return t.value("name", std::string()) + "  (" + t.value("operation_type", std::string()) + ")";
    };
    const bool picked = templates.pick >= 0 && templates.pick < (int)templates.rows.size();
    fmSectionDivider("Operation from a template");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.7f);
    if (ui::beginCombo("##cam_template", picked ? label(templates.rows[templates.pick]).c_str()
                                                : "Choose a template…")) {
        for (int i = 0; i < (int)templates.rows.size(); ++i)
            if (ImGui::Selectable(label(templates.rows[i]).c_str(), i == templates.pick)) templates.pick = i;
        ui::endCombo();
    }
    ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
    if (!picked) ImGui::BeginDisabled();
    if (ImGui::Button("Add##template", ImVec2(-FLT_MIN, 0))) {
        const json entry = templates.rows[templates.pick];
        std::string part, title;
        if (sourcePart(st, part, title)) {
            json p{{"doc_id", docId()}, {"part_doc_id", part}, {"template", entry["id"]},
                   {"setup_id", s.id}, {"part", {{"doc_id", part}, {"name", title}}}};
            callAsync(st, "cam_auto_operation", std::move(p), "adding " + label(entry) + "...",
                      [&st, entry](const json& r) {
                reload(st);
                if (r.contains("op_ids") && !r["op_ids"].empty()) selectOp(r["op_ids"].back());
                setStatus("added from template " + entry.value("name", std::string()));
            });
        }
    }
    if (!picked) ImGui::EndDisabled();
}

}  // namespace

void drawSetupInspector(AppState& st) {
    const CamSetupRow* row = selectedSetup();
    if (!row || selectedOp()) return;
    const CamSetupRow s = *row;
    loadSetup(s);
    fmSectionDivider("Setup");
    const bool lathe = s.machine == "lathe" || s.machine == "millturn";
    if (beginFieldTable("##cam_setup_fields")) {
        labelCell("Name");
        ImGui::InputText("##setup_name", se.name, sizeof(se.name));
        labelCell("Work offset");
        const std::string shown = se.offsetSub > 0 ? "G54.1 P" + std::to_string(se.offsetSub)
                                                   : "G" + std::to_string(se.offset);
        if (ui::beginCombo("##setup_offset", shown.c_str())) {
            for (int g = 54; g <= 59; ++g)
                if (ImGui::Selectable(("G" + std::to_string(g)).c_str(), se.offsetSub == 0 && se.offset == g)) {
                    se.offset = g;
                    se.offsetSub = 0;
                }
            ui::endCombo();
        }
        if (lathe) {
            labelCell("Held in");
            if (ui::beginCombo("##setup_hold", se.held ? kHoldNames[se.hold] : "Not set")) {
                if (ImGui::Selectable("Not set", !se.held)) se.held = false;
                for (int i = 0; i < 4; ++i)
                    if (ImGui::Selectable(kHoldNames[i], se.held && se.hold == i)) {
                        se.held = true;
                        se.hold = i;
                    }
                ui::endCombo();
            }
            if (se.held) {
                lengthCell("Grip radius", "##grip", &se.grip);
                lengthCell("Chuck face Z", "##chuck_z", &se.face);
                lengthCell("Jaw length", "##jaw", &se.jaw);
                lengthCell("Safety margin", "##hold_margin", &se.margin);
                labelCell("Tailstock");
                ImGui::Checkbox("##tailstock", &se.tailstock);
                if (se.tailstock) {
                    lengthCell("Tailstock Z", "##tail_z", &se.tailZ);
                    lengthCell("Tailstock radius", "##tail_r", &se.tailR);
                }
            }
        }
        ImGui::EndTable();
    }
    if (lathe && !se.held)
        ImGui::TextWrapped("Set how the bar is held and turning stops short of the chuck.");

    const float gap = ui::metrics::camBtnGap();
    const ImVec2 half((ImGui::GetContentRegionAvail().x - gap) * 0.5f, ui::metrics::camBtnH());
    const bool wait = busy();
    if (wait) ImGui::BeginDisabled();
    if (ImGui::Button("Apply##setup", half)) {
        json wcs = s.wcs.is_object() ? s.wcs : json::object();
        wcs["offset"] = se.offset;
        wcs["offset_sub"] = se.offsetSub;
        json op{{"op", "update_setup"}, {"setup_id", s.id}, {"name", std::string(se.name)}, {"wcs", wcs}};
        if (lathe)
            op["workholding"] = !se.held ? json::object() : json{
                {"kind", kHolds[se.hold]}, {"grip_radius", se.grip}, {"body_face_z", se.face},
                {"jaw_length", se.jaw}, {"safety_margin", se.margin}, {"tailstock", se.tailstock},
                {"tailstock_z", se.tailZ}, {"tailstock_radius", se.tailR}};
        if (applyOps(st, json::array({op}))) setStatus("setup updated — regenerate required");
    }
    ImGui::SameLine(0.0f, gap);
    if (ImGui::Button("Delete setup", half) &&
        applyOps(st, json::array({{{"op", "remove_setup"}, {"setup_id", s.id}}})))
        setStatus("removed " + s.name + " (Ctrl+Z brings it back)");
    drawTemplates(st, s);
    if (wait) ImGui::EndDisabled();
}

}  // namespace camui
}  // namespace ui
