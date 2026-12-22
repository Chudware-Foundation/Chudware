// Integrated Manufacture/CAM workspace controls and native viewport overlay state.
#include "imgui.h"

#include "cam_panel.h"
#include "cam_mirror.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include <utility>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "../../app_commands.h"
#include "../../core/app_state.h"
#include "../../ui_theme.h"
#include "../../mesh.h"
#include "../feature_tree.h"
#include "../metrics.h"
#include "../settings_model.h"

namespace ui {

namespace {

struct CamUI {
    CamMirror mirror;
    std::string docId;
    std::string sourceDocId;           // pinned Part doc used by every later extraction
    std::string sourceModel;
    nlohmann::json lastExtract;
    bool backplot = true;
    bool showStock = false;
    int selSetup = 0;
    int selOp = -1;
    int selTool = -1;
    int selKind = 0;                   // 1=job 2=job setup 3=stock 4=setup 5=op 6=tool 7=model

    std::vector<std::string> dialects;
    bool dialectsInflight = false;
    double dialectsNextTry = 0.0;
    int postIdx = -1;
    bool flavorPopup = false;
    bool postPending = false;          // partial NC stays inaccessible until explicit approval
    bool postDialogOpen = false;
    std::string pendingGcode;
    std::string pendingDialect;
    nlohmann::json pendingWarnings;
    int pendingGen = 0;
    int pendingRevision = -1;
    std::string pendingDocId;
    bool pendingDownloadOnWeb = false;
    nlohmann::json exportedWarnings;
    bool exportedIncomplete = false;

    int rpcInflight = 0;
    int rpcGen = 0;                    // drops callbacks after a job switch
    int generatedRev = -1;
    int genWarnings = 0;
    int pipeStage = 0;                 // 1/2/3 full pipeline; 4 sim-after-generate; 5 post-after

    std::string gcode;
    std::string gcodePath;
    nlohmann::json sim;
    nlohmann::json audit;
    bool auditInflight = false;
    std::string status;

    std::vector<nlohmann::json> simFrames;
    std::vector<double> simFrameT;
    bool framesClamped = false;
    double playT = 0.0;
    bool playing = false;
    float playSpeed = 1.0f;
    int curFrame = -1;
    Mesh frameMesh;
    bool frameMeshValid = false;
    int simGen = 0;

    bool optGouge = true;
    bool optRapid = true;
    bool optHolder = false;
    float optRes = 0.5f;

    char opName[64] = "";
    float fStepover = 0.0f, fStepdown = 0.0f, fStockLeave = 0.0f;
    float fFeed = 0.0f, fRpm = 0.0f;
    float hTop = 0.0f, hBottom = 0.0f, hClear = 0.0f, hRetract = 0.0f;
    std::string loadedSetupId;
    std::string loadedOpId;
    int loadedOpRevision = -1;

    // Machine inspector (Job Setup / setup rows): library machine, toolhead, editable copy.
    struct MachineChoice {
        std::string id, name, post;
        bool verified = false;
        std::vector<std::pair<std::string, std::string>> heads;   // id, label
    };
    std::vector<MachineChoice> machines;
    bool machinesInflight = false;
    double machinesNextTry = 0.0;
    int machineIdx = -1;
    int headIdx = 0;                   // 0 = the profile's default toolhead
    std::string detailId;              // library machine the edit buffers hold
    bool detailInflight = false;
    char mName[64] = "";
    float mTravel[3] = {0.0f, 0.0f, 0.0f};
    float mMinRpm = 0.0f, mMaxRpm = 0.0f, mFeed = 0.0f, mRapidXY = 0.0f, mRapidZ = 0.0f;
    int mPostIdx = -1;
    std::string machineNote;
    std::string wantMachine, wantHead;  // shot-only selection, resolved when the list arrives
    bool openCustomize = false;

    // Cutter editor (Tools rows).
    int activeTool = 0;                // T number new operations use (0 = pick by type)
    int loadedTool = -1;               // T number + revision the edit buffers hold
    int loadedToolRevision = -1;
    bool toolInches = false;
    char tName[64] = "";
    int tType = 0;
    int tFlutes = 2;
    float tDia = 0, tCorner = 0, tTip = 0, tFlute = 0, tShoulder = 0, tOverall = 0, tShank = 0;
    float tHolderD = 0, tHolderL = 0;
    char libQuery[64] = "";
    nlohmann::json libResults = nlohmann::json::array();
    bool libInflight = false;

    // Stock editor (Stock Setup row) for the selected setup.
    std::string loadedStockSetup;
    int loadedStockRevision = -1;
    int sKind = 0;                     // 0 part + allowance, 1 fixed box, 2 fixed cylinder
    float sOffXY = 0, sOffTop = 0, sOffBot = 0;
    float sMin[3] = {0, 0, 0}, sSize[3] = {0, 0, 0};
    float sBase[3] = {0, 0, 0}, sRadius = 0, sHeight = 0;
    int sMaterial = -1;
    int sZero = 0;                     // program zero preset (0 = leave the work offset alone)
    char stockName[64] = "";
    std::vector<std::pair<std::string, std::string>> materials;   // id, name
    bool materialsInflight = false;
    std::vector<std::pair<std::string, std::string>> savedStocks; // id, name
    bool savedStocksInflight = false;
    bool savedStocksLoaded = false;
    int savedStockIdx = -1;
    bool scrollToEditor = false;       // shot-only: bring the opened editor into view
};
CamUI g;

bool camBusy() { return g.rpcInflight > 0 || g.auditInflight || g.postPending; }
void camBeginRpc() { ++g.rpcInflight; }
void camEndRpc() { if (g.rpcInflight > 0) --g.rpcInflight; }

void doSimulate(AppState& st);
void doPost(AppState& st);
void selectToolNumber(int number);
int nextToolNumber();

void resetOpBuffers() {
    g.loadedSetupId.clear();
    g.loadedOpId.clear();
    g.loadedOpRevision = -1;
}

void clearPendingPost() {
    g.postPending = false;
    g.postDialogOpen = false;
    g.pendingGcode.clear();
    g.pendingDialect.clear();
    g.pendingWarnings = nlohmann::json();
    g.pendingDocId.clear();
}

void clearSimulationAndOutput() {
    g.gcode.clear();
    g.gcodePath.clear();
    clearPendingPost();
    g.exportedWarnings = nlohmann::json();
    g.exportedIncomplete = false;
    g.sim = nlohmann::json();
    g.audit = nlohmann::json();
    ++g.simGen;
    g.simFrames.clear();
    g.simFrameT.clear();
    g.framesClamped = false;
    g.playT = 0.0;
    g.playing = false;
    g.curFrame = -1;
    g.frameMeshValid = false;
}

void clearDownstreamArtifacts() {
    g.generatedRev = -1;
    g.genWarnings = 0;
    g.mirror.clearToolpaths();
    clearSimulationAndOutput();
}

void syncPostIndex() {
    g.postIdx = -1;
    for (int i = 0; i < (int)g.dialects.size(); ++i) {
        if (g.dialects[i] == g.mirror.post()) {
            g.postIdx = i;
            break;
        }
    }
}

// Resolve the pinned source Part. The first extraction pins the active Part; tab changes cannot
// silently redirect later operation geometry to another document.
bool activePartDoc(AppState& st, std::string& docId, std::string& title) {
    if (!g.sourceDocId.empty()) {
        for (const auto& tab : st.docTabs) {
            if (tab.kind == AppState::DocTab::TabKind::Part && tab.docId == g.sourceDocId) {
                docId = tab.docId;
                title = tab.title.empty() ? tab.docId : tab.title;
                return true;
            }
        }
        g.status = "source part is no longer open";
        return false;
    }
    if (st.activeTab < 0 || st.activeTab >= (int)st.docTabs.size()) {
        g.status = "no active part";
        return false;
    }
    const auto& tab = st.docTabs[st.activeTab];
    if (tab.kind != AppState::DocTab::TabKind::Part || tab.docId.empty()) {
        g.status = "active tab is not a Part document";
        return false;
    }
    g.sourceDocId = tab.docId;
    g.sourceModel = tab.title.empty() ? tab.docId : tab.title;
    docId = g.sourceDocId;
    title = g.sourceModel;
    return true;
}

// ---- RPC helpers ----
// Fast tree mutations (cam_new / cam_apply_ops / cam_tree) stay sync — they're cheap. Long
// work (extract/generate/simulate/post) goes through st.rpc.call (see refreshDialects).
bool camCall(AppState& st, const char* method, const nlohmann::json& params, nlohmann::json& out) {
    std::string err;
    bool ok = st.worker.call(method, params, out, err);
    if (!ok) {
        g.status = std::string(method) + ": " + (err.empty() ? std::string("failed") : err);
    }
    return ok;
}

// Async and cooldown-guarded: no worker call is issued from a per-frame draw path.
void refreshDialects(AppState& st) {
    if (!g.dialects.empty() || g.dialectsInflight) return;
    if (ImGui::GetTime() < g.dialectsNextTry) return;
    g.dialectsInflight = true;
    st.rpc.call("cam_post_dialects", nlohmann::json::object(), [](const core::RpcResult& r) {
        g.dialectsInflight = false;
        if (r.ok && r.result.contains("dialects") && r.result["dialects"].is_array()) {
            for (const auto& d : r.result["dialects"]) {
                const std::string id = d.value("id", std::string());
                if (!id.empty()) g.dialects.push_back(id);
            }
            syncPostIndex();
        }
        if (g.dialects.empty()) g.dialectsNextTry = ImGui::GetTime() + 10.0;
    });
}

void loadTree(const nlohmann::json& r) {
    clearDownstreamArtifacts();
    g.mirror.loadTree(r);
    const int setupCount = static_cast<int>(g.mirror.setups().size());
    g.selSetup = setupCount ? std::clamp(g.selSetup, 0, setupCount - 1) : 0;
    syncPostIndex();
    resetOpBuffers();
}

bool ensureJob(AppState& st) {
    if (!g.docId.empty()) return true;
    nlohmann::json r;
    if (!camCall(st, "cam_new", {{"name", "CAM Job"}, {"post", "grbl"}}, r)) return false;
    g.docId = r.value("doc_id", std::string());
    loadTree(r);
    return !g.docId.empty();
}

nlohmann::json applyOps(AppState& st, const nlohmann::json& ops) {
    nlohmann::json r;
    if (g.docId.empty()) {
        g.status = "no CAM job";
        return r;
    }
    if (camBusy()) {
        g.status = "CAM busy — mutation not applied";
        return r;
    }
    const int baseRevision = g.mirror.revision();
    if (baseRevision < 0) {
        g.status = "CAM tree has no revision";
        return r;
    }
    if (camCall(st, "cam_apply_ops",
                {{"doc_id", g.docId}, {"base_revision", baseRevision}, {"ops", ops}}, r))
        loadTree(r);
    return r;
}

// Server-side export+extract (cam_extract_from_doc). Never ships a client temp path — web and
// desktop share one path. `done` runs on the GL thread inside rpc.drain(); may be empty on fail.
using ExtractDone = std::function<void(const nlohmann::json& out)>;
void extractFromDoc(AppState& st, const std::string& kind, double zRel, ExtractDone done) {
    std::string partId, title;
    if (!activePartDoc(st, partId, title)) {
        if (done) done(nlohmann::json::object());
        return;
    }
    g.sourceModel = title;
    nlohmann::json params = {{"doc_id", partId}, {"kind", kind}, {"deflection", 0.1}};
    if (kind == "section") params["z_rel"] = zRel;
    camBeginRpc();
    g.status = "extracting " + kind + "...";
    const int gen = g.rpcGen;
    st.rpc.call("cam_extract_from_doc", std::move(params),
                [done = std::move(done), gen](const core::RpcResult& r) {
        camEndRpc();
        if (gen != g.rpcGen) return;  // job was replaced while we were out
        nlohmann::json out;
        if (!r.ok) {
            g.status = std::string("cam_extract_from_doc: ") +
                       (r.err.empty() ? std::string("failed") : r.err);
        } else if (r.result.is_object() && r.result.contains("error") &&
                   !r.result["error"].is_null()) {
            g.status = r.result.value("error", std::string("extract failed"));
        } else if (r.result.is_object()) {
            out = r.result;
        } else {
            g.status = "cam_extract_from_doc: bad response";
        }
        if (done) done(out);
    });
}

const char* setupId() {
    if (g.selSetup >= 0 && g.selSetup < (int)g.mirror.setups().size())
        return g.mirror.setups()[g.selSetup].id.c_str();
    return "";
}

std::string currentDialect() {
    if (g.postIdx >= 0 && g.postIdx < (int)g.dialects.size()) return g.dialects[g.postIdx];
    if (!g.mirror.post().empty()) return g.mirror.post();
    return "grbl";
}

// Write g.gcode to a desktop temp .nc (no-op on web — use downloadGcode instead).
void writeGcodeFile(const std::string& dialect) {
#ifndef __EMSCRIPTEN__
    std::filesystem::path p =
        std::filesystem::temp_directory_path() / ("chudware_cam." + dialect + ".nc");
    std::ofstream f(p);
    if (f) {
        f << g.gcode;
        g.gcodePath = p.string();
    }
#else
    (void)dialect;
    g.gcodePath.clear();
#endif
}
void downloadGcode();

// Core keeps CAM warnings as strings ("operation <id>: <error>"); accept structured
// warnings too so the operation and failure remain visible if an RPC provides them.
const nlohmann::json* camWarnings(const nlohmann::json& result) {
    if (!result.is_object() || !result.contains("warnings") ||
        !result["warnings"].is_array() || result["warnings"].empty()) return nullptr;
    return &result["warnings"];
}

bool camIncomplete(const nlohmann::json& result) {
    if (!result.is_object()) return false;
    if (result.value("incomplete", false)) return true;
    if (!result.contains("warnings")) return false;
    const auto& warnings = result["warnings"];
    return warnings.is_string() ? !warnings.get_ref<const std::string&>().empty()
                                : !warnings.empty();
}

void drawCamWarning(const nlohmann::json& warning) {
    if (warning.is_string()) {
        ImGui::BulletText("%s", warning.get_ref<const std::string&>().c_str());
    } else if (warning.is_object()) {
        const std::string op = warning.value("op", std::string("unknown"));
        const std::string error = warning.value(
            "error", warning.value("warning", std::string("generation failed")));
        ImGui::BulletText("operation %s: %s", op.c_str(), error.c_str());
    } else {
        ImGui::BulletText("%s", ui::form::inlineText(warning).c_str());
    }
}

void adoptPostResult(const nlohmann::json& result, const std::string& dialect,
                     bool pipeline, bool downloadOnWeb, int gen, const std::string& docId) {
    g.pipeStage = 0;
    g.gcode.clear();
    g.gcodePath.clear();
    g.audit = nlohmann::json();
    g.exportedWarnings = nlohmann::json();
    g.exportedIncomplete = false;
    if (!result.is_object() || !result.value("ok", true)) {
        g.status = "cam_post: " + (result.is_object()
                       ? result.value("error", std::string("post failed"))
                       : std::string("bad response"));
        return;
    }
    const std::string code = result.value("gcode", std::string());
    if (camIncomplete(result)) {
        g.postPending = true;
        g.postDialogOpen = true;
        g.pendingGcode = code;
        g.pendingDialect = dialect;
        if (result.contains("warnings") && result["warnings"].is_array())
            g.pendingWarnings = result["warnings"];
        else if (result.contains("warnings") && !result["warnings"].is_null() &&
                 !(result["warnings"].is_string() &&
                   result["warnings"].get_ref<const std::string&>().empty()))
            g.pendingWarnings = nlohmann::json::array({result["warnings"]});
        else
            g.pendingWarnings = nlohmann::json::array();
        g.pendingGen = gen;
        g.pendingRevision = g.mirror.revision();
        g.pendingDocId = docId;
        g.pendingDownloadOnWeb = downloadOnWeb;
        g.status = "INCOMPLETE post — review dropped operations before export";
        return;
    }
    if (code.empty()) {
        g.status = "cam_post: no G-code returned";
        return;
    }
    g.gcode = code;
    writeGcodeFile(dialect);
    g.status = pipeline ? "pipeline done: generated + simulated + posted " + dialect
                        : "posted " + dialect + " (" +
                          std::to_string(result.value("line_count", 0)) + " lines)";
#ifdef __EMSCRIPTEN__
    if (downloadOnWeb) downloadGcode();
#endif
}


// Browser Blob download of in-memory gcode (web) / ensure temp file exists (desktop).
void downloadGcode() {
    if (g.postPending) {
        g.status = "Review incomplete post before downloading";
        return;
    }
    if (g.gcode.empty()) {
        g.status = "no G-code — Post first";
        return;
    }
    const std::string dialect = currentDialect();
    const std::string fname = "chudware_cam." + dialect + ".nc";
#ifdef __EMSCRIPTEN__
    EM_ASM({
        var text = UTF8ToString($0);
        var name = UTF8ToString($1);
        var blob = new Blob([text], {type: 'text/plain'});
        var url = URL.createObjectURL(blob);
        var a = document.createElement('a');
        a.href = url;
        a.download = name;
        document.body.appendChild(a);
        a.click();
        setTimeout(function() {
            document.body.removeChild(a);
            URL.revokeObjectURL(url);
        }, 0);
    }, g.gcode.c_str(), fname.c_str());
    g.status = "downloaded " + fname + (g.exportedIncomplete ? " (INCOMPLETE)" : "");
#else
    if (g.gcodePath.empty()) writeGcodeFile(dialect);
    g.status = (g.gcodePath.empty() ? ("G-code ready (" + fname + ")")
                                    : ("saved " + g.gcodePath)) +
               (g.exportedIncomplete ? " (INCOMPLETE)" : "");
#endif
}

// Where each kind of operation starts and stops, in part Z. Facing removes the stock left above the
// part; chamfers and engraving stay near its top; the rest cut through it unless told otherwise.
nlohmann::json opHeights(const std::string& type, const nlohmann::json& bbox) {
    const double zmin = bbox["min"][2].get<double>(), zmax = bbox["max"][2].get<double>();
    double top = zmax, bottom = zmin;
    if (type == "face") { top = zmax + 1.0; bottom = zmax; }
    else if (type == "chamfer2d") bottom = zmax - 1.0;
    else if (type == "engrave") bottom = zmax - 0.5;
    return {{"top", top}, {"bottom", bottom}, {"clearance", zmax + 15.0}, {"retract", zmax + 5.0}};
}

constexpr double kMaxDrillDia = 13.0;  // mm; a wider hole is bored with an end mill

// The library tool that fits: a drill of exactly `dia`, or (drill=false) a mill narrower than the
// `dia` hole. Adds one to `batch` when the library has none. `nextNumber` numbers added tools.
int holeTool(bool drill, double dia, int preferred, int& nextNumber, nlohmann::json& batch,
             std::map<double, int>& added) {
    int fallback = 0;
    for (const auto& t : g.mirror.tools()) {
        const bool fits = drill ? t.type == "drill" && std::fabs(t.diameter - dia) < 0.05
                                : t.type.rfind("endmill", 0) == 0 && t.diameter < dia * 0.8;
        if (fits && t.number == preferred) return t.number;
        if (fits && fallback == 0) fallback = t.number;
    }
    if (fallback) return fallback;
    const double want = drill ? dia : 6.0;
    int& n = added[drill ? want : -want];
    if (n) return n;
    n = nextNumber++;
    char name[48];
    std::snprintf(name, sizeof name, drill ? "%gmm drill" : "%gmm flat endmill", want);
    batch.push_back({{"op", "add_tool"},
                     {"tool", {{"number", n}, {"type", drill ? "drill" : "endmill_flat"},
                               {"diameter", want}, {"flutes", drill ? 2 : 3}, {"name", name}}}});
    return n;
}

// Add an operation of `type`, pulling geometry via server-side extract (async).
void addOperation(AppState& st, const std::string& type, int toolNumber) {
    if (!ensureJob(st)) return;
    if (g.mirror.setups().empty()) { g.status = "add a setup first"; return; }
    if (camBusy()) { g.status = "CAM busy"; return; }
    const std::string sid = setupId();

    const bool is3d = type.rfind("parallel", 0) == 0 || type.rfind("contour3", 0) == 0 ||
                      type.rfind("scallop", 0) == 0 || type.rfind("pencil", 0) == 0 ||
                      type.rfind("pocket3", 0) == 0 || type.rfind("adaptive_clear", 0) == 0 ||
                      type.rfind("radial", 0) == 0 || type.rfind("spiral", 0) == 0;
    const bool isTurn = type.rfind("turn", 0) == 0;
    const bool isDrill = (type == "drill" || type == "thread_mill");
    const bool isCut = (type == "cut2d");
    const bool isFace = (type == "face");
    const bool isPocket = (type == "pocket2d" || type == "adaptive2d");

    // Geometry kind for this op. Face uses stock top automatically (no extract for geom).
    std::string kind = "section";
    double zRel = 0.5;  // the part's outline half way up
    if (type == "chamfer2d" || type == "engrave") zRel = 0.999;  // edges at the top face
    if (is3d) kind = "mesh";
    else if (isTurn) kind = "profile";
    else if (isDrill) kind = "holes";
    else if (isPocket) kind = "pockets";
    else if (isFace) kind = "stock";  // only need bbox for cut depth

    AppState* stp = &st;
    auto finish = [stp, type, toolNumber, sid, is3d, isTurn, isDrill, isCut, isFace, isPocket](
                      const nlohmann::json& ex) {
        if (!ex.empty()) g.lastExtract = ex;
        if (!ex.contains("bbox")) return;  // extractFromDoc already said why

        nlohmann::json geom = nlohmann::json::object();
        const nlohmann::json heights = opHeights(type, ex["bbox"]);
        // Each entry becomes one operation: pockets and holes stop at their own depths.
        struct Part { nlohmann::json geom; double bottom; double holeDia = 0.0; };
        std::vector<Part> parts;
        int skippedHoles = 0;

        if (is3d) {
            if (ex.contains("mesh")) geom["mesh"] = ex["mesh"];
        } else if (isTurn) {
            if (ex.contains("profile")) geom["profile"] = ex["profile"];
        } else if (isDrill) {
            const auto mm3 = [](double v) { return std::round(v * 1e3) / 1e3; };
            std::map<std::pair<double, double>, nlohmann::json> groups;  // (diameter, bottom) -> points
            for (const auto& h : ex.value("holes", nlohmann::json::array())) {
                if (!h.value("top_accessible", false)) { ++skippedHoles; continue; }
                groups[{mm3(h["dia"].get<double>()),
                        mm3(h["z"].get<double>() - h["depth"].get<double>())}]
                    .push_back({h["x"], h["y"], h["z"]});
            }
            if (groups.empty()) { g.status = "no round holes accessible from +Z in this setup"; return; }
            for (auto& [key, points] : groups)
                parts.push_back({{{"points", points}}, key.second, key.first});
        } else if (isPocket) {
            for (const auto& p : ex.value("pockets", nlohmann::json::array()))
                parts.push_back({{{"regions", nlohmann::json::array({p})}}, p["z"].get<double>()});
            if (parts.empty()) { g.status = "no enclosed pocket with a flat floor in this part"; return; }
        } else if (!isFace) {
            if (ex.contains("regions")) {
                if (isCut) {
                    nlohmann::json contours = nlohmann::json::array();
                    for (auto& reg : ex["regions"])
                        if (reg.contains("outer")) contours.push_back(reg["outer"]);
                    geom["contours"] = contours;
                } else {
                    geom["regions"] = ex["regions"];
                    // The outline only: a wall inside it can stop at a pocket floor.
                    if (type == "contour2d")
                        for (auto& reg : geom["regions"]) reg["holes"] = nlohmann::json::array();
                }
            }
        }
        if (parts.empty()) parts.push_back({geom, heights["bottom"].get<double>()});

        nlohmann::json batch = nlohmann::json::array();
        int nextTool = 1;
        for (const auto& t : g.mirror.tools()) nextTool = std::max(nextTool, t.number + 1);
        std::map<double, int> addedTools;
        for (auto& part : parts) {
            nlohmann::json op = {{"type", type}, {"tool_number", toolNumber}, {"heights", heights}};
            op["heights"]["bottom"] = part.bottom;
            if (!part.geom.empty()) op["geometry"] = part.geom;
            if (type == "drill") {
                const bool drill = part.holeDia <= kMaxDrillDia;
                op["tool_number"] = holeTool(drill, part.holeDia, toolNumber, nextTool, batch, addedTools);
                if (drill) op["cycle"] = "peck";
                else { op["type"] = "bore2d"; op["geometry"]["diameter"] = part.holeDia; }
            }
            batch.push_back({{"op", "add_operation"}, {"setup_id", sid}, {"operation", op}});
        }
        nlohmann::json r = applyOps(*stp, batch);
        if (r.contains("revision")) {
            g.status = "added " + type;
            if (skippedHoles)
                g.status += ", skipped " + std::to_string(skippedHoles) + " hole(s) inaccessible from +Z";
            if (!g.mirror.setups().empty()) {
                // selSetup may have shifted; clamp then select last op on that setup.
                if (g.selSetup < 0 || g.selSetup >= (int)g.mirror.setups().size())
                    g.selSetup = (int)g.mirror.setups().size() - 1;
                g.selOp = (int)g.mirror.setups()[g.selSetup].ops.size() - 1;
                resetOpBuffers();
            }
        }
    };

    // Reuse a prior full extract when the op only needs stock bbox (face) and we already have it.
    if (isFace && g.lastExtract.contains("bbox")) {
        finish(g.lastExtract);
        return;
    }
    extractFromDoc(st, kind, zRel, finish);
}

void doGenerate(AppState& st) {
    if (g.docId.empty()) { g.status = "no job"; return; }
    if (camBusy()) { g.status = "CAM busy"; return; }
    camBeginRpc();
    g.status = "generating...";
    const int gen = g.rpcGen;
    const std::string docId = g.docId;
    AppState* stp = &st;
    st.rpc.call("cam_generate", {{"doc_id", docId}},
                [gen, docId, stp](const core::RpcResult& r) {
        camEndRpc();
        if (gen != g.rpcGen || g.docId != docId) return;
        if (!r.ok) {
            g.pipeStage = 0;
            g.status = std::string("cam_generate: ") +
                       (r.err.empty() ? std::string("failed") : r.err);
            return;
        }
        clearSimulationAndOutput();
        g.mirror.loadToolpaths(r.result);
        const int n = (r.result.contains("toolpaths") && r.result["toolpaths"].is_array())
                          ? (int)r.result["toolpaths"].size() : 0;
        g.generatedRev = g.mirror.revision();
        g.genWarnings = (r.result.contains("warnings") && r.result["warnings"].is_array())
                            ? (int)r.result["warnings"].size() : 0;
        g.status = "generated " + std::to_string(n) + " toolpath(s)";
        if (g.genWarnings > 0)
            g.status += " (" + std::to_string(g.genWarnings) + " warning)";
        if (g.pipeStage == 1) {
            g.pipeStage = 2;
            doSimulate(*stp);
        } else if (g.pipeStage == 4) {
            g.pipeStage = 0;
            doSimulate(*stp);
        } else if (g.pipeStage == 5) {
            g.pipeStage = 0;
            doPost(*stp);
        }
    });
}

// Wave 4: chained Generate -> Simulate -> Post pipeline. Status reports the failing stage.
void doPipeline(AppState& st) {
    if (g.docId.empty()) { g.status = "no job"; return; }
    if (camBusy()) { g.status = "CAM busy"; return; }
    g.pipeStage = 1;
    doGenerate(st);
}

int simulationWarningCount(const nlohmann::json& sim) {
    int n = camWarnings(sim) ? (int)camWarnings(sim)->size() : 0;
    if (sim.is_object() && sim.contains("results") && sim["results"].is_array())
        for (const auto& result : sim["results"])
            if (const auto* warnings = camWarnings(result)) n += (int)warnings->size();
    return n;
}

bool simulationIncomplete(const nlohmann::json& sim) {
    if (camIncomplete(sim)) return true;
    if (sim.is_object() && sim.contains("results") && sim["results"].is_array())
        for (const auto& result : sim["results"])
            if (camIncomplete(result)) return true;
    return false;
}

void doSimulate(AppState& st) {
    if (g.docId.empty()) { g.status = "no job"; return; }
    if (camBusy()) { g.status = "CAM busy"; return; }
    if (g.generatedRev != g.mirror.revision()) {
        g.pipeStage = 4;
        doGenerate(st);
        return;
    }
    camBeginRpc();
    g.status = "simulating...";
    const int gen = g.rpcGen;
    const std::string docId = g.docId;
    AppState* stp = &st;
    st.rpc.call("cam_simulate",
                {{"doc_id", docId}, {"include_field", true},
                 {"options", {{"resolution", (double)g.optRes},
                              {"check_gouge", g.optGouge},
                              {"check_rapid", g.optRapid},
                              {"check_holder", g.optHolder},
                              {"frames", 16}}}},
                [gen, docId, stp](const core::RpcResult& r) {
        camEndRpc();
        if (gen != g.rpcGen || g.docId != docId) return;
        if (!r.ok || !r.result.is_object() || !r.result.value("ok", true)) {
            g.pipeStage = 0;
            g.status = "cam_simulate: " +
                       (r.err.empty() && r.result.is_object()
                            ? r.result.value("error", std::string("failed"))
                            : r.err.empty() ? std::string("failed") : r.err);
            return;
        }
        camAdoptSimResult(r.result);
        const int warnings = simulationWarningCount(r.result);
        g.status = simulationIncomplete(r.result)
                       ? "simulation INCOMPLETE — " + std::to_string(warnings) +
                             " warning(s); review dropped operations"
                       : "simulated";
        if (g.pipeStage == 2) {
            g.pipeStage = 3;
            doPost(*stp);
        }
    });
}

void doPost(AppState& st) {
    if (g.docId.empty()) { g.status = "no job"; return; }
    if (camBusy()) { g.status = "CAM busy"; return; }
    if (g.generatedRev != g.mirror.revision()) {
        g.pipeStage = 5;
        doGenerate(st);
        return;
    }
    const std::string dialect = currentDialect();
    // A prior posted artifact cannot be downloaded while a new result is awaiting review.
    g.gcode.clear();
    g.gcodePath.clear();
    g.exportedWarnings = nlohmann::json();
    g.exportedIncomplete = false;
    camBeginRpc();
    g.status = "posting " + dialect + "...";
    const int gen = g.rpcGen;
    const std::string docId = g.docId;
    st.rpc.call("cam_post", {{"doc_id", docId}, {"dialect", dialect}},
                [gen, docId, dialect](const core::RpcResult& r) {
        camEndRpc();
        if (gen != g.rpcGen || g.docId != docId) return;
        if (!r.ok) {
            g.pipeStage = 0;
            g.status = std::string("cam_post: ") +
                       (r.err.empty() ? std::string("failed") : r.err);
            return;
        }
        adoptPostResult(r.result, dialect, g.pipeStage == 3, true, gen, docId);
    });
}

// Wave 4b: feeds autofill — CuttingDB lookup via the core cam_feeds RPC, filling the op
// parameter form buffers. On error the buffers stay untouched and the status shows why.
void doFeedsAutofill(AppState& st) {
    if (g.docId.empty()) { g.status = "no job"; return; }
    if (g.selSetup < 0 || g.selSetup >= (int)g.mirror.setups().size() ||
        g.selOp < 0 || g.selOp >= (int)g.mirror.setups()[g.selSetup].ops.size()) {
        g.status = "select an operation first";
        return;
    }
    if (camBusy()) { g.status = "CAM busy"; return; }
    const auto& setup = g.mirror.setups()[g.selSetup];
    const auto& op = setup.ops[g.selOp];
    const std::string setupIdentity = setup.id;
    const std::string opIdentity = op.id;
    const std::string material = setup.stock.value("material", std::string("aluminum"));
    camBeginRpc();
    const int gen = g.rpcGen;
    const std::string docId = g.docId;
    st.rpc.call("cam_feeds",
                {{"doc_id", docId}, {"setup_id", setupIdentity},
                 {"tool_number", op.tool_number}, {"material", material}},
                [gen, docId, setupIdentity, opIdentity, material](const core::RpcResult& r) {
        camEndRpc();
        if (gen != g.rpcGen || g.docId != docId) return;
        if (!r.ok) {
            g.status = std::string("cam_feeds: ") +
                       (r.err.empty() ? std::string("failed") : r.err);
            return;
        }
        if (g.selSetup < 0 || g.selSetup >= (int)g.mirror.setups().size()) return;
        const auto& selectedSetup = g.mirror.setups()[g.selSetup];
        if (selectedSetup.id != setupIdentity || g.selOp < 0 ||
            g.selOp >= (int)selectedSetup.ops.size() ||
            selectedSetup.ops[g.selOp].id != opIdentity) return;
        auto num = [&](const char* key, float& dst) {
            if (r.result.contains(key) && r.result[key].is_number())
                dst = r.result[key].get<float>();
        };
        num("rpm", g.fRpm);
        num("feed", g.fFeed);
        num("stepover", g.fStepover);
        num("stepdown", g.fStepdown);
        g.status = "feeds filled from tables (" + material + ")";
    });
}

// Deterministic G-code audit via the core cam_audit RPC.
void doAudit(AppState& st) {
    if (g.docId.empty()) { g.status = "no job"; return; }
    if (camBusy()) { g.status = "CAM busy"; return; }
    g.auditInflight = true;
    const int gen = g.rpcGen;
    const std::string docId = g.docId;
    const std::string dialect = currentDialect();
    g.status = "auditing...";
    st.rpc.call("cam_audit", {{"doc_id", docId}, {"dialect", dialect}},
                [gen, docId](const core::RpcResult& r) {
        g.auditInflight = false;
        if (gen != g.rpcGen || g.docId != docId) return;
        if (!r.ok) {
            g.audit = nlohmann::json();
            g.status = std::string("cam_audit: ") +
                       (r.err.empty() ? std::string("failed") : r.err);
            return;
        }
        g.audit = r.result;
        g.status = g.audit.value("ok", false) ? "audit ok" : "audit FAILED";
    });
}


const nlohmann::json* simResultForSetup(const std::string& setupIdentity) {
    if (!g.sim.contains("results") || !g.sim["results"].is_array()) return nullptr;
    for (const auto& result : g.sim["results"])
        if (result.value("setup_id", std::string()) == setupIdentity) return &result;
    return nullptr;
}

void drawSelectedSimEvidence() {
    if (g.selSetup < 0 || g.selSetup >= (int)g.mirror.setups().size()) {
        ImGui::TextDisabled("Select a setup to see verification evidence.");
        return;
    }
    const nlohmann::json* result = simResultForSetup(g.mirror.setups()[g.selSetup].id);
    if (!result) {
        ImGui::TextDisabled("Not verified — use Simulate on the ribbon.");
        return;
    }
    const int gouges = result->value("gouges", 0);
    const int rapids = result->value("rapid_collisions", 0);
    const int holders = result->value("holder_collisions", 0);
    const bool incomplete = camIncomplete(*result);
    const bool clean = gouges == 0 && rapids == 0 && holders == 0;
    const float* color = incomplete ? ui::palette.statusWarn
                                    : clean ? ui::palette.statusOk : ui::palette.statusWarn;
    ImGui::TextColored(ImVec4(color[0], color[1], color[2], color[3]),
                       incomplete ? "Verification INCOMPLETE"
                                  : clean ? "Verified clean" : "Verification findings");
    const double cycle = result->value("cycle_time_s", 0.0);
    ImGui::TextDisabled("%.0f%% removed  |  %dm %02ds",
                        100.0 * result->value("machined_fraction", 0.0),
                        (int)(cycle / 60.0), (int)cycle % 60);
    if (!clean)
        ImGui::TextDisabled("gouge %d  rapid %d  holder %d", gouges, rapids, holders);
}

}  // namespace

void camPopulateCommandContext(const AppState& st, CommandContext& context) {
    context.camHasJob = !g.docId.empty();
    context.camHasSetup = context.camHasJob && !g.mirror.setups().empty();
    context.camBusy = camBusy();
    context.camHasCachedExtract = !g.lastExtract.empty();
    if (!g.sourceDocId.empty()) {
        context.camHasSource = std::any_of(st.docTabs.begin(), st.docTabs.end(), [](const auto& tab) {
            return tab.kind == AppState::DocTab::TabKind::Part && tab.docId == g.sourceDocId;
        });
    } else if (st.activeTab >= 0 && st.activeTab < static_cast<int>(st.docTabs.size())) {
        const auto& tab = st.docTabs[st.activeTab];
        context.camHasSource = tab.kind == AppState::DocTab::TabKind::Part && !tab.docId.empty();
    }
}

// ---- ribbon command handler ----
void camHandleCommand(AppState& st, const std::string& cmd) {
    if (!commandDispatchChecked(st, cmd.c_str())) {
        const CommandAvailability availability = commandAvailability(cmd.c_str(), commandContext(st));
        if (!availability.visible || !availability.enabled) {
            g.status = availability.reason ? availability.reason : "Command unavailable.";
            return;
        }
    }
    refreshDialects(st);
    if (cmd == "cam_show3d") {          // ribbon Output toggle: viewport backplot overlay
        g.backplot = !g.backplot;
        g.status = g.backplot ? "toolpaths shown in 3D" : "toolpaths hidden";
        return;
    }
    if (cmd == "cam_flavor") {
        g.flavorPopup = true;
        return;
    }
    if (cmd == "cam_set_stock") {
        // Re-extract the current part's stock box and apply it to the selected setup.
        if (!ensureJob(st)) return;
        if (g.mirror.setups().empty()) { g.status = "add a setup first"; return; }
        if (camBusy()) { g.status = "CAM busy"; return; }
        const std::string sid = setupId();
        // st is process-lifetime AppState; safe to capture by pointer for the drain callback.
        AppState* stp = &st;
        extractFromDoc(st, "stock", 0.0, [sid, stp](const nlohmann::json& s) {
            if (!s.contains("stock")) {
                if (g.status.find("extract") == std::string::npos)
                    g.status = "stock extraction failed";
                return;
            }
            g.lastExtract = s;
            nlohmann::json box = s["stock"]["box"];
            box["type"] = "box_offset"; box["off_ztop"] = 1.0; box["material"] = "aluminum";
            if (box.contains("max") && box["max"].is_array() && box["max"].size() == 3)
                box["max"][2] = box["max"][2].get<double>() + 1.0;   // the 1 mm top allowance
            applyOps(*stp, nlohmann::json::array({nlohmann::json{
                {"op", "set_stock"}, {"setup_id", sid}, {"stock", box}}}));
            g.status = "stock set from part";
        });
        return;
    }
    if (cmd == "cam_new_job") {
        ++g.rpcGen;
        g.docId.clear();
        g.sourceDocId.clear();
        g.sourceModel.clear();
        g.lastExtract = nlohmann::json();
        g.mirror.clear();
        clearDownstreamArtifacts();
        g.selTool = -1;
        g.pipeStage = 0;
        g.selSetup = 0;
        g.selOp = -1;
        g.selKind = 0;
        resetOpBuffers();
        if (ensureJob(st)) g.status = "new CAM job";
        return;
    }
    if (cmd == "cam_extract") {
        if (!ensureJob(st)) return;
        if (camBusy()) { g.status = "CAM busy"; return; }
        AppState* stp = &st;
        extractFromDoc(st, "all", 0.0, [stp](const nlohmann::json& ex) {
            if (ex.empty()) return;
            g.lastExtract = ex;
            // seed a setup from the extracted stock if none exists
            if (g.mirror.setups().empty() && ex.contains("stock")) {
                nlohmann::json box = ex["stock"]["box"];
                box["type"] = "box_offset"; box["off_ztop"] = 1.0; box["material"] = "aluminum";
                if (box.contains("max") && box["max"].is_array() && box["max"].size() == 3)
                    box["max"][2] = box["max"][2].get<double>() + 1.0;   // the 1 mm top allowance
                applyOps(*stp, nlohmann::json::array({nlohmann::json{
                    {"op", "add_setup"},
                    {"setup", {{"name", "Setup1"},
                               {"machine", {{"kind", "mill3"}}},
                               {"stock", box}}}}}));
            }
            int nh = ex.contains("holes") ? (int)ex["holes"].size() : 0;
            g.status = "extracted stock + " + std::to_string(nh) + " hole(s)";
        });
        return;
    }
    if (cmd == "cam_add_setup") {
        if (!ensureJob(st)) return;
        const nlohmann::json r = applyOps(st, nlohmann::json::array({nlohmann::json{
            {"op", "add_setup"},
            {"setup", {{"name", "Setup" + std::to_string(g.mirror.setups().size() + 1)},
                       {"machine", {{"kind", "mill3"}}},
                       {"stock", {{"type", "box_offset"}, {"off_ztop", 1.0},
                                  {"material", "aluminum"}}}}}}}));
        if (r.contains("revision"))
            g.selSetup = std::max(0, (int)g.mirror.setups().size() - 1);
        return;
    }
    if (cmd == "cam_add_tool") {
        if (!ensureJob(st)) return;
        const int n = nextToolNumber();
        const nlohmann::json r = applyOps(st, nlohmann::json::array({nlohmann::json{
            {"op", "add_tool"},
            {"tool", {{"number", n}, {"type", "endmill_flat"}, {"diameter", 6},
                      {"flutes", 3}, {"name", "6mm flat endmill"}}}}}));
        if (r.contains("revision")) {
            selectToolNumber(n);   // opens the cutter editor on it
            g.status = "added tool T" + std::to_string(n);
        }
        return;
    }
    if (cmd == "cam_generate") { doGenerate(st); return; }
    if (cmd == "cam_simulate") { doSimulate(st); return; }
    if (cmd == "cam_post")     { doPost(st); return; }
    // operation commands: cam_op_<type>
    static const std::pair<const char*, const char*> kOps[] = {
        {"cam_op_face", "face"}, {"cam_op_contour", "contour2d"}, {"cam_op_pocket", "pocket2d"},
        {"cam_op_adaptive", "adaptive2d"}, {"cam_op_slot", "slot"}, {"cam_op_chamfer", "chamfer2d"},
        {"cam_op_engrave", "engrave"}, {"cam_op_drill", "drill"}, {"cam_op_thread", "thread_mill"},
        {"cam_op_parallel3d", "parallel3d"}, {"cam_op_waterline3d", "contour3d"},
        {"cam_op_scallop3d", "scallop3d"}, {"cam_op_pocket3d", "pocket3d"},
        {"cam_op_turn_rough", "turn_rough"}, {"cam_op_turn_finish", "turn_finish"},
        {"cam_op_turn_face", "turn_face"}, {"cam_op_turn_part", "turn_part"},
        {"cam_op_laser", "cut2d"}, {"cam_op_probe", "probe"},
    };
    for (auto& kv : kOps)
        if (cmd == kv.first) {
            // Drilling takes the library's first drill, milling its first other tool.
            const bool drilling = std::strcmp(kv.second, "drill") == 0;
            int tool = g.mirror.tools().empty() ? 1 : g.mirror.tools().front().number;
            bool chosen = false;
            for (const auto& t : g.mirror.tools())   // the cutter picked in the editor first
                if (t.number == g.activeTool && (t.type == "drill") == drilling) {
                    tool = t.number;
                    chosen = true;
                }
            if (!chosen)
                for (const auto& t : g.mirror.tools())
                    if ((t.type == "drill") == drilling) { tool = t.number; break; }
            addOperation(st, kv.second, tool);
            return;
        }
}

const CamBackplot* camActiveBackplot() {
    if (!g.backplot || g.mirror.backplot().empty()) return nullptr;
    return &g.mirror.backplot();
}

// Adopt a cam_simulate response: parse the selected setup's frames into the playhead state.
// Called by doSimulate's async callback and by headless scenarios (sync worker.call path).
void camAdoptSimResult(const nlohmann::json& result) {
    g.sim = result;
    ++g.simGen;
    g.simFrames.clear();
    g.simFrameT.clear();
    g.framesClamped = false;
    g.playT = 0.0;
    g.playing = false;
    g.curFrame = -1;
    g.frameMeshValid = false;
    if (!result.contains("results") || !result["results"].is_array()) return;
    const nlohmann::json* pick = nullptr;
    const auto& results = result["results"];
    if (g.selSetup >= 0 && g.selSetup < (int)g.mirror.setups().size()) {
        const std::string& sid = g.mirror.setups()[g.selSetup].id;
        for (const auto& entry : results)
            if (entry.value("setup_id", std::string()) == sid) { pick = &entry; break; }
    } else if (!results.empty()) {
        pick = &results[0];
    }
    if (!pick || !pick->contains("frames") || !(*pick)["frames"].is_array()) return;
    for (const auto& frame : (*pick)["frames"]) {
        if (!frame.contains("field") || !frame.contains("t_s") ||
            !frame["t_s"].is_number()) continue;
        g.simFrames.push_back(frame["field"]);
        g.simFrameT.push_back(frame["t_s"].get<double>());
    }
    g.framesClamped = pick->value("frames_clamped", false);
}

void camAdoptToolpaths(const nlohmann::json& result) {
    clearSimulationAndOutput();
    g.mirror.loadToolpaths(result);
    g.generatedRev = g.mirror.revision();
    g.genWarnings = (result.contains("warnings") && result["warnings"].is_array())
                        ? (int)result["warnings"].size() : 0;
}

// ---- viewport playhead (wave 3) ----
bool camSimHudActive() {
    return g.backplot && !g.mirror.backplot().empty();
}

// Frame index for the current playT (lower_bound over frame times).
int camCurrentFrameIndex() {
    if (g.simFrameT.empty()) return -1;
    auto it = std::lower_bound(g.simFrameT.begin(), g.simFrameT.end(), g.playT);
    if (it == g.simFrameT.end()) return (int)g.simFrameT.size() - 1;
    return (int)(it - g.simFrameT.begin());
}

// Rebuild the remnant mesh for frame `idx` if needed; returns true when a mesh is ready.
int camSimGen() { return g.simGen; }
bool camFrameMeshFor(int idx) {
    if (idx < 0 || idx >= (int)g.simFrames.size()) return false;
    if (idx == g.curFrame && g.frameMeshValid) return true;
    if (!camFieldToMesh(g.simFrames[idx], g.frameMesh)) {
        g.status = "sim frame mesh: malformed field (kept previous)";
        return g.frameMeshValid;
    }
    g.curFrame = idx;
    g.frameMeshValid = true;
    return true;
}
const Mesh& camFrameMesh() { return g.frameMesh; }

// Tool pose at global time t. Explicit starts keep interleaved move classes on one timeline.
bool camToolPoseAt(double t, float outPos[3]) {
    const CamBackplot& bp = g.mirror.backplot();
    double bestPastEnd = -1.0;
    double earliestFuture = std::numeric_limits<double>::infinity();
    float past[3] = {0, 0, 0};
    float future[3] = {0, 0, 0};
    bool havePast = false, haveFuture = false;
    auto walk = [&](const std::vector<float>& segs, const std::vector<float>& starts,
                    const std::vector<float>& ends) {
        for (size_t i = 0; i + 5 < segs.size(); i += 6) {
            const size_t segment = i / 6;
            if (segment >= starts.size() || segment >= ends.size()) continue;
            const double tStart = starts[segment];
            const double tEnd = ends[segment];
            if (t >= tStart && t <= tEnd) {
                const double f = (tEnd > tStart)
                                     ? std::max(0.0, std::min(1.0, (t - tStart) / (tEnd - tStart)))
                                     : 1.0;
                outPos[0] = segs[i]   + (segs[i+3] - segs[i])   * (float)f;
                outPos[1] = segs[i+1] + (segs[i+4] - segs[i+1]) * (float)f;
                outPos[2] = segs[i+2] + (segs[i+5] - segs[i+2]) * (float)f;
                return true;
            }
            if (tEnd <= t && tEnd > bestPastEnd) {
                bestPastEnd = tEnd;
                past[0] = segs[i+3]; past[1] = segs[i+4]; past[2] = segs[i+5];
                havePast = true;
            }
            if (tStart > t && tStart < earliestFuture) {
                earliestFuture = tStart;
                future[0] = segs[i]; future[1] = segs[i+1]; future[2] = segs[i+2];
                haveFuture = true;
            }
        }
        return false;
    };
    if (walk(bp.rapid, bp.rapidT0, bp.rapidT) ||
        walk(bp.cut, bp.cutT0, bp.cutT) ||
        walk(bp.lead, bp.leadT0, bp.leadT) ||
        walk(bp.plunge, bp.plungeT0, bp.plungeT) ||
        walk(bp.arc, bp.arcT0, bp.arcT)) return true;
    const float* hold = havePast ? past : (haveFuture ? future : nullptr);
    if (!hold) return false;
    outPos[0] = hold[0]; outPos[1] = hold[1]; outPos[2] = hold[2];
    return true;
}

double camPlayTotalTime() {
    return g.mirror.backplot().totalTime;
}
double camPlayT() { return g.playT; }

bool camStockBoxVisible() {
    return g.showStock && g.selSetup >= 0 &&
           g.selSetup < (int)g.mirror.setups().size() &&
           !g.mirror.setups()[g.selSetup].stockSegments.empty();
}

const std::vector<float>* camStockBoxSegments() {
    if (!camStockBoxVisible()) return nullptr;
    return &g.mirror.setups()[g.selSetup].stockSegments;
}

// ---- bottom-anchored viewport HUD rect (see cam_panel.h) ----------------------------------------
// Mirrors ui::publishOverlayColumnHeight / ui::overlayColumnHeight: camDrawViewportHud (below)
// publishes once per frame, the orientation-triad block in viewport_panel.cpp reads. Frame-stamped
// so leaving Manufacture invalidates the rect instead of deflecting the triad forever.
static ViewportHudRect g_vpHudRect;
static int             g_vpHudRectFrame = -1;

void publishViewportHudRect(float minX, float minY, float maxX, float maxY) {
    g_vpHudRect.minX = minX; g_vpHudRect.minY = minY;
    g_vpHudRect.maxX = maxX; g_vpHudRect.maxY = maxY;
    g_vpHudRect.valid = (maxX > minX && maxY > minY);
    g_vpHudRectFrame = ImGui::GetFrameCount();
}
ViewportHudRect viewportHudRect() {
    if (g_vpHudRectFrame < ImGui::GetFrameCount() - 1) { ViewportHudRect r; return r; }
    return g_vpHudRect;
}

// Viewport-local telemetry and transport. Geometry is rendered exclusively by the native overlay.
void camDrawViewportHud(AppState& /*st*/, const ImVec2& vpMin, const ImVec2& vpSize) {
    if (g.docId.empty()) return;
    const double total = g.mirror.backplot().totalTime;
    if (g.playing && total > 0.0) {
        g.playT += ImGui::GetIO().DeltaTime * g.playSpeed;
        if (g.playT >= total) {
            g.playT = total;
            g.playing = false;
        }
    }

    const ImGuiStyle& style = ImGui::GetStyle();
    const float gutter = ui::metrics::camGutter();
    const float width = std::max(ui::metrics::camFieldW() * 2.0f,
                                 std::min(vpSize.x - gutter * 2.0f,
                                          ui::metrics::camFieldW() * 4.0f));
    const float height = ImGui::GetFrameHeight() * 3.0f +
                         style.ItemSpacing.y * 2.0f + style.WindowPadding.y * 2.0f;
    ImGui::SetNextWindowPos(
        ImVec2(vpMin.x + (vpSize.x - width) * 0.5f,
               vpMin.y + vpSize.y - height - ui::metrics::camSectionGap()));
    ImGui::SetNextWindowSize(ImVec2(width, height));
    float bg[4], border[4];
    ui::Palette::withAlpha(ui::palette.statusBg, bg, 0.88f);
    ui::Palette::withAlpha(ui::palette.border, border, 0.9f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(bg[0], bg[1], bg[2], bg[3]));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(border[0], border[1], border[2], border[3]));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ui::metrics::camRowRound());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, ui::metrics::stroke(1.0f));
    const ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##cam_viewport_hud", nullptr, flags)) {
        // Publish the card's real rect (post-layout, not the requested size) so the viewport's
        // bottom-left HUD family — orientation triad, model-dimensions pill — can dodge it.
        const ImVec2 hudPos = ImGui::GetWindowPos(), hudSize = ImGui::GetWindowSize();
        publishViewportHudRect(hudPos.x, hudPos.y, hudPos.x + hudSize.x, hudPos.y + hudSize.y);
        const std::string job = g.mirror.name().empty() ? "CAM Job" : g.mirror.name();
        ImGui::TextUnformatted(job.c_str());
        ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
        ImGui::TextDisabled("rev %d  |  %s", g.mirror.revision(), currentDialect().c_str());
        const nlohmann::json* evidence =
            (g.selSetup >= 0 && g.selSetup < (int)g.mirror.setups().size())
                ? simResultForSetup(g.mirror.setups()[g.selSetup].id) : nullptr;
        ImGui::SameLine(0.0f, ui::metrics::camSectionGap());
        if (!evidence) {
            ImGui::TextColored(ImVec4(ui::palette.statusWarn[0], ui::palette.statusWarn[1],
                                      ui::palette.statusWarn[2], ui::palette.statusWarn[3]),
                               "UNVERIFIED");
        } else {
            const bool clean = evidence->value("gouges", 0) == 0 &&
                               evidence->value("rapid_collisions", 0) == 0 &&
                               evidence->value("holder_collisions", 0) == 0;
            const bool incomplete = simulationIncomplete(g.sim);
            const float* color = incomplete ? ui::palette.statusWarn
                                            : clean ? ui::palette.statusOk : ui::palette.statusErr;
            ImGui::TextColored(ImVec4(color[0], color[1], color[2], color[3]),
                               incomplete ? "INCOMPLETE" : clean ? "VERIFIED" : "FINDINGS");
        }

        auto legend = [](const char* label, const float color[4]) {
            ImGui::TextColored(ImVec4(color[0], color[1], color[2], color[3]), "%s", label);
            ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
        };
        legend("RAPID", ui::palette.camRapid);
        legend("LEAD", ui::palette.camLead);
        legend("PLUNGE", ui::palette.camPlunge);
        legend("CUT", ui::palette.camCut);
        legend("ARC", ui::palette.camArc);
        ImGui::Checkbox("Path##cam_hud_path", &g.backplot);
        ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
        ImGui::Checkbox("Stock##cam_hud_stock", &g.showStock);

        const float speeds[] = {0.25f, 0.5f, 1.0f, 2.0f, 4.0f};
        const char* labels[] = {"0.25x", "0.5x", "1x", "2x", "4x"};
        int speedIndex = 2;
        for (int i = 0; i < IM_ARRAYSIZE(speeds); ++i)
            if (std::fabs(speeds[i] - g.playSpeed) < 0.01f) speedIndex = i;
        if (total <= 0.0) ImGui::BeginDisabled();
        if (ImGui::Button(g.playing ? "Pause" : "Play",
                          ImVec2(0.0f, ui::metrics::camBtnH())))
            g.playing = !g.playing;
        ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
        float playhead = (float)g.playT;
        const float speedWidth = ui::metrics::camFieldW() * 0.55f;
        const float telemetryWidth = ImGui::CalcTextSize("00:00 / 00:00  100%").x;
        ImGui::SetNextItemWidth(-(speedWidth + telemetryWidth +
                                  style.ItemSpacing.x * 3.0f));
        if (ImGui::SliderFloat("##cam_viewport_time", &playhead, 0.0f, (float)total, ""))
            g.playT = playhead;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(speedWidth);
        if (ui::beginCombo("##cam_viewport_speed", labels[speedIndex])) {
            for (int i = 0; i < IM_ARRAYSIZE(speeds); ++i)
                if (ImGui::Selectable(labels[i], i == speedIndex)) g.playSpeed = speeds[i];
            ui::endCombo();
        }
        ImGui::SameLine();
        const int percent = total > 0.0 ? (int)std::round(100.0 * g.playT / total) : 0;
        ImGui::TextDisabled("%d:%02d / %d:%02d  %d%%",
                            (int)(g.playT / 60.0), (int)g.playT % 60,
                            (int)(total / 60.0), (int)total % 60, percent);
        if (total <= 0.0) ImGui::EndDisabled();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// Shot-only: park the playhead at a fraction of total time for a headless capture.
void camDebugSetPlayhead(float frac) {
    double total = g.mirror.backplot().totalTime;
    if (frac < 0) frac = 0; if (frac > 1) frac = 1;
    g.playT = total * frac;
}

void camDebugShowMachine(const std::string& id, const std::string& head) {
    g.selKind = 2;
    g.wantMachine = id;
    g.wantHead = head;
    g.openCustomize = true;
}

void camDebugShowEditor(const std::string& which) {
    g.scrollToEditor = true;
    if (which == "tool" && !g.mirror.tools().empty()) {
        g.selKind = 6;
        g.selTool = 0;
    } else if (which == "stock") {
        g.selKind = 3;
    }
}

// Adopt a core-created CAM job without retaining source or derived state from the old job.
void camLoadJob(AppState& st, const std::string& docId) {
    if (docId.empty()) return;
    ++g.rpcGen;
    g.docId = docId;
    g.sourceDocId.clear();
    g.sourceModel.clear();
    g.lastExtract = nlohmann::json();
    g.mirror.clear();
    clearDownstreamArtifacts();
    g.selSetup = 0;
    g.selOp = -1;
    g.selTool = -1;
    g.selKind = 0;
    g.pipeStage = 0;
    resetOpBuffers();

    nlohmann::json tree;
    if (!camCall(st, "cam_tree", {{"doc_id", docId}}, tree)) return;
    loadTree(tree);
    g.status = "loaded CAM job from copilot";

    AppState* stp = &st;
    camBeginRpc();
    const int gen = g.rpcGen;
    st.rpc.call("cam_generate", {{"doc_id", docId}},
                [gen, docId, stp](const core::RpcResult& generated) {
        camEndRpc();
        if (gen != g.rpcGen || g.docId != docId) return;
        if (!generated.ok) {
            g.status = std::string("cam_generate: ") +
                       (generated.err.empty() ? std::string("failed") : generated.err);
            return;
        }
        g.mirror.loadToolpaths(generated.result);
        g.generatedRev = g.mirror.revision();
        g.genWarnings =
            (generated.result.contains("warnings") && generated.result["warnings"].is_array())
                ? (int)generated.result["warnings"].size() : 0;
        const std::string dialect = currentDialect();
        camBeginRpc();
        stp->rpc.call("cam_post", {{"doc_id", docId}, {"dialect", dialect}},
                      [gen, docId, dialect](const core::RpcResult& posted) {
            camEndRpc();
            if (gen != g.rpcGen || g.docId != docId) return;
            if (!posted.ok) {
                g.status = "cam_post: " +
                           (posted.err.empty() ? std::string("failed") : posted.err);
                return;
            }
            adoptPostResult(posted.result, dialect, false, false, gen, docId);
        });
    });
}

void camDrawPostConfirm(AppState& /*st*/) {
    if (g.postDialogOpen) {
        ImGui::OpenPopup("Incomplete CAM post##cam_export_confirm");
        g.postDialogOpen = false;
    }
    if (!ImGui::BeginPopupModal("Incomplete CAM post##cam_export_confirm", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) return;
    if (!g.postPending) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    const float* warn = ui::palette.statusWarn;
    ImGui::TextColored(ImVec4(warn[0], warn[1], warn[2], warn[3]),
                       "INCOMPLETE — some operations were not posted");
    ImGui::TextWrapped("The G-code omits these operations. This post has not been exported.");
    if (g.pendingWarnings.is_array() && !g.pendingWarnings.empty()) {
        const float listHeight = std::min(
            ui::metrics::camBtnH() * (float)(g.pendingWarnings.size() + 1),
            ImGui::GetIO().DisplaySize.y * 0.45f);
        ImGui::BeginChild("##cam_post_warnings",
                          ImVec2(ui::metrics::camFieldW() * 3.0f, listHeight), true);
        ImGui::PushTextWrapPos();
        for (const auto& warning : g.pendingWarnings) drawCamWarning(warning);
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
    } else {
        ImGui::TextWrapped("The post reported missing operations without details.");
    }
    ImGui::Spacing();
    if (ImGui::Button("Cancel", ImVec2(0.0f, ui::metrics::camBtnH()))) {
        clearPendingPost();
        g.status = "incomplete post canceled — nothing exported";
        ImGui::CloseCurrentPopup();
    }
    ImGui::SetItemDefaultFocus();  // Enter/Escape must not implicitly approve export.
    ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
    const bool valid = !g.pendingGcode.empty() && g.pendingGen == g.rpcGen &&
                       g.pendingDocId == g.docId &&
                       g.pendingRevision == g.mirror.revision();
    if (!valid) ImGui::BeginDisabled();
    if (ImGui::Button("Export anyway", ImVec2(0.0f, ui::metrics::camBtnH())) && valid) {
        const std::string dialect = g.pendingDialect;
        const bool downloadOnWeb = g.pendingDownloadOnWeb;
        g.gcode = std::move(g.pendingGcode);
        g.exportedWarnings = std::move(g.pendingWarnings);
        g.exportedIncomplete = true;
        clearPendingPost();
        writeGcodeFile(dialect);
        g.status = "exported INCOMPLETE " + dialect + " — see dropped operations";
#ifdef __EMSCRIPTEN__
        if (downloadOnWeb) downloadGcode();
#else
        (void)downloadOnWeb;
#endif
        ImGui::CloseCurrentPopup();
    }
    if (!valid) ImGui::EndDisabled();
    ImGui::EndPopup();
}

void drawCamOutputBody(AppState& st) {
    refreshDialects(st);
    const CommandContext context = commandContext(st);
    const CommandAvailability postAvailability = commandAvailability("cam_post", context);
    const CommandAvailability flavorAvailability = commandAvailability("cam_flavor", context);
    const bool busy = context.camBusy;
    ImGui::TextDisabled("Post flavor");
    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool flavorDisabled = !flavorAvailability.visible || !flavorAvailability.enabled;
    if (flavorDisabled) ImGui::BeginDisabled();
    if (ui::beginCombo("##cam_output_dialect", currentDialect().c_str())) {
        if (g.dialects.empty())
            ImGui::TextDisabled(g.dialectsInflight ? "loading..." : "unavailable");
        for (int i = 0; i < (int)g.dialects.size(); ++i) {
            const bool selected = g.dialects[i] == currentDialect();
            if (ImGui::Selectable(g.dialects[i].c_str(), selected) && !selected) {
                const nlohmann::json r = applyOps(
                    st, nlohmann::json::array({nlohmann::json{
                            {"op", "set_post"}, {"post", g.dialects[i]}}}));
                if (r.contains("revision")) g.status = "post flavor: " + g.dialects[i];
            }
        }
        ui::endCombo();
    }
    if (flavorDisabled) {
        ImGui::EndDisabled();
        if (flavorAvailability.reason && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", flavorAvailability.reason);
    }

    const ImVec2 buttonSize(0.0f, ui::metrics::camBtnH());
    if (!postAvailability.enabled) ImGui::BeginDisabled();
    if (ImGui::Button("Post", buttonSize)) camHandleCommand(st, "cam_post");
    if (!postAvailability.enabled) {
        ImGui::EndDisabled();
        if (postAvailability.reason && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", postAvailability.reason);
    }
    ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
    if (g.gcode.empty()) ImGui::BeginDisabled();
    if (ImGui::Button("Download", buttonSize)) downloadGcode();
    if (g.gcode.empty()) {
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Post the job before downloading G-code.");
    }
    ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
    if (busy || g.gcode.empty()) ImGui::BeginDisabled();
    if (ImGui::Button("Audit", buttonSize)) doAudit(st);
    if (busy || g.gcode.empty()) {
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", busy ? "Wait for the current CAM operation to finish."
                                         : "Post the job before auditing G-code.");
    }

    if (!g.status.empty()) {
        ImGui::PushTextWrapPos();
        ImGui::TextDisabled("%s", g.status.c_str());
        ImGui::PopTextWrapPos();
    }
    if (g.exportedIncomplete) {
        const float* warn = ui::palette.statusWarn;
        ImGui::TextColored(ImVec4(warn[0], warn[1], warn[2], warn[3]),
                           "INCOMPLETE NC output — exported by explicit confirmation");
        ImGui::PushTextWrapPos();
        if (g.exportedWarnings.is_array())
            for (const auto& warning : g.exportedWarnings) drawCamWarning(warning);
        ImGui::PopTextWrapPos();
    }
    if (!g.audit.empty()) {
        const bool ok = g.audit.value("ok", false);
        const float* color = ok ? ui::palette.statusOk : ui::palette.statusErr;
        ImGui::TextColored(ImVec4(color[0], color[1], color[2], color[3]),
                           ok ? "Audit passed" : "Audit findings");
        if (g.audit.contains("stats") && g.audit["stats"].is_object()) {
            const auto& stats = g.audit["stats"];
            ImGui::TextDisabled("%d lines  |  %d tools  |  %.0fs",
                                stats.value("lines", 0), stats.value("tool_changes", 0),
                                stats.value("est_time_s", 0.0));
        }
        auto findings = [](const char* key, const float colorRole[4]) {
            if (!g.audit.contains(key) || !g.audit[key].is_array()) return;
            ImGui::PushStyleColor(
                ImGuiCol_Text,
                ImVec4(colorRole[0], colorRole[1], colorRole[2], colorRole[3]));
            for (const auto& finding : g.audit[key])
                if (finding.is_string())
                    ImGui::BulletText("%s", finding.get_ref<const std::string&>().c_str());
            ImGui::PopStyleColor();
        };
        findings("errors", ui::palette.statusErr);
        findings("warnings", ui::palette.statusWarn);
    }

    ImGui::Separator();
    ImGui::BeginChild("##cam_output_gcode", ImVec2(0.0f, 0.0f), false,
                      ImGuiWindowFlags_NoScrollbar);
    if (!g.gcode.empty()) {
        ImGui::TextUnformatted(g.gcode.data(), g.gcode.data() + g.gcode.size());
    } else {
        ImGui::Dummy(ImVec2(0.0f, ui::metrics::camSectionGap()));
        ImGui::PushTextWrapPos();
        if (g.docId.empty())
            ImGui::TextDisabled("No CAM job. Create one from the Manufacture ribbon.");
        else if (g.mirror.setups().empty())
            ImGui::TextDisabled("No setup. Add a setup and operation before posting.");
        else
            ImGui::TextDisabled("No NC output. Generate toolpaths, then Post.");
        ImGui::PopTextWrapPos();
    }
    const ImVec2 childMin = ImGui::GetWindowPos();
    const ImVec2 childSize = ImGui::GetWindowSize();
    const auto& surface = ui::adaptivePanel(
        ui::panelId("cam_output_gcode"),
        ImRect(childMin, ImVec2(childMin.x + childSize.x, childMin.y + childSize.y)),
        ui::GlassGroup::FeatureManager);
    ui::drawWindowPillScrollbarV(surface);
    ImGui::EndChild();
}

// Manufacture workspace tree plus its selected-operation inspector and simulation evidence.
namespace {

// The FeatureManager tree-icon logical size (feature_tree.h fmTreeIcon default). Row glyphs this
// file paints by hand must use the SAME logical size so they line up with the atlas icons.
constexpr float kTreeIconDp = 16.0f;


// A tree row's sub-caption — the job row's "extracted stock + 0 hole(s)" line. Dim and wrapped,
// separated from the row by exactly one camCaptionGap (replacing, not stacking on, ItemSpacing.y)
// and left-aligned to the row's LABEL text at `labelX`, never to the pill's left edge.
void camRowCaption(float labelX, const std::string& text, bool busy) {
    if (text.empty() && !busy) return;
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y +
                         ui::metrics::camCaptionGap());
    ImGui::SetCursorPosX(labelX);
    const char* t = text.empty() ? "working..." : text.c_str();
    if (busy) {
        busyLabel(t, ImGui::GetColorU32(ImGuiCol_TextDisabled));
    } else {
        ImGui::PushTextWrapPos(0.0f);   // wrap at the content region's right edge
        ImGui::TextDisabled("%s", t);
        ImGui::PopTextWrapPos();
    }
}
void loadSelectedOperationBuffers(const CamSetupRow& setup, const CamOpRow& op) {
    if (g.loadedSetupId == setup.id && g.loadedOpId == op.id &&
        g.loadedOpRevision == g.mirror.revision()) return;
    std::snprintf(g.opName, sizeof(g.opName), "%s", op.name.c_str());
    g.fStepover = (float)op.stepover;
    g.fStepdown = (float)op.stepdown;
    g.fStockLeave = (float)op.stock_leave;
    g.fFeed = (float)op.feed;
    g.fRpm = (float)op.rpm;
    g.hTop = (float)op.top;
    g.hBottom = (float)op.bottom;
    g.hClear = (float)op.clearance;
    g.hRetract = (float)op.retract;
    g.loadedSetupId = setup.id;
    g.loadedOpId = op.id;
    g.loadedOpRevision = g.mirror.revision();
}

void drawSelectedOperationInspector(AppState& st) {
    if (g.selKind != 5 || g.selSetup < 0 ||
        g.selSetup >= (int)g.mirror.setups().size()) return;
    const auto& setup = g.mirror.setups()[g.selSetup];
    if (g.selOp < 0 || g.selOp >= (int)setup.ops.size()) return;
    const auto& op = setup.ops[g.selOp];
    loadSelectedOperationBuffers(setup, op);
    const std::string setupIdentity = setup.id;
    const std::string opIdentity = op.id;

    fmSectionDivider("Operation inspector");
    ImGui::Text("%s  [T%d]", op.name.empty() ? op.type.c_str() : op.name.c_str(),
                op.tool_number);
    ImGui::TextDisabled("setup %s  |  op %s", setupIdentity.c_str(), opIdentity.c_str());
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputText("##cam_op_name", g.opName, sizeof(g.opName));

    if (ImGui::BeginTable("##cam_op_fields", 2, ImGuiTableFlags_SizingStretchProp)) {
        auto field = [](const char* label, const char* id, float& value, const char* format) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", label);
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputFloat(id, &value, 0.0f, 0.0f, format);
        };
        field("Feed", "##feed", g.fFeed, "%.0f");
        field("RPM", "##rpm", g.fRpm, "%.0f");
        field("Stepover", "##stepover", g.fStepover, "%.3f");
        field("Stepdown", "##stepdown", g.fStepdown, "%.3f");
        field("Stock leave", "##stock_leave", g.fStockLeave, "%.3f");
        field("Top", "##top", g.hTop, "%.3f");
        field("Bottom", "##bottom", g.hBottom, "%.3f");
        field("Clearance", "##clearance", g.hClear, "%.3f");
        field("Retract", "##retract", g.hRetract, "%.3f");
        ImGui::EndTable();
    }

    const float gap = ui::metrics::camBtnGap();
    const float buttonWidth = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
    const bool busy = camBusy();
    if (busy) ImGui::BeginDisabled();
    if (ImGui::Button("Autofill", ImVec2(buttonWidth, ui::metrics::camBtnH())))
        doFeedsAutofill(st);
    if (busy && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Wait for the current CAM operation to finish.");
    ImGui::SameLine(0.0f, gap);
    if (ImGui::Button("Apply", ImVec2(buttonWidth, ui::metrics::camBtnH()))) {
        const nlohmann::json update = {
            {"name", std::string(g.opName)},
            {"feed", g.fFeed},
            {"rpm", g.fRpm},
            {"stepover", g.fStepover},
            {"stepdown", g.fStepdown},
            {"stock_to_leave", g.fStockLeave},
            {"heights", {{"top", g.hTop}, {"bottom", g.hBottom},
                         {"clearance", g.hClear}, {"retract", g.hRetract}}}};
        const nlohmann::json result = applyOps(
            st, nlohmann::json::array({nlohmann::json{
                    {"op", "update_operation"}, {"op_id", opIdentity},
                    {"operation", update}}}));
        if (result.contains("revision")) {
            for (int si = 0; si < (int)g.mirror.setups().size(); ++si) {
                if (g.mirror.setups()[si].id != setupIdentity) continue;
                g.selSetup = si;
                for (int oi = 0; oi < (int)g.mirror.setups()[si].ops.size(); ++oi)
                    if (g.mirror.setups()[si].ops[oi].id == opIdentity) {
                        g.selOp = oi;
                        break;
                    }
                break;
            }
            g.status = "operation updated — regenerate required";
        }
    }
    if (busy && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Wait for the current CAM operation to finish.");
    if (busy) ImGui::EndDisabled();
}

// Async and cooldown-guarded like refreshDialects; `force` reloads after a save.
void refreshMachines(AppState& st, bool force = false, const std::string& select = {}) {
    if (!force && (!g.machines.empty() || ImGui::GetTime() < g.machinesNextTry)) return;
    if (g.machinesInflight) return;
    g.machinesInflight = true;
    st.rpc.call("cam_library_list", {{"kind", "machine"}}, [select](const core::RpcResult& r) {
        g.machinesInflight = false;
        if (!r.ok || !r.result.contains("machines") || !r.result["machines"].is_array()) {
            g.machinesNextTry = ImGui::GetTime() + 10.0;
            return;
        }
        const std::string keep = !select.empty() ? select
            : (g.machineIdx >= 0 && g.machineIdx < (int)g.machines.size())
                ? g.machines[g.machineIdx].id : std::string();
        g.machines.clear();
        g.machineIdx = -1;
        for (const auto& m : r.result["machines"]) {
            CamUI::MachineChoice c;
            c.id = m.value("id", std::string());
            c.name = m.value("name", c.id);
            c.post = m.value("post_dialect", std::string());
            c.verified = m.value("verified", false);
            if (m.contains("heads") && m["heads"].is_array())
                for (const auto& h : m["heads"])
                    c.heads.emplace_back(h.value("id", std::string()),
                                         h.value("label", h.value("id", std::string())));
            if (c.id.empty()) continue;
            const std::string want = g.wantMachine.empty() ? keep : g.wantMachine;
            if (c.id == want) {
                g.machineIdx = (int)g.machines.size();
                for (int h = 0; h < (int)c.heads.size(); ++h)
                    if (c.heads[h].first == g.wantHead) g.headIdx = h + 1;
            }
            g.machines.push_back(std::move(c));
        }
        g.wantMachine.clear();
        if (g.machines.empty()) g.machinesNextTry = ImGui::GetTime() + 10.0;
        if (!select.empty()) g.detailId.clear();   // reload the saved machine's fields
    });
}

// Fill the edit buffers from the library entry's own (head-less) fields.
void loadMachineDetail(AppState& st) {
    if (g.machineIdx < 0 || g.machineIdx >= (int)g.machines.size() || g.detailInflight) return;
    const std::string id = g.machines[g.machineIdx].id;
    if (g.detailId == id) return;
    g.detailInflight = true;
    st.rpc.call("cam_library_get", {{"kind", "machine"}, {"id", id}},
                [id](const core::RpcResult& r) {
        g.detailInflight = false;
        g.detailId = id;
        if (!r.ok) {
            g.machineNote = "cam_library_get: " + (r.err.empty() ? std::string("failed") : r.err);
            return;
        }
        const auto& e = r.result;
        auto f = [&](const char* key) { return e.contains(key) && e[key].is_number()
                                                   ? (float)e[key].get<double>() : 0.0f; };
        if (e.contains("travel_mm") && e["travel_mm"].is_array() && e["travel_mm"].size() == 3)
            for (int i = 0; i < 3; ++i) g.mTravel[i] = (float)e["travel_mm"][i].get<double>();
        g.mMinRpm = f("min_rpm");
        g.mMaxRpm = f("max_rpm");
        g.mFeed = f("max_feed_mm_min");
        g.mRapidXY = f("rapid_xy_mm_min");
        g.mRapidZ = f("rapid_z_mm_min");
        const std::string post = e.value("post_dialect", std::string());
        g.mPostIdx = -1;
        for (int i = 0; i < (int)g.dialects.size(); ++i)
            if (g.dialects[i] == post) g.mPostIdx = i;
        const std::string mine = "My " + e.value("name", e.value("label", id));
        std::snprintf(g.mName, sizeof(g.mName), "%s", mine.c_str());
        g.machineNote.clear();
    });
}

std::string machineTargetSetup() {
    const auto& setups = g.mirror.setups();
    if (setups.empty()) return {};
    return setups[std::clamp(g.selSetup, 0, (int)setups.size() - 1)].id;
}

// Put library machine `id` (with the chosen toolhead) on the target setup and set the post.
void applyMachine(AppState& st, const std::string& id, const std::string& head) {
    nlohmann::json params{{"doc_id", g.docId}, {"kind", "machine"}, {"id", id},
                          {"setup_id", machineTargetSetup()}};
    if (!head.empty()) params["head"] = head;
    nlohmann::json r, tree;
    if (!camCall(st, "cam_library_apply", params, r)) return;
    if (camCall(st, "cam_tree", {{"doc_id", g.docId}}, tree)) loadTree(tree);
    g.status = "machine set — regenerate required";
    std::string note;
    if (r.contains("warnings") && r["warnings"].is_array())
        for (const auto& w : r["warnings"]) if (w.is_string()) note += w.get<std::string>() + "\n";
    g.machineNote = note;
}

void drawMachineInspector(AppState& st) {
    if (g.selKind != 2 && g.selKind != 4) return;
    refreshMachines(st);
    fmSectionDivider("Machine");
    if (g.docId.empty() || g.mirror.setups().empty()) {
        ImGui::TextDisabled("Add a setup first: Extract Part creates one.");
        return;
    }
    if (g.machines.empty()) {
        ImGui::TextDisabled(g.machinesInflight ? "loading machines…" : "no machine library");
        return;
    }
    const std::string current = g.mirror.setups()[std::clamp(
        g.selSetup, 0, (int)g.mirror.setups().size() - 1)].machine;
    ImGui::TextDisabled("Setup machine: %s  |  post: %s",
                        current.empty() ? "mill" : current.c_str(), g.mirror.post().c_str());

    const auto* sel = (g.machineIdx >= 0 && g.machineIdx < (int)g.machines.size())
                          ? &g.machines[g.machineIdx] : nullptr;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##cam_machine", sel ? sel->name.c_str() : "Choose a machine…")) {
        for (int i = 0; i < (int)g.machines.size(); ++i) {
            const bool chosen = (i == g.machineIdx);
            if (ImGui::Selectable(g.machines[i].name.c_str(), chosen)) {
                g.machineIdx = i;
                g.headIdx = 0;
            }
            if (chosen) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    sel = (g.machineIdx >= 0 && g.machineIdx < (int)g.machines.size())
              ? &g.machines[g.machineIdx] : nullptr;
    if (!sel) return;
    loadMachineDetail(st);

    std::string head;
    if (!sel->heads.empty()) {
        g.headIdx = std::clamp(g.headIdx, 0, (int)sel->heads.size());
        const char* preview = g.headIdx == 0 ? "Default toolhead"
                                             : sel->heads[g.headIdx - 1].second.c_str();
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##cam_head", preview)) {
            if (ImGui::Selectable("Default toolhead", g.headIdx == 0)) g.headIdx = 0;
            for (int i = 0; i < (int)sel->heads.size(); ++i)
                if (ImGui::Selectable(sel->heads[i].second.c_str(), g.headIdx == i + 1))
                    g.headIdx = i + 1;
            ImGui::EndCombo();
        }
        if (g.headIdx > 0) head = sel->heads[g.headIdx - 1].first;
    }
    if (!sel->verified) {
        const float* warn = ui::palette.statusWarn;
        ImGui::PushTextWrapPos();
        ImGui::TextColored(ImVec4(warn[0], warn[1], warn[2], warn[3]),
                           "Starting values from published specs: measure your machine's "
                           "travel and speeds before trusting them.");
        ImGui::PopTextWrapPos();
    }

    const bool busy = camBusy();
    if (busy) ImGui::BeginDisabled();
    if (ImGui::Button("Use on setup", ImVec2(-FLT_MIN, ui::metrics::camBtnH())))
        applyMachine(st, sel->id, head);

    if (g.openCustomize) {
        ImGui::SetNextItemOpen(true);
        g.openCustomize = false;
    }
    if (ImGui::CollapsingHeader("Customize (save as my machine)")) {
        if (g.detailId != sel->id) {
            ImGui::TextDisabled("loading…");
        } else {
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("##cam_machine_name", g.mName, sizeof(g.mName));
            if (ImGui::BeginTable("##cam_machine_fields", 2, ImGuiTableFlags_SizingStretchProp)) {
                auto label = [](const char* text) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("%s", text);
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-FLT_MIN);
                };
                label("Travel XYZ (mm)");
                ImGui::InputFloat3("##travel", g.mTravel, "%.0f");
                label("Min RPM");
                ImGui::InputFloat("##min_rpm", &g.mMinRpm, 0.0f, 0.0f, "%.0f");
                label("Max RPM");
                ImGui::InputFloat("##max_rpm", &g.mMaxRpm, 0.0f, 0.0f, "%.0f");
                label("Max feed (mm/min)");
                ImGui::InputFloat("##max_feed", &g.mFeed, 0.0f, 0.0f, "%.0f");
                label("Rapid XY (mm/min)");
                ImGui::InputFloat("##rapid_xy", &g.mRapidXY, 0.0f, 0.0f, "%.0f");
                label("Rapid Z (mm/min)");
                ImGui::InputFloat("##rapid_z", &g.mRapidZ, 0.0f, 0.0f, "%.0f");
                label("Controller (post)");
                const char* postPreview = (g.mPostIdx >= 0 && g.mPostIdx < (int)g.dialects.size())
                                              ? g.dialects[g.mPostIdx].c_str() : "(profile's)";
                if (ImGui::BeginCombo("##machine_post", postPreview)) {
                    for (int i = 0; i < (int)g.dialects.size(); ++i)
                        if (ImGui::Selectable(g.dialects[i].c_str(), i == g.mPostIdx))
                            g.mPostIdx = i;
                    ImGui::EndCombo();
                }
                ImGui::EndTable();
            }
            ImGui::TextDisabled("Toolheads come along; the one picked above becomes the default.");
            if (ImGui::Button("Save as my machine and use it",
                              ImVec2(-FLT_MIN, ui::metrics::camBtnH()))) {
                nlohmann::json entry{
                    {"name", std::string(g.mName)}, {"based_on", sel->id},
                    {"travel", {g.mTravel[0], g.mTravel[1], g.mTravel[2]}},
                    {"min_rpm", g.mMinRpm}, {"max_rpm", g.mMaxRpm}, {"max_feed", g.mFeed},
                    {"rapid_xy", g.mRapidXY}, {"rapid_z", g.mRapidZ}};
                if (g.mPostIdx >= 0 && g.mPostIdx < (int)g.dialects.size())
                    entry["post_dialect"] = g.dialects[g.mPostIdx];
                if (!head.empty()) entry["default_head"] = head;
                nlohmann::json saved;
                if (camCall(st, "cam_library_save", {{"kind", "machine"}, {"entry", entry}}, saved)) {
                    const std::string id = saved.value("id", std::string());
                    applyMachine(st, id, std::string());
                    refreshMachines(st, true, id);
                    g.status = "saved machine '" + id + "' to your library";
                }
            }
        }
    }
    if (busy) ImGui::EndDisabled();
    if (!g.machineNote.empty()) {
        ImGui::PushTextWrapPos();
        ImGui::TextDisabled("%s", g.machineNote.c_str());
        ImGui::PopTextWrapPos();
    }
}

// ─────────────────────────────────────────────────────────────── cutter editor ──
const char* const kToolTypes[] = {
    "endmill_flat", "endmill_ball", "endmill_bull", "chamfer_mill", "face_mill", "vbit",
    "slot_mill", "dovetail_mill", "thread_mill", "drill", "spot_drill", "center_drill", "tap",
    "reamer", "boring_bar", "turning_general", "grooving_tool", "threading_tool",
    "parting_tool", "boring_bar_id", "laser_head", "plasma_torch", "waterjet_head", "probe"};
constexpr int kToolTypeCount = (int)(sizeof(kToolTypes) / sizeof(kToolTypes[0]));

double jd(const nlohmann::json& j, const char* key, double fallback = 0.0) {
    return j.contains(key) && j[key].is_number() ? j[key].get<double>() : fallback;
}

// The editor holds mm whatever unit is shown.
float toMm(float shown) { return g.toolInches ? shown * 25.4f : shown; }
float fromMm(double mm) { return (float)(g.toolInches ? mm / 25.4 : mm); }

void loadToolBuffers(const CamToolRow& t) {
    if (g.loadedTool == t.number && g.loadedToolRevision == g.mirror.revision()) return;
    g.loadedTool = t.number;
    g.loadedToolRevision = g.mirror.revision();
    const nlohmann::json& d = t.detail;
    std::snprintf(g.tName, sizeof(g.tName), "%s", t.name.c_str());
    g.tType = 0;
    for (int i = 0; i < kToolTypeCount; ++i)
        if (t.type == kToolTypes[i]) g.tType = i;
    g.tDia = (float)jd(d, "diameter", t.diameter);
    g.tCorner = (float)jd(d, "corner_radius");
    g.tTip = (float)jd(d, "tip_angle");
    g.tFlutes = (int)jd(d, "flutes", 2);
    g.tFlute = (float)jd(d, "flute_length");
    g.tShoulder = (float)jd(d, "shoulder_length");
    g.tOverall = (float)jd(d, "overall_length");
    g.tShank = (float)jd(d, "shank_diameter");
    g.tHolderD = (float)jd(d, "holder_diameter");
    g.tHolderL = (float)jd(d, "holder_length");
}

// The edit buffers as Tool JSON (mm), and what is wrong with them: the core's own checks
// (cam::tool_problem), asked here first so the user sees them before Apply.
nlohmann::json editedTool(int number) {
    return {{"number", number}, {"name", std::string(g.tName)}, {"type", kToolTypes[g.tType]},
            {"diameter", g.tDia}, {"corner_radius", g.tCorner}, {"tip_angle", g.tTip},
            {"flutes", g.tFlutes}, {"flute_length", g.tFlute}, {"shoulder_length", g.tShoulder},
            {"overall_length", g.tOverall}, {"shank_diameter", g.tShank},
            {"holder_diameter", g.tHolderD}, {"holder_length", g.tHolderL}};
}
std::vector<std::string> toolProblems() {
    std::vector<std::string> out;
    if (!(g.tDia > 0)) out.push_back("Diameter must be more than 0.");
    if (g.tCorner < 0 || g.tCorner > g.tDia * 0.5f + 1e-6f)
        out.push_back("Corner radius must be between 0 and half the diameter.");
    if (g.tTip < 0 || g.tTip >= 180) out.push_back("Tip angle must be from 0 up to 180 degrees.");
    if (g.tFlutes < 0) out.push_back("Flutes can't be negative.");
    const float lengths[] = {g.tFlute, g.tShoulder, g.tOverall, g.tShank, g.tHolderD, g.tHolderL};
    for (float v : lengths)
        if (v < 0) { out.push_back("Lengths and diameters can't be negative."); break; }
    if (g.tOverall > 0 && g.tFlute > g.tOverall + 1e-6f)
        out.push_back("Flute length is longer than the whole tool.");
    if (g.tOverall > 0 && g.tShoulder > g.tOverall + 1e-6f)
        out.push_back("Shoulder length is longer than the whole tool.");
    return out;
}

void selectToolNumber(int number) {
    for (int i = 0; i < (int)g.mirror.tools().size(); ++i)
        if (g.mirror.tools()[i].number == number) {
            g.selKind = 6;
            g.selTool = i;
        }
}
int nextToolNumber() {
    int n = 1;
    for (const auto& t : g.mirror.tools()) n = std::max(n, t.number + 1);
    return n;
}

void searchToolLibrary(AppState& st) {
    if (g.libInflight) return;
    g.libInflight = true;
    st.rpc.call("cam_library_search",
                {{"kind", "tool"}, {"query", std::string(g.libQuery)}, {"limit", 30}},
                [](const core::RpcResult& r) {
        g.libInflight = false;
        g.libResults = (r.ok && r.result.contains("results") && r.result["results"].is_array())
                           ? r.result["results"] : nlohmann::json::array();
        if (!r.ok) g.status = "cam_library_search: " + (r.err.empty() ? std::string("failed") : r.err);
    });
}

// One label | value row of a length shown in the editor's unit.
bool lengthRow(const char* label, const char* id, float& mm) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", label);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
    float shown = fromMm(mm);
    const bool changed = ImGui::InputFloat(id, &shown, 0.0f, 0.0f, g.toolInches ? "%.4f in" : "%.3f mm");
    if (changed) mm = toMm(shown);
    return changed;
}

void drawToolEditor(AppState& st) {
    if (g.selKind != 6) return;
    const auto& tools = g.mirror.tools();
    if (g.selTool < 0 || g.selTool >= (int)tools.size()) return;
    const CamToolRow tool = tools[g.selTool];
    loadToolBuffers(tool);

    fmSectionDivider("Cutter");
    if (g.scrollToEditor) { ImGui::SetScrollHereY(0.0f); g.scrollToEditor = false; }
    ImGui::Text("T%d  %s", tool.number, tool.name.c_str());
    if (g.activeTool == tool.number) {
        ImGui::SameLine();
        ImGui::TextDisabled("(used for new operations)");
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputText("##cam_tool_name", g.tName, sizeof(g.tName));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##cam_tool_type", kToolTypes[g.tType])) {
        for (int i = 0; i < kToolTypeCount; ++i)
            if (ImGui::Selectable(kToolTypes[i], i == g.tType)) g.tType = i;
        ImGui::EndCombo();
    }
    if (ImGui::RadioButton("mm", !g.toolInches)) g.toolInches = false;
    ImGui::SameLine();
    if (ImGui::RadioButton("inch", g.toolInches)) g.toolInches = true;

    if (ImGui::BeginTable("##cam_tool_fields", 2, ImGuiTableFlags_SizingStretchProp)) {
        lengthRow("Diameter", "##dia", g.tDia);
        lengthRow("Corner radius", "##corner", g.tCorner);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Tip angle");
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputFloat("##tip", &g.tTip, 0.0f, 0.0f, "%.1f deg");
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Flutes");
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputInt("##flutes", &g.tFlutes);
        lengthRow("Flute length", "##flute", g.tFlute);
        lengthRow("Shoulder length", "##shoulder", g.tShoulder);
        lengthRow("Overall length", "##overall", g.tOverall);
        lengthRow("Shank diameter", "##shank", g.tShank);
        lengthRow("Holder diameter", "##holder_d", g.tHolderD);
        lengthRow("Holder length", "##holder_l", g.tHolderL);
        ImGui::EndTable();
    }
    ImGui::TextDisabled("Simulation checks the holder for collisions.");

    const std::vector<std::string> problems = toolProblems();
    if (!problems.empty()) {
        const float* warn = ui::palette.statusWarn;
        ImGui::PushTextWrapPos();
        for (const auto& p : problems)
            ImGui::TextColored(ImVec4(warn[0], warn[1], warn[2], warn[3]), "%s", p.c_str());
        ImGui::PopTextWrapPos();
    }

    const float gap = ui::metrics::camBtnGap();
    const float half = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
    const ImVec2 btn(half, ui::metrics::camBtnH());
    const bool busy = camBusy();
    if (busy) ImGui::BeginDisabled();
    if (!problems.empty()) ImGui::BeginDisabled();
    if (ImGui::Button("Apply##tool", btn)) {
        const nlohmann::json r = applyOps(st, nlohmann::json::array({nlohmann::json{
            {"op", "update_tool"}, {"number", tool.number}, {"tool", editedTool(tool.number)}}}));
        if (r.contains("revision")) {
            selectToolNumber(tool.number);
            g.status = "T" + std::to_string(tool.number) + " updated — regenerate required";
        }
    }
    ImGui::SameLine(0.0f, gap);
    if (ImGui::Button("Duplicate", btn)) {
        const int n = nextToolNumber();
        nlohmann::json copy = tool.detail.is_object() ? tool.detail : nlohmann::json::object();
        copy.update(editedTool(n));
        copy["name"] = std::string(g.tName) + " copy";
        const nlohmann::json r =
            applyOps(st, nlohmann::json::array({nlohmann::json{{"op", "add_tool"}, {"tool", copy}}}));
        if (r.contains("revision")) {
            selectToolNumber(n);
            g.status = "duplicated as T" + std::to_string(n);
        }
    }
    if (ImGui::Button("Save to library", btn)) {
        nlohmann::json t = editedTool(0);
        t.erase("number");
        nlohmann::json saved;
        if (camCall(st, "cam_library_save",
                    {{"kind", "tool"}, {"entry", {{"name", std::string(g.tName)}, {"tool", t}}}}, saved))
            g.status = "saved '" + saved.value("id", std::string()) + "' to your machining library";
    }
    if (!problems.empty()) ImGui::EndDisabled();
    ImGui::SameLine(0.0f, gap);
    if (ImGui::Button("Use for new ops", btn)) {
        g.activeTool = tool.number;
        g.status = "new operations use T" + std::to_string(tool.number);
    }
    int usedBy = 0;
    for (const auto& s : g.mirror.setups())
        for (const auto& o : s.ops) usedBy += o.tool_number == tool.number;
    if (usedBy > 0) ImGui::BeginDisabled();
    if (ImGui::Button("Delete tool", ImVec2(-FLT_MIN, ui::metrics::camBtnH()))) {
        const nlohmann::json r = applyOps(st, nlohmann::json::array({nlohmann::json{
            {"op", "remove_tool"}, {"number", tool.number}}}));
        if (r.contains("revision")) {
            if (g.activeTool == tool.number) g.activeTool = 0;
            g.selKind = 0;
            g.selTool = -1;
            g.status = "removed T" + std::to_string(tool.number);
        }
    }
    if (usedBy > 0) {
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%d operation(s) use this tool; move them to another tool first.", usedBy);
    }

    fmSectionDivider("Add a cutter from the library");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.7f);
    const bool enter = ImGui::InputTextWithHint("##cam_lib_query", "e.g. ball 6, vbit, drill 5",
                                                g.libQuery, sizeof(g.libQuery),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine(0.0f, gap);
    if (ImGui::Button("Search", ImVec2(-FLT_MIN, 0)) || enter) searchToolLibrary(st);
    if (g.libInflight) ImGui::TextDisabled("searching…");
    if (!g.libResults.empty() &&
        ImGui::BeginTable("##cam_lib_results", 2, ImGuiTableFlags_SizingStretchProp |
                                                      ImGuiTableFlags_RowBg)) {
        for (const auto& e : g.libResults) {
            const std::string id = e.value("id", std::string());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%s", e.value("name", id).c_str());
            ImGui::TableNextColumn();
            ImGui::PushID(id.c_str());
            if (ImGui::SmallButton("Add")) {
                nlohmann::json r;
                if (camCall(st, "cam_library_apply", {{"doc_id", g.docId}, {"kind", "tool"}, {"id", id}}, r)) {
                    nlohmann::json tree;
                    if (camCall(st, "cam_tree", {{"doc_id", g.docId}}, tree)) loadTree(tree);
                    const int n = r.value("number", 0);
                    selectToolNumber(n);
                    g.status = "added " + e.value("name", id) + " as T" + std::to_string(n);
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (busy) ImGui::EndDisabled();
}

// ──────────────────────────────────────────────────────────────── stock editor ──
void refreshMaterials(AppState& st) {
    if (!g.materials.empty() || g.materialsInflight) return;
    g.materialsInflight = true;
    st.rpc.call("cam_materials", nlohmann::json::object(), [](const core::RpcResult& r) {
        g.materialsInflight = false;
        if (!r.ok || !r.result.contains("materials")) return;
        for (const auto& m : r.result["materials"]) {
            const std::string id = m.value("id", std::string());
            if (!id.empty()) g.materials.emplace_back(id, m.value("name", id));
        }
        g.loadedStockRevision = -1;   // pick the material index up again
    });
}
void refreshSavedStocks(AppState& st, bool force = false) {
    if ((g.savedStocksLoaded && !force) || g.savedStocksInflight) return;
    g.savedStocksInflight = true;
    st.rpc.call("cam_library_list", {{"kind", "stock"}}, [](const core::RpcResult& r) {
        g.savedStocksInflight = false;
        g.savedStocksLoaded = true;
        g.savedStocks.clear();
        if (!r.ok || !r.result.contains("stocks")) return;
        for (const auto& s : r.result["stocks"])
            g.savedStocks.emplace_back(s.value("id", std::string()), s.value("name", std::string()));
    });
}

bool vec3Of(const nlohmann::json& j, const char* key, float out[3]) {
    if (!j.contains(key) || !j[key].is_array() || j[key].size() != 3) return false;
    for (int i = 0; i < 3; ++i) out[i] = (float)j[key][i].get<double>();
    return true;
}

void loadStockBuffers(const CamSetupRow& s) {
    if (g.loadedStockSetup == s.id && g.loadedStockRevision == g.mirror.revision()) return;
    g.loadedStockSetup = s.id;
    g.loadedStockRevision = g.mirror.revision();
    const nlohmann::json& k = s.stock;
    const std::string type = k.value("type", std::string("box_offset"));
    g.sKind = (type == "box") ? 1 : (type == "cylinder" || type == "cylinder_offset") ? 2 : 0;
    g.sOffXY = (float)jd(k, "off_xy");
    g.sOffTop = (float)jd(k, "off_ztop");
    g.sOffBot = (float)jd(k, "off_zbot");
    float mn[3] = {0, 0, 0}, mx[3] = {0, 0, 0};
    vec3Of(k, "min", mn);
    vec3Of(k, "max", mx);
    for (int i = 0; i < 3; ++i) {
        g.sMin[i] = mn[i];
        g.sSize[i] = mx[i] - mn[i];
    }
    vec3Of(k, "base", g.sBase);
    g.sRadius = (float)jd(k, "radius");
    g.sHeight = (float)jd(k, "height");
    const std::string mat = k.value("material", std::string("aluminum"));
    g.sMaterial = -1;
    for (int i = 0; i < (int)g.materials.size(); ++i)
        if (g.materials[i].first == mat) g.sMaterial = i;
    g.sZero = 0;
}

// The part's box, from a part-sized allowance stock (its extent less its allowances).
bool partBoxFromStock(const nlohmann::json& k, float lo[3], float hi[3]) {
    if (k.value("type", std::string()) != "box_offset") return false;
    float mn[3], mx[3];
    if (!vec3Of(k, "min", mn) || !vec3Of(k, "max", mx)) return false;
    if (!(mx[0] > mn[0] && mx[1] > mn[1] && mx[2] > mn[2])) return false;
    const float xy = (float)jd(k, "off_xy"), top = (float)jd(k, "off_ztop"), bot = (float)jd(k, "off_zbot");
    lo[0] = mn[0] + xy; lo[1] = mn[1] + xy; lo[2] = mn[2] + bot;
    hi[0] = mx[0] - xy; hi[1] = mx[1] - xy; hi[2] = mx[2] - top;
    return hi[0] > lo[0] && hi[1] > lo[1] && hi[2] >= lo[2];
}

std::string stockMaterial(const CamSetupRow& s) {
    if (g.sMaterial >= 0 && g.sMaterial < (int)g.materials.size()) return g.materials[g.sMaterial].first;
    return s.stock.value("material", std::string("aluminum"));
}

// set_stock (+ set_wcs for a program-zero preset) for the edited stock around part box lo..hi.
nlohmann::json stockOps(const CamSetupRow& s, const float lo[3], const float hi[3], bool havePart) {
    nlohmann::json stock = {{"material", stockMaterial(s)}};
    float mn[3] = {0, 0, 0}, mx[3] = {0, 0, 0};
    if (g.sKind == 0) {
        stock["type"] = "box_offset";
        stock["off_xy"] = g.sOffXY;
        stock["off_ztop"] = g.sOffTop;
        stock["off_zbot"] = g.sOffBot;
        if (havePart) {
            mn[0] = lo[0] - g.sOffXY; mn[1] = lo[1] - g.sOffXY; mn[2] = lo[2] - g.sOffBot;
            mx[0] = hi[0] + g.sOffXY; mx[1] = hi[1] + g.sOffXY; mx[2] = hi[2] + g.sOffTop;
            stock["min"] = {mn[0], mn[1], mn[2]};
            stock["max"] = {mx[0], mx[1], mx[2]};
        }
    } else if (g.sKind == 1) {
        for (int i = 0; i < 3; ++i) { mn[i] = g.sMin[i]; mx[i] = g.sMin[i] + g.sSize[i]; }
        stock["type"] = "box";
        stock["min"] = {mn[0], mn[1], mn[2]};
        stock["max"] = {mx[0], mx[1], mx[2]};
    } else {
        stock["type"] = "cylinder";
        stock["base"] = {g.sBase[0], g.sBase[1], g.sBase[2]};
        stock["radius"] = g.sRadius;
        stock["height"] = g.sHeight;
        mn[0] = g.sBase[0] - g.sRadius; mn[1] = g.sBase[1] - g.sRadius; mn[2] = g.sBase[2];
        mx[0] = g.sBase[0] + g.sRadius; mx[1] = g.sBase[1] + g.sRadius; mx[2] = g.sBase[2] + g.sHeight;
    }
    nlohmann::json ops = nlohmann::json::array(
        {nlohmann::json{{"op", "set_stock"}, {"setup_id", s.id}, {"stock", stock}}});
    const bool sized = g.sKind != 0 || havePart;
    if (g.sZero > 0 && sized) {
        nlohmann::json wcs = s.wcs.is_object() ? s.wcs : nlohmann::json::object();
        const float cx = (mn[0] + mx[0]) * 0.5f, cy = (mn[1] + mx[1]) * 0.5f;
        if (g.sZero == 1) wcs["origin"] = {cx, cy, mx[2]};
        else if (g.sZero == 2) wcs["origin"] = {mn[0], mn[1], mx[2]};
        else wcs["origin"] = {mn[0], mn[1], mn[2]};
        ops.push_back({{"op", "set_wcs"}, {"setup_id", s.id}, {"wcs", wcs}});
    }
    return ops;
}

void applyStock(AppState& st, const CamSetupRow& s) {
    float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
    if (g.sKind != 0 || partBoxFromStock(s.stock, lo, hi)) {
        const nlohmann::json r = applyOps(st, stockOps(s, lo, hi, g.sKind == 0));
        if (r.contains("revision")) g.status = "stock updated — regenerate required";
        return;
    }
    // No part-sized stock yet: measure the part, then size the allowance around it.
    const std::string sid = s.id;
    AppState* stp = &st;
    extractFromDoc(st, "stock", 0.0, [sid, stp](const nlohmann::json& ex) {
        if (!ex.contains("stock")) return;
        g.lastExtract = ex;
        const nlohmann::json& box = ex["stock"]["box"];
        float plo[3], phi[3];
        if (!vec3Of(box, "min", plo) || !vec3Of(box, "max", phi)) return;
        for (const auto& row : g.mirror.setups())
            if (row.id == sid) {
                const nlohmann::json r = applyOps(*stp, stockOps(row, plo, phi, true));
                if (r.contains("revision")) g.status = "stock sized from the part — regenerate required";
                break;
            }
    });
}

bool floatRow(const char* label, const char* id, float* v, int n) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", label);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (n == 3) return ImGui::InputFloat3(id, v, "%.2f");
    return ImGui::InputFloat(id, v, 0.0f, 0.0f, "%.2f mm");
}

void drawStockEditor(AppState& st) {
    if (g.selKind != 3 || g.mirror.setups().empty()) return;
    refreshMaterials(st);
    refreshSavedStocks(st);
    const auto& setups = g.mirror.setups();
    const CamSetupRow s = setups[std::clamp(g.selSetup, 0, (int)setups.size() - 1)];
    loadStockBuffers(s);
    g.showStock = true;   // the stock box draws against the part while it is being edited

    fmSectionDivider("Stock");
    if (g.scrollToEditor) { ImGui::SetScrollHereY(0.0f); g.scrollToEditor = false; }
    ImGui::TextDisabled("%s  |  mm, part coordinates", s.name.c_str());
    const char* kinds[] = {"Part + allowance", "Fixed box (blank)", "Cylinder (bar)"};
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::Combo("##cam_stock_kind", &g.sKind, kinds, 3);

    float plo[3] = {0, 0, 0}, phi[3] = {0, 0, 0};
    const bool havePart = partBoxFromStock(s.stock, plo, phi);
    if (ImGui::BeginTable("##cam_stock_fields", 2, ImGuiTableFlags_SizingStretchProp)) {
        if (g.sKind == 0) {
            floatRow("Around (X/Y)", "##off_xy", &g.sOffXY, 1);
            floatRow("Above the top", "##off_top", &g.sOffTop, 1);
            floatRow("Below the bottom", "##off_bot", &g.sOffBot, 1);
        } else if (g.sKind == 1) {
            floatRow("Size X Y Z", "##size", g.sSize, 3);
            floatRow("Min corner", "##min", g.sMin, 3);
        } else {
            floatRow("Radius", "##radius", &g.sRadius, 1);
            floatRow("Length (Z)", "##height", &g.sHeight, 1);
            floatRow("Base centre", "##base", g.sBase, 3);
        }
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Material");
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        const std::string matNow = stockMaterial(s);
        const char* matPreview = (g.sMaterial >= 0 && g.sMaterial < (int)g.materials.size())
                                     ? g.materials[g.sMaterial].second.c_str() : matNow.c_str();
        if (ImGui::BeginCombo("##cam_stock_mat", matPreview)) {
            for (int i = 0; i < (int)g.materials.size(); ++i)
                if (ImGui::Selectable(g.materials[i].second.c_str(), i == g.sMaterial)) g.sMaterial = i;
            ImGui::EndCombo();
        }
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Program zero");
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        const char* zeros[] = {"Leave as is", "Stock top, centre", "Stock top, front-left corner",
                               "Stock bottom, front-left corner"};
        ImGui::Combo("##cam_stock_zero", &g.sZero, zeros, 4);
        ImGui::EndTable();
    }
    if ((g.sKind == 1 || g.sKind == 2) && havePart &&
        ImGui::Button(g.sKind == 1 ? "Centre the blank on the part" : "Fit the bar around the part")) {
        if (g.sKind == 1) {
            for (int i = 0; i < 2; ++i) g.sMin[i] = (plo[i] + phi[i]) * 0.5f - g.sSize[i] * 0.5f;
            g.sMin[2] = phi[2] - g.sSize[2];   // top flush with the part top
        } else {
            g.sBase[0] = (plo[0] + phi[0]) * 0.5f;
            g.sBase[1] = (plo[1] + phi[1]) * 0.5f;
            g.sBase[2] = plo[2];
            g.sRadius = 0.5f * std::max(phi[0] - plo[0], phi[1] - plo[1]) + 1.0f;
            g.sHeight = phi[2] - plo[2];
        }
    }

    // Blocking problems refuse Apply; a part outside the blank is only a warning (a second
    // setup may machine the rest).
    std::vector<std::string> problems;
    if (g.sKind == 0 && (g.sOffXY < 0 || g.sOffTop < 0 || g.sOffBot < 0))
        problems.push_back("Allowances can't be negative.");
    if (g.sKind == 1 && !(g.sSize[0] > 0 && g.sSize[1] > 0 && g.sSize[2] > 0))
        problems.push_back("The blank needs a size in X, Y and Z.");
    if (g.sKind == 2 && !(g.sRadius > 0 && g.sHeight > 0))
        problems.push_back("The bar needs a radius and a length.");
    const bool blocking = !problems.empty();
    if (g.sKind == 1 && havePart &&
        (g.sMin[0] > plo[0] || g.sMin[1] > plo[1] || g.sMin[2] > plo[2] + 1e-3f ||
         g.sMin[0] + g.sSize[0] < phi[0] || g.sMin[1] + g.sSize[1] < phi[1] ||
         g.sMin[2] + g.sSize[2] < phi[2] - 1e-3f))
        problems.push_back("The part sticks out of this blank.");
    const float* warn = ui::palette.statusWarn;
    ImGui::PushTextWrapPos();
    for (const auto& p : problems)
        ImGui::TextColored(ImVec4(warn[0], warn[1], warn[2], warn[3]), "%s", p.c_str());
    ImGui::PopTextWrapPos();

    const bool busy = camBusy();
    if (busy) ImGui::BeginDisabled();
    if (blocking) ImGui::BeginDisabled();
    if (ImGui::Button("Apply stock", ImVec2(-FLT_MIN, ui::metrics::camBtnH()))) applyStock(st, s);
    if (blocking) ImGui::EndDisabled();

    fmSectionDivider("Reuse");
    const float gap = ui::metrics::camBtnGap();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.65f);
    ImGui::InputTextWithHint("##cam_stock_name", "e.g. 6061 plate 100x80x12", g.stockName,
                             sizeof(g.stockName));
    ImGui::SameLine(0.0f, gap);
    const bool canSave = !blocking && g.stockName[0] != '\0';
    if (!canSave) ImGui::BeginDisabled();
    if (ImGui::Button("Save stock", ImVec2(-FLT_MIN, 0))) {
        // An allowance is saved without a size: it fits whatever part it is used on.
        const nlohmann::json ops = stockOps(s, plo, phi, false);
        nlohmann::json saved;
        if (camCall(st, "cam_library_save",
                    {{"kind", "stock"},
                     {"entry", {{"name", std::string(g.stockName)}, {"stock", ops[0]["stock"]}}}},
                    saved)) {
            g.status = "saved stock '" + saved.value("id", std::string()) + "' to your machining library";
            refreshSavedStocks(st, true);
        }
    }
    if (!canSave) ImGui::EndDisabled();
    if (!g.savedStocks.empty()) {
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.65f);
        const bool picked = g.savedStockIdx >= 0 && g.savedStockIdx < (int)g.savedStocks.size();
        if (ImGui::BeginCombo("##cam_saved_stock",
                              picked ? g.savedStocks[g.savedStockIdx].second.c_str() : "Saved stocks…")) {
            for (int i = 0; i < (int)g.savedStocks.size(); ++i)
                if (ImGui::Selectable(g.savedStocks[i].second.c_str(), i == g.savedStockIdx))
                    g.savedStockIdx = i;
            ImGui::EndCombo();
        }
        ImGui::SameLine(0.0f, gap);
        if (!picked) ImGui::BeginDisabled();
        if (ImGui::Button("Use", ImVec2(-FLT_MIN, 0))) {
            nlohmann::json r, tree;
            if (camCall(st, "cam_library_apply", {{"doc_id", g.docId}, {"kind", "stock"},
                                                  {"id", g.savedStocks[g.savedStockIdx].first},
                                                  {"setup_id", s.id}}, r) &&
                camCall(st, "cam_tree", {{"doc_id", g.docId}}, tree)) {
                loadTree(tree);
                g.status = "stock set to " + g.savedStocks[g.savedStockIdx].second;
            }
        }
        if (!picked) ImGui::EndDisabled();
    }
    if (busy) ImGui::EndDisabled();
}

void drawSimulationOptions() {
    fmSectionDivider("Simulation");
    ImGui::Checkbox("Gouge", &g.optGouge);
    ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
    ImGui::Checkbox("Rapid", &g.optRapid);
    ImGui::SameLine(0.0f, ui::metrics::camBtnGap());
    ImGui::Checkbox("Holder", &g.optHolder);
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderFloat("##cam_sim_resolution", &g.optRes, 0.2f, 2.0f,
                       "Resolution %.1f mm");
    drawSelectedSimEvidence();
    if (simulationIncomplete(g.sim)) {
        const float* warn = ui::palette.statusWarn;
        ImGui::TextColored(ImVec4(warn[0], warn[1], warn[2], warn[3]),
                           "Simulation INCOMPLETE — operations omitted:");
        ImGui::PushTextWrapPos();
        if (const auto* warnings = camWarnings(g.sim))
            for (const auto& warning : *warnings) drawCamWarning(warning);
        if (g.sim.is_object() && g.sim.contains("results") && g.sim["results"].is_array())
            for (const auto& result : g.sim["results"])
                if (const auto* warnings = camWarnings(result))
                    for (const auto& warning : *warnings) drawCamWarning(warning);
        if (simulationWarningCount(g.sim) == 0)
            ImGui::TextWrapped("The simulation reported missing operations without details.");
        ImGui::PopTextWrapPos();
    }
}

}  // namespace

void drawCamTreeBody(AppState& st) {
    refreshDialects(st);   // async + guarded; feeds the flavor popup + Job Setup row
    fmRowStripeReset();

    // Compact vertical rhythm (match FeatureManager): tighten ItemSpacing.y only so the job tree
    // (setups/operations/tools) doesn't read "double spaced". RAII so it unwinds on early returns.
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(ImGui::GetStyle().ItemSpacing.x, ui::metrics::camRowGap()));
    struct SpacingPop { ~SpacingPop() { ImGui::PopStyleVar(); } } spacingPop;

    // Ribbon "Flavor" dropdown: opened here (this body draws every frame in Manufacture) at the
    // mouse position, which is still on the ribbon button the frame after the click.
    if (g.flavorPopup) {
        ImGui::OpenPopup("##cam_flavor_popup");
        ImGui::SetNextWindowPos(ImGui::GetMousePos(), ImGuiCond_Appearing);
        g.flavorPopup = false;
    }
    ui::pushContextMenuStyle();
    if (ImGui::BeginPopup("##cam_flavor_popup")) {
        ImGui::TextDisabled("G-code flavor");
        ImGui::Separator();
        const CommandAvailability flavor = commandAvailability("cam_flavor", commandContext(st));
        if (!flavor.visible || !flavor.enabled) ImGui::BeginDisabled();
        if (g.dialects.empty())
            ImGui::TextDisabled(g.dialectsInflight ? "loading..." : "unavailable");
        for (int i = 0; i < (int)g.dialects.size(); ++i) {
            const bool selected = g.dialects[i] == currentDialect();
            if (ImGui::Selectable(g.dialects[i].c_str(), selected) && !selected) {
                const nlohmann::json r = applyOps(
                    st, nlohmann::json::array({nlohmann::json{
                            {"op", "set_post"}, {"post", g.dialects[i]}}}));
                if (r.contains("revision")) g.status = "post flavor: " + g.dialects[i];
            }
        }
        if (!flavor.visible || !flavor.enabled) {
            ImGui::EndDisabled();
            if (flavor.reason) ImGui::TextDisabled("%s", flavor.reason);
        }
        ImGui::EndPopup();
    }
    ui::popContextMenuStyle();

    if (g.docId.empty()) {
        ImGui::Spacing();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
        ImGui::TextDisabled("No CAM job.\n\nUse New Job or Extract Part on the Manufacture "
                            "ribbon to start one from the active part.");
        ImGui::PopTextWrapPos();
        if (!g.status.empty()) { ImGui::Spacing(); ImGui::TextDisabled("%s", g.status.c_str()); }
        return;
    }

    const auto& setups = g.mirror.setups();
    if (g.selSetup >= (int)setups.size()) g.selSetup = setups.empty() ? 0 : (int)setups.size() - 1;
    const bool generated = (g.generatedRev >= 0 && g.generatedRev == g.mirror.revision());

    // Deferred mutations: context-menu actions apply ops AFTER the tree walk (applyOps reloads
    // the mirror, which would invalidate the rows we're iterating).
    nlohmann::json pendingOps = nlohmann::json::array();

    // Draw one leaf row's selectable+label against the same frame-height rect as the pill/icon.
    // Draw one leaf row's selectable+label against the SAME frame-height rect the pill/icon use.
    // The Selectable is sized to GetFrameHeight() (matching fmRowPill's rowMax) and its text is
    // vertically centered; it is NOT given `selected` — selection is painted by fmRowPill alone
    // (a `selected` Selectable would paint ImGui's default header rect at the text-height bb, on
    // top of the full-height glass card, which is the offset/glitching band the user reported).
    auto leafSelectable = [&](const std::string& label) -> bool {
        const float rowH = ImGui::GetFrameHeight();
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
        bool clicked = ImGui::Selectable(label.c_str(), false, 0, ImVec2(0.0f, rowH));
        ImGui::PopStyleVar();
        return clicked;
    };
    // The FM row contract (feature_tree.cpp treeIcon + fmRowPill): a 6dp FramePadding.x inset, a
    // 16dp glyph, then a 4dp gap before the label. Captured here so the "(nothing yet)" notes and
    // the sub-captions line up with the rows' LABEL column instead of the pill's left edge.
    const float kIconGap    = ui::metrics::U(1);
    const float kLabelInset = ui::metrics::U(1.5f) + ui::metrics::px(kTreeIconDp) + kIconGap;
    auto leafRow = [&](const char* id, const char* icon, const char* fb,
                       const std::string& label, bool selected) -> bool {
        ImGui::PushID(id);
        FmRowRect rr = fmRowPill(selected);
        fmTreeIcon(icon, fb, kTreeIconDp);
        ImGui::SameLine(0, kIconGap);
        bool clicked = leafSelectable(label);
        fmRowPillEnd(rr, selected);
        ImGui::PopID();
        return clicked;
    };
    // A dim "(nothing here yet — do X)" note under a branch. Indented to the label column and
    // WRAPPED, not pilled: the pinned column is narrow and a frame-height pill would clip the
    // actionable half of the hint (which is the half that gets the user to G-code).
    auto emptyNote = [&](const char* text) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + kLabelInset);
        ImGui::PushTextWrapPos(0.0f);   // wrap at the content region's right edge
        ImGui::TextDisabled("%s", text);
        ImGui::PopTextWrapPos();
    };

    // ---- Job root ----
    // ImGuiTreeNodeFlags_FramePadding is REQUIRED inside an fmRowPill: without it a TreeNodeEx is
    // TEXT height drawn at the row TOP, so the label sat ~4dp above the vertically-centered icon
    // inside the frame-height pill — the mis-proportioned "CAM Job (rev N)" row. With it the node
    // IS pill height and ImGui centers the label on the pushed 4dp FramePadding.y, exactly like
    // featureRow() in feature_tree.cpp. SpanFullWidth matches the FM rows' hit box too.
    const bool jobSel = (g.selKind == 1);
    bool jobOpen = false;
    float jobLabelX = 0.0f;
    {
        FmRowRect rr = fmRowPill(jobSel);
        fmTreeIcon("new_doc", "J", kTreeIconDp);
        ImGui::SameLine(0, kIconGap);
        // ImGui reserves FontSize + 2*FramePadding.x for the collapse arrow ahead of the label.
        jobLabelX = ImGui::GetCursorPosX() + ImGui::GetFontSize() +
                    ImGui::GetStyle().FramePadding.x * 2.0f;
        std::string jobLbl = (g.mirror.name().empty() ? std::string("CAM Job") : g.mirror.name())
                             + "  (rev " + std::to_string(g.mirror.revision()) + ")";
        jobOpen = ImGui::TreeNodeEx("##cam_job",
            ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_OpenOnArrow |
            ImGuiTreeNodeFlags_SpanFullWidth | ImGuiTreeNodeFlags_FramePadding,
            "%s", jobLbl.c_str());
        if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) g.selKind = 1;
        fmRowPillEnd(rr, jobSel);
        if (!jobOpen) {
            camRowCaption(jobLabelX, g.status, camBusy());
            return;
        }
    }

    // ---- Job Setup (machine family + post flavor) ----
    {
        std::string flavor = (g.postIdx >= 0 && g.postIdx < (int)g.dialects.size())
                                 ? g.dialects[g.postIdx] : g.mirror.post();
        if (flavor.empty()) flavor = "grbl";
        if (leafRow("cam_jobsetup", "settings", "S", "Job Setup — post: " + flavor,
                    g.selKind == 2))
            g.selKind = 2;
    }

    // ---- Stock Setup (selected setup's stock summary) ----
    {
        std::string lbl = "Stock Setup";
        if (!setups.empty() && setups[g.selSetup].stock.is_object() &&
            !setups[g.selSetup].stock.empty()) {
            const auto& sk = setups[g.selSetup].stock;
            lbl += " — " + sk.value("type", std::string("box"));
            const std::string mat = sk.value("material", std::string());
            if (!mat.empty()) lbl += ", " + mat;
        } else {
            lbl += " — (none)";
        }
        // Inlined (not leafRow) so the icon slot draws a clean stock-chudware glyph instead of the
        // "extrude" atlas name falling through to the bare "K" text fallback. The chudware replicates
        // treeIcon()'s geometry exactly (reserve a frame-height Dummy, paint centered in it) so it
        // shares the size/baseline of the gear/csys glyphs on the neighbouring rows.
        const bool stockSel = (g.selKind == 3);
        ImGui::PushID("cam_stock");
        FmRowRect rr = fmRowPill(stockSel);
        {
            const float gpx    = ui::metrics::px(kTreeIconDp);
            const float insetX = ImGui::GetStyle().FramePadding.x;
            const float rowH   = ImGui::GetFrameHeight();
            ImVec2 p0 = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(insetX + gpx, rowH));
            ImDrawList* dl = ImGui::GetWindowDrawList();
            // Match the secondary-ink weight of the atlas row glyphs without reaching into
            // feature_tree.cpp's (file-static) fmSurf(): the current Text colour at ~0.85 alpha.
            ImVec4 tc = ImGui::GetStyleColorVec4(ImGuiCol_Text); tc.w *= 0.85f;
            const ImU32 ink = ImGui::ColorConvertFloat4ToU32(tc);
            const float th = ui::metrics::stroke(1.2f);
            // chudware box: a front face + a back face pushed up-right, joined at the 4 corners.
            const float x0 = p0.x + insetX, y0 = p0.y + (rowH - gpx) * 0.5f;
            const float d  = gpx * 0.28f;                // isometric depth offset
            const float fw = gpx - d, fh = gpx - d;      // front-face extent (leaves room for depth)
            ImVec2 fTL(x0, y0 + d),        fBR(x0 + fw, y0 + d + fh);
            ImVec2 fTR(fBR.x, fTL.y),      fBL(fTL.x, fBR.y);
            ImVec2 bTL(fTL.x + d, fTL.y - d), bTR(fTR.x + d, fTR.y - d), bBR(fBR.x + d, fBR.y - d);
            dl->AddRect(fTL, fBR, ink, 0.0f, 0, th);                 // front face
            dl->AddLine(fTL, bTL, ink, th);                          // top-left edge
            dl->AddLine(fTR, bTR, ink, th);                          // top-right edge
            dl->AddLine(fBR, bBR, ink, th);                          // bottom-right edge
            dl->AddLine(bTL, bTR, ink, th);                          // back top edge
            dl->AddLine(bTR, bBR, ink, th);                          // back right edge
        }
        ImGui::SameLine(0, kIconGap);
        if (leafSelectable(lbl)) g.selKind = 3;
        fmRowPillEnd(rr, stockSel);
        ImGui::PopID();
    }

    // ---- Machining Setups (WCS/machine) + their operations -------------------------------------
    for (int si = 0; si < (int)setups.size(); ++si) {
        const auto& s = setups[si];
        const bool setupSel = (g.selKind == 4 && g.selSetup == si);
        ImGui::PushID(si);
        FmRowRect rr = fmRowPill(setupSel);
        fmTreeIcon("ref_csys", "W", kTreeIconDp);
        ImGui::SameLine(0, kIconGap);
        std::string lbl = s.name + "  —  " + (s.machine.empty() ? "mill" : s.machine);
        const bool open = ImGui::TreeNodeEx("##cam_setup",
            (si == g.selSetup ? ImGuiTreeNodeFlags_DefaultOpen : 0) |
            ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanFullWidth |
            ImGuiTreeNodeFlags_FramePadding,
            "%s", lbl.c_str());
        if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) {
            g.selKind = 4; g.selSetup = si; g.selOp = -1;
        }
        fmRowPillEnd(rr, setupSel);
        if (open) {
            for (int oi = 0; oi < (int)s.ops.size(); ++oi) {
                const auto& o = s.ops[oi];
                const bool opSel = (g.selKind == 5 && g.selSetup == si && g.selOp == oi);
                std::string ol = (o.name.empty() ? o.type : o.name)
                                 + "  [T" + std::to_string(o.tool_number) + "]";
                if (o.suppressed)      ol += "  — off";
                else if (generated)    ol += (g.genWarnings > 0) ? "  — generated (!)"
                                                                 : "  — generated";
                else                   ol += "  — needs generate";
                // Wave 4c: status badge — stale when the tree moved past the last generate,
                // warn count from that generate, clean after a 0-gouge/0-rapid sim.
                const char* badge = nullptr;
                const float* badgeCol = nullptr;
                if (!o.suppressed) {
                    if (g.generatedRev >= 0 && g.generatedRev != g.mirror.revision()) {
                        badge = "stale"; badgeCol = ui::palette.statusWarn;
                    } else if (g.genWarnings > 0 && generated) {
                        static thread_local char warnBuf[24];
                        std::snprintf(warnBuf, sizeof(warnBuf), "warn %d", g.genWarnings);
                        badge = warnBuf; badgeCol = ui::palette.statusWarn;
                    } else if (const nlohmann::json* sr = simResultForSetup(s.id)) {
                        if (sr->value("gouges", 0) == 0 &&
                            sr->value("rapid_collisions", 0) == 0 &&
                            sr->value("holder_collisions", 0) == 0) {
                            badge = "clean"; badgeCol = ui::palette.statusOk;
                        }
                    }
                }
                ImGui::PushID(oi);
                FmRowRect orr = fmRowPill(opSel);
                fmTreeIcon(o.type == "bore2d" ? "cam_drill" : ("cam_" + o.type).c_str(), "o", kTreeIconDp,
                           o.suppressed ? 0.45f : 1.0f);
                ImGui::SameLine(0, kIconGap);
                if (leafSelectable(ol)) {
                    g.selKind = 5; g.selSetup = si; g.selOp = oi; resetOpBuffers();
                }
                if (badge) {
                    // Selectable leaves the line's text baseline at 0 — without this the badge
                    // rides the top of the pill while the label is centered.
                    ImGui::SameLine(0, ui::metrics::camBtnGap());
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextColored(ImVec4(badgeCol[0], badgeCol[1], badgeCol[2], badgeCol[3]), "%s", badge);
                }
                ui::pushContextMenuStyle();
                if (ImGui::BeginPopupContextItem("##cam_op_ctx")) {
                    const bool canMutate = !camBusy();
                    if (ImGui::MenuItem(o.suppressed ? "Unsuppress" : "Suppress",
                                        nullptr, false, canMutate))
                        pendingOps.push_back(nlohmann::json{
                            {"op", "update_operation"}, {"op_id", o.id},
                            {"operation", {{"suppressed", !o.suppressed}}}});
                    if (!canMutate && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                        ImGui::SetTooltip("Wait for the current CAM operation to finish.");
                    if (ImGui::MenuItem("Delete", nullptr, false, canMutate))
                        pendingOps.push_back(nlohmann::json{
                            {"op", "remove_operation"}, {"op_id", o.id}});
                    if (!canMutate && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                        ImGui::SetTooltip("Wait for the current CAM operation to finish.");
                    ImGui::EndPopup();
                }
                ui::popContextMenuStyle();
                fmRowPillEnd(orr, opSel);
                ImGui::PopID();
            }
            if (s.ops.empty()) emptyNote("(no operations — add from the ribbon)");
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (setups.empty()) emptyNote("(no machining setup — Add Setup on the ribbon)");

    // ---- Tools (job tool library) ----
    fmSectionDivider("Tools");
    const auto& tools = g.mirror.tools();
    for (int ti = 0; ti < (int)tools.size(); ++ti) {
        const auto& t = tools[ti];
        char lbl[128];
        std::snprintf(lbl, sizeof(lbl), "T%d  %s  \xC3\x98%.2f mm",
                      t.number, (t.name.empty() ? t.type.c_str() : t.name.c_str()), t.diameter);
        char id[24];
        std::snprintf(id, sizeof(id), "cam_tool_%d", ti);
        if (leafRow(id, "curve_helix", "T", lbl, g.selKind == 6 && g.selTool == ti)) {
            g.selKind = 6; g.selTool = ti;
        }
    }
    if (tools.empty()) emptyNote("(no tools — Add Tool on the ribbon)");

    // ---- Models (the part docs the toolpaths are computed from) ----
    fmSectionDivider("Models");
    if (!g.sourceModel.empty()) {
        if (leafRow("cam_model", "part", "M", g.sourceModel, g.selKind == 7)) g.selKind = 7;
    } else {
        emptyNote("(none — Extract Part pulls the active part)");
    }

    if (jobOpen) ImGui::TreePop();   // balance the ##cam_job TreeNodeEx (the footer sits outside)
    drawSelectedOperationInspector(st);
    drawToolEditor(st);
    drawStockEditor(st);
    drawMachineInspector(st);
    drawSimulationOptions();

    // ---- footer: one full-width call to action, then the status line ----
    if (!g.docId.empty() && !g.mirror.setups().empty()) {
        ImGui::Dummy(ImVec2(0.0f, ui::metrics::camSectionGap()));
        const CommandAvailability generate = commandAvailability("cam_generate", commandContext(st));
        if (!generate.enabled) ImGui::BeginDisabled();
        if (ImGui::Button("Generate G-code", ImVec2(-FLT_MIN, ui::metrics::camBtnH()))) {
            const CommandAvailability current = commandAvailability("cam_generate", commandContext(st));
            if (current.enabled && current.visible) doPipeline(st);
            else g.status = current.reason ? current.reason : "Command unavailable.";
        }
        if (!generate.enabled) ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", generate.enabled
                ? "Run the whole pipeline: generate toolpaths, simulate, then post"
                : (generate.reason ? generate.reason : "Command unavailable."));
    }
    camRowCaption(ImGui::GetCursorPosX(), g.status, camBusy());

    if (!pendingOps.empty()) applyOps(st, pendingOps);   // after the walk — mirror reload safe
}

}  // namespace ui
