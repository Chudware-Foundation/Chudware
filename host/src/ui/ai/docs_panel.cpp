// See docs_panel.h. Project-scoped conversation artifacts, agent-touched tabs and the next
// message's attachments (st.pendingAttachments — the composer paperclip's list) on the left,
// with extension-keyed preview/edit of the selected document on the right. Text previews track
// the file on disk: a clean buffer reloads when the agent rewrites it, a dirty one is never
// saved over a newer file without an explicit Overwrite.
#include "docs_panel.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"   // ImRect

#include <nlohmann/json.hpp>

#include "core/app_state.h"
#include "ui/ai/active_work.h" // saved/unsaved agent-tab project ownership
#include "ui/copilot/copilot_internal.h" // convProjectDir / convProjectKey
#include "ui/copilot/image_lightbox.h"   // asyncImageTexture (shared decode worker + cache)
#include "ui/file_dialog.h"   // ui::openFileDialog (native open dialog)
#include "ui_theme.h"         // ui::palette / uiScale / adaptivePanel / glassPanel / glassRowBackground
#include "ui/metrics.h"       // cpMenu* rhythm tokens (gutter / row pad / corner)
#include "ui/ai/ai_prefs.h"   // ui::chatShowRenders (chat display prefs)
#include "ui/widgets/kit.h"   // ui::kit::emptyState / elide — the shared painters
#include "../settings_model.h"

namespace ui {
namespace {

// glassPanel / glassRowBackground take a LOGICAL dp radius (they multiply by uiScale
// themselves), so hand them the shared cpMenu corner converted back to dp — one source of
// truth for the corner without double-scaling it.
inline float rowRoundDp() { return ui::metrics::cpMenuRowRound() / ui::uiScale; }

constexpr size_t kMaxEditBytes = 1024 * 1024;   // above this a text file is read-only preview
constexpr size_t kCsvMaxRows   = 1000;
constexpr size_t kCsvMaxCols   = 64;

// Native-dialog filter (Win32 NUL-pair form; file_dialog.cpp maps it to kdialog/zenity).
const char kDocsFilter[] =
    "Documents\0*.txt;*.md;*.csv;*.tsv;*.png;*.jpg;*.jpeg;*.pdf;*.pptx;*.xlsx;*.xlsm;*.doc;"
    "*.docx;*.py;*.json;*.yaml;*.yml;*.log\0"
    "All files (*.*)\0*.*\0";

enum class DocKind { Text, Csv, Image, Office, Other };

struct DocEntry {
    std::string name;      // display label (basename, or a doc tab's displayTitle())
    std::string path;      // file on disk; empty for an agent part not written out yet
    std::string key;       // selection identity (path, or the unsaved-doc sentinel)
    std::string kind;      // artifact kind ("file"/"image"/"part") or "attached"
    std::string tool;      // producing tool/stage for artifacts (tooltip only)
    bool        attached = false;
    // True for anything the agent produced or touched (activity artifacts + agent doc tabs);
    // false only for the user's own attachments. Drives the two list sections.
    bool        agentTouched = false;
};

// Selection key for an agent part that has no file yet — never a real path, so the preview
// pane can tell it apart from a missing file instead of crying "no longer exists on disk".
const std::string kUnsavedKeyPrefix = "\x1f" "unsaved\x1f";

// How long a cached filesystem-existence answer stays good, in seconds. Out-of-band deletion
// is rare, so one stat per path per second is plenty to keep the "not found on disk" warning
// honest without stat-ing every visible row every frame.
constexpr double kExistsTtl = 1.0;
// Guard against unbounded growth as conversations churn through artifact paths; the whole map
// is dropped when it gets silly, and the next frame simply re-stats what it draws.
constexpr size_t kMaxExistsCache = 512;

struct DocsState {
    std::string selected;

    // Text edit buffer (loaded lazily when `selected` changes).
    std::string textPath;
    std::string buf;
    bool        dirty = false, editMode = false, truncated = false;
    std::string loadErr;
    // The file's last_write_time as of the last load/save. Agents rewrite files this pane is
    // showing; a changed stamp reloads a clean buffer and flags a dirty one (diskChanged) so
    // Save can never silently overwrite the newer file.
    std::filesystem::file_time_type textMtime{};
    bool        haveMtime = false;
    bool        diskChanged = false;
    double      mtimeCheckedAt = 0.0;
    ImGuiID     editorId = 0;       // the multiline editor, to drop its stale focus on reload
    // Selection requested while the buffer had unsaved edits: held until the inline
    // Save / Discard / Keep editing prompt resolves it.
    std::string pendingSelect, pendingSelectKind;

    // office_extract request/response for the selected office/pdf path.
    std::string    officePath;
    bool           officePending = false;
    bool           officeAvail = true;   // false once the RPC reports the method is absent
    std::string    officeErr;
    nlohmann::json officeResult;

    // Low-frequency existence cache keyed by row path, mirroring the preview pane's approach:
    // the list stats a path at most once per kExistsTtl, so steady-state drawing costs no
    // syscall per visible row per frame while an out-of-band deletion still surfaces in ~1s.
    struct ExistsSlot {
        double checkedAt = 0.0;
        bool   exists    = false;
    };
    std::unordered_map<std::string, ExistsSlot> existsCache;

    // Artifact kind of the entry `selected` addresses, refreshed by the list each frame. Lets
    // the preview honour an artifact the agent tagged "image" whatever its extension is.
    std::string selectedKind;

    char pathBuf[512] = {};

    // collectArtifacts result for the project and transcripts behind `artifactsFor`.
    std::vector<DocEntry>           artifacts;
    std::unordered_set<std::string> artifactsSeen;
    uint64_t                        artifactsFor = 0;
    bool                            artifactsBuilt = false;
};

DocsState& DS() {
    static DocsState s;
    return s;
}

// ---------------------------------------------------------------- helpers

std::string baseName(const std::string& p) {
    const size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}

std::string lowerExt(const std::string& p) {
    const size_t dot = p.find_last_of('.');
    const size_t slash = p.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return "";
    std::string e = p.substr(dot);
    for (char& c : e) c = (char)std::tolower((unsigned char)c);
    return e;
}

bool extIn(const std::string& ext, const char* const* list, size_t n) {
    for (size_t i = 0; i < n; ++i) if (ext == list[i]) return true;
    return false;
}

DocKind kindForExt(const std::string& ext) {
    static const char* const kImage[]  = {".png", ".jpg", ".jpeg", ".bmp"};
    static const char* const kOffice[] = {".pptx", ".xlsx", ".xlsm", ".pdf", ".doc", ".docx",
                                          ".ppt", ".xls"};
    static const char* const kCsv[]    = {".csv", ".tsv"};
    static const char* const kText[]   = {".txt", ".md", ".markdown", ".log", ".json",
                                          ".yaml", ".yml", ".toml", ".xml", ".ini", ".cfg",
                                          ".py", ".c", ".cc", ".cpp", ".cxx", ".h", ".hh",
                                          ".hpp", ".js", ".ts", ".css", ".html", ".svg",
                                          ".sh", ".step", ".stp"};
    if (extIn(ext, kImage,  std::size(kImage)))  return DocKind::Image;
    if (extIn(ext, kOffice, std::size(kOffice))) return DocKind::Office;
    if (extIn(ext, kCsv,    std::size(kCsv)))    return DocKind::Csv;
    if (extIn(ext, kText,   std::size(kText)))   return DocKind::Text;
    return DocKind::Other;
}

std::string fmtSize(unsigned long long n) {
    char b[48];
    if (n < 1024ull)                        std::snprintf(b, sizeof(b), "%llu B", n);
    else if (n < 1024ull * 1024ull)         std::snprintf(b, sizeof(b), "%.1f KB", n / 1024.0);
    else                                    std::snprintf(b, sizeof(b), "%.1f MB", n / (1024.0 * 1024.0));
    return b;
}

// Same headless guard as feature_tree.cpp's fileDialogsDisabled().
bool dialogsDisabled() {
    static const bool disabled = std::getenv("CHUDWARE_NO_FILE_DIALOGS") != nullptr;
    return disabled;
}

// Domain wrapper over the shared painter: only the vertical push is this pane's own, so the
// state lands inside the list/preview body rather than at its top edge.
void emptyState(const char* msg, const char* sub) {
    ui::kit::pushDensity(ui::kit::Density::Cozy);
    ImGui::Dummy(ImVec2(0, ImGui::GetContentRegionAvail().y * 0.28f));
    ui::kit::emptyState(nullptr, msg, sub);
    ui::kit::popDensity();
}

// Clip a label to fit `maxW`. Forwards to ui::kit::elide, which cuts on a UTF-8 boundary —
// the local byte-wise pop_back could split a multi-byte codepoint into mojibake.
std::string ellipsize(const std::string& s, float maxW) {
    return ui::kit::elide(s.c_str(), maxW);
}

// A render, either because the agent tagged the artifact "image" or because the path says so.
bool isImageEntry(const DocEntry& e) {
    if (e.kind == "image") return true;
    return kindForExt(lowerExt(e.path)) == DocKind::Image;
}

// `seen` holds raw paths for file identity plus this prefixed form for display identity, so a
// doc tab whose file already arrived as an activity artifact is not listed twice.
std::string nameKey(const std::string& n) { return "\x1f" "name\x1f" + n; }

// Cached std::filesystem::exists for a list row. Same answer as a direct stat within kExistsTtl.
bool pathExists(DocsState& D, const std::string& path) {
    const double now = ImGui::GetTime();
    auto it = D.existsCache.find(path);
    if (it != D.existsCache.end() && now - it->second.checkedAt < kExistsTtl) return it->second.exists;
    if (it == D.existsCache.end()) {
        if (D.existsCache.size() >= kMaxExistsCache) D.existsCache.clear();
        it = D.existsCache.emplace(path, DocsState::ExistsSlot{}).first;
    }
    std::error_code ec;
    it->second.exists    = std::filesystem::exists(path, ec);
    it->second.checkedAt = now;
    return it->second.exists;
}

// ---------------------------------------------------------------- artifact collection

// Activity artifact blobs are attached to a conversation, not to an arbitrary selected tab.
// Include both the live chat and parked conversations belonging to this project.
void collectArtifacts(const AppState& st, const std::string& projectDir,
                      std::vector<DocEntry>& out,
                      std::unordered_set<std::string>& seen) {
    const std::string projectKey = convProjectKey(projectDir);
    if (projectKey.empty()) return;
    for (int i = 0; i < (int)st.conversations.size(); ++i) {
        const Conversation& conv = st.conversations[(size_t)i];
        if (convProjectKey(conv.projectDir) != projectKey) continue;
        const auto& msgs = i == st.activeConv ? st.chat : conv.msgs;
        for (const auto& m : msgs) {
            if (m.fromUser) continue;
            for (const auto& a : m.activity) {
                const size_t sep = a.detail.find("\x1e" "ART\x1e");
                if (sep == std::string::npos) continue;
                std::string blob = a.detail.substr(sep);
                const size_t nl = blob.find('\n');
                if (nl != std::string::npos) blob = blob.substr(nl + 1);
                std::istringstream iss(blob);
                std::string line;
                while (std::getline(iss, line)) {
                    DocEntry e;
                    if (!artifactLine(line, &e.kind, &e.path)) continue;
                    e.tool = a.title.empty() ? a.stage : a.title;
                    if (e.path.empty() ||
                        !agentDocInProject(e.path, conv.projectDir, projectDir) ||
                        !seen.insert(e.path).second) continue;
                    e.name = baseName(e.path);
                    e.key  = e.path;
                    e.agentTouched = true;
                    seen.insert(nameKey(e.name));
                    out.push_back(std::move(e));
                }
            }
        }
    }
}

// collectArtifacts reads every activity row of every conversation in the project. Its result is
// kept until one of those transcripts changes (chatContentSignature), a conversation is added,
// removed or moved to another project, or another project is shown.
void cachedArtifacts(const AppState& st, DocsState& D, const std::string& projectDir,
                     std::vector<DocEntry>& out, std::unordered_set<std::string>& seen) {
    uint64_t signature = std::hash<std::string>{}(projectDir);
    for (int i = 0; i < (int)st.conversations.size(); ++i) {
        const Conversation& conv = st.conversations[(size_t)i];
        signature ^= std::hash<std::string>{}(conv.id) + std::hash<std::string>{}(conv.projectDir);
        signature = ui::chatContentSignature(i == st.activeConv ? st.chat : conv.msgs, signature);
    }
    if (!D.artifactsBuilt || D.artifactsFor != signature) {
        D.artifactsBuilt = true;
        D.artifactsFor = signature;
        D.artifacts.clear();
        D.artifactsSeen.clear();
        collectArtifacts(st, projectDir, D.artifacts, D.artifactsSeen);
    }
    out = D.artifacts;
    seen = D.artifactsSeen;
}

// The agent's DOCUMENTS, not just its files: a part it opened or edited belongs in this list
// even when no file was ever written for it. "Agent-touched" is the shared contract —
// aiHandoff, or a non-zero lastAgentEditAt.
void collectAgentDocs(const AppState& st, const std::string& projectDir,
                      std::vector<DocEntry>& out,
                      std::unordered_set<std::string>& seen) {
    for (const auto& t : st.docTabs) {
        if (!agentDocInProject(t.path, t.projectDir, projectDir)) continue;
        if (!t.aiHandoff && t.lastAgentEditAt == std::chrono::steady_clock::time_point{})
            continue;
        DocEntry e;
        e.name = t.displayTitle();   // never the raw doc id
        if (e.name.empty()) continue;
        e.path = t.path;
        e.kind = "part";
        e.agentTouched = true;
        if (!e.path.empty() && !seen.insert(e.path).second) continue;
        if (!seen.insert(nameKey(e.name)).second) continue;
        e.key = e.path.empty() ? kUnsavedKeyPrefix + e.name : e.path;
        out.push_back(std::move(e));
    }
}

// Switch the previewed entry, but never over unsaved edits: the request is parked for the
// inline Save / Discard / Keep editing prompt at the top of the preview pane.
void requestSelect(DocsState& D, const std::string& key, const std::string& kind) {
    if (key == D.selected) return;
    if (D.dirty && !D.textPath.empty()) {
        D.pendingSelect = key;
        D.pendingSelectKind = kind;
        return;
    }
    D.selected = key;
    D.selectedKind = kind;
}

// "Attach to next message": the composer's own attachment list (the paperclip chips), so the
// file really travels with the next prompt. A relative path resolves against the project.
void attachPath(AppState& st, DocsState& D, const std::string& raw,
                const std::string& projectDir) {
    if (raw.empty()) return;
    std::filesystem::path fp = lexicalPath(raw);
    if (!fp.is_absolute() && !projectDir.empty())
        fp = (lexicalPath(projectDir) / fp).lexically_normal();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(fp, ec)) {
        st.toast(ToastLevel::Warn, "No file at " + raw);
        return;
    }
    const std::string p = fp.string();
    if (std::find(st.pendingAttachments.begin(), st.pendingAttachments.end(), p) ==
        st.pendingAttachments.end()) {
        st.pendingAttachments.push_back(p);
        savePromptDraft(st, /*force=*/true);
    }
    st.toast(ToastLevel::Info, "Attached " + baseName(p) + " to your next message");
    requestSelect(D, p, "attached");
}

// ---------------------------------------------------------------- text load / save

bool diskMtime(const std::string& path, std::filesystem::file_time_type& out) {
    std::error_code ec;
    out = std::filesystem::last_write_time(path, ec);
    return !ec;
}

// (Re)read `path` into the buffer. The stamp is taken BEFORE the read, so a write landing
// mid-read shows up as a newer stamp on the next poll instead of being missed.
void loadTextFile(DocsState& D, const std::string& path) {
    D.textPath    = path;
    D.dirty       = false;
    D.diskChanged = false;
    D.truncated   = false;
    D.loadErr.clear();
    D.buf.clear();
    D.haveMtime      = diskMtime(path, D.textMtime);
    D.mtimeCheckedAt = ImGui::GetTime();
    std::ifstream in(path, std::ios::binary);
    if (!in) { D.loadErr = "could not open the file"; return; }
    D.buf.resize(kMaxEditBytes + 1);
    in.read(D.buf.data(), (std::streamsize)(kMaxEditBytes + 1));
    D.buf.resize((size_t)in.gcount());
    if (D.buf.size() > kMaxEditBytes) {
        D.buf.resize(kMaxEditBytes);
        D.truncated = true;
        D.editMode  = false;
    }
    // Headroom so the multiline editor can grow the text beyond the loaded size.
    D.buf.reserve(D.buf.size() + 8192);
}

void ensureTextLoaded(DocsState& D, const std::string& path) {
    if (D.textPath == path) return;
    D.editMode = false;
    loadTextFile(D, path);
}

// Re-read the current file in place, keeping edit mode. The editor's live ImGui state holds
// the old text while focused, so drop its focus (only its own) to show the new contents.
void reloadText(DocsState& D) {
    if (D.editorId != 0 && ImGui::GetActiveID() == D.editorId) ImGui::ClearActiveID();
    loadTextFile(D, D.textPath);
}

// About once a second: a newer stamp on disk reloads a clean buffer; a dirty one is flagged
// so the toolbar offers Reload / Overwrite instead of a silent clobber.
void pollDisk(DocsState& D) {
    const double now = ImGui::GetTime();
    if (D.textPath.empty() || now - D.mtimeCheckedAt < kExistsTtl) return;
    D.mtimeCheckedAt = now;
    std::filesystem::file_time_type mt;
    if (!diskMtime(D.textPath, mt) || (D.haveMtime && mt == D.textMtime)) return;
    if (!D.dirty) reloadText(D);
    else D.diskChanged = true;
}

// Returns true when written. Without `overwrite`, a file changed on disk since it was loaded
// is never written over: the conflict is flagged for the inline Reload / Overwrite choice.
bool saveText(AppState& st, DocsState& D, bool overwrite) {
    std::filesystem::file_time_type mt;
    if (!overwrite && D.haveMtime && diskMtime(D.textPath, mt) && mt != D.textMtime) {
        D.diskChanged = true;
        return false;
    }
    const size_t len = std::strlen(D.buf.c_str());
    try {
        const std::string tmp = D.textPath + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) throw 1;
            out.write(D.buf.data(), (std::streamsize)len);
            if (!out) throw 1;
        }
        std::filesystem::rename(tmp, D.textPath);
        D.buf.resize(len);
        D.buf.reserve(len + 8192);
        D.dirty = false;
        D.diskChanged = false;
        D.haveMtime = diskMtime(D.textPath, D.textMtime);
        D.mtimeCheckedAt = ImGui::GetTime();
        st.toast(ToastLevel::Success, "Saved " + baseName(D.textPath));
        return true;
    } catch (...) {
        st.toast(ToastLevel::Error, "Save failed: " + D.textPath);
        return false;
    }
}

// ---------------------------------------------------------------- CSV

using CsvRows = std::vector<std::vector<std::string>>;

// Minimal RFC-4180-ish split (quoted fields, embedded commas/quotes/newlines honored).
CsvRows parseCsv(const char* text, char delim) {
    CsvRows rows;
    std::vector<std::string> row;
    std::string cell;
    bool inQ = false;
    const size_t n = std::strlen(text);
    for (size_t i = 0; i <= n; ++i) {
        const char c = i < n ? text[i] : '\n';
        if (inQ) {
            if (c == '"') {
                if (i + 1 < n && text[i + 1] == '"') { cell += '"'; ++i; }
                else inQ = false;
            } else if (i < n) {
                cell += c;
            }
            continue;
        }
        if (c == '"') inQ = true;
        else if (c == delim) { row.push_back(cell); cell.clear(); }
        else if (c == '\n' || c == '\r') {
            if (c == '\r' && i + 1 < n && text[i + 1] == '\n') ++i;
            row.push_back(cell);
            cell.clear();
            if (row.size() > 1 || !row.front().empty()) rows.push_back(row);
            row.clear();
            if (rows.size() >= kCsvMaxRows) break;
        } else {
            cell += c;
        }
    }
    for (auto& r : rows) if (r.size() > kCsvMaxCols) r.resize(kCsvMaxCols);
    return rows;
}

void drawRowsTable(const char* id, const CsvRows& rows, float maxH) {
    if (rows.empty() || rows.front().empty()) return;
    const int ncols = (int)rows.front().size();
    if (ImGui::BeginTable(id, ncols,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY,
                          ImVec2(0, maxH))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        for (int c = 0; c < ncols; ++c)
            ImGui::TableSetupColumn(rows.front()[c].empty() ? " " : rows.front()[c].c_str());
        ImGui::TableHeadersRow();
        for (size_t r = 1; r < rows.size(); ++r) {
            ImGui::TableNextRow();
            for (int c = 0; c < ncols; ++c) {
                ImGui::TableSetColumnIndex(c);
                ImGui::TextUnformatted(c < (int)rows[r].size() ? rows[r][c].c_str() : "");
            }
        }
        ImGui::EndTable();
    }
}

// ---------------------------------------------------------------- office_extract

// True when the RPC is permanently absent (unknown method / older worker) — mirrors
// isAbsent in plm_overview.cpp.
bool officeAbsent(const core::RpcResult& r) {
    if (!r.ok) {
        const std::string& e = r.err;
        return e.find("unknown") != std::string::npos ||
               e.find("not found") != std::string::npos ||
               e.find("not_found") != std::string::npos ||
               e.find("method") != std::string::npos;
    }
    if (!r.result.is_object()) return false;
    if (r.result.contains("code")) {
        const std::string c = r.result.value("code", std::string());
        if (c.find("unknown") != std::string::npos || c == "method_not_found" ||
            c == "not_implemented")
            return true;
    }
    if (!r.result.value("ok", true)) {
        const std::string reason = r.result.value("reason", std::string());
        if (reason == "unknown_method" || reason == "method_not_found" ||
            reason == "not_implemented")
            return true;
    }
    return false;
}

void requestOfficeExtract(AppState& st, DocsState& D, const std::string& path) {
    D.officePath    = path;
    D.officePending = true;
    D.officeErr.clear();
    D.officeResult  = nullptr;
    st.rpc.call("office_extract", {{"path", path}}, [path](const core::RpcResult& r) {
        DocsState& D2 = DS();
        D2.officePending = false;
        if (D2.officePath != path) return;  // user switched selection mid-flight
        if (officeAbsent(r)) { D2.officeAvail = false; return; }
        if (!r.ok) {
            D2.officeErr = r.err.empty() ? "the service did not respond" : r.err;
            return;
        }
        if (r.result.is_object() && !r.result.value("ok", true)) {
            D2.officeErr = r.result.value("reason", std::string());
            if (D2.officeErr.empty()) D2.officeErr = "extraction failed";
            return;
        }
        D2.officeResult = r.result.is_object() ? r.result : nlohmann::json::object();
    });
}

void drawOfficeResult(AppState& st, const nlohmann::json& res,
                      const AdaptiveSurface& surf, float S) {
    const std::string kind = res.value("kind", std::string());
    if (!kind.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
        ImGui::Text("%s (office_extract)", kind.c_str());
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }
    const float availH = ImGui::GetContentRegionAvail().y;
    bool any = false;
    const std::string text = res.value("text", std::string());
    if (!text.empty()) {
        any = true;
        drawCodeBox("##docs_office_txt", text, st.fonts.mono, availH * 0.55f);
        ImGui::Spacing();
    }
    if (res.contains("sheets") && res["sheets"].is_array()) {
        int si = 0;
        for (const auto& sh : res["sheets"]) {
            ImGui::PushID(si);
            std::string name = sh.is_object() ? sh.value("name", std::string()) : std::string();
            if (name.empty()) name = "Sheet " + std::to_string(si + 1);
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textPrimary);
            ImGui::TextUnformatted(name.c_str());
            ImGui::PopStyleColor();
            if (sh.is_object() && sh.contains("rows") && sh["rows"].is_array()) {
                CsvRows rows;
                for (const auto& r : sh["rows"]) {
                    if (!r.is_array()) continue;
                    std::vector<std::string> row;
                    for (const auto& c : r)
                        row.push_back(ui::form::inlineText(c));
                    if (!row.empty()) rows.push_back(std::move(row));
                    if (rows.size() >= kCsvMaxRows) break;
                }
                drawRowsTable("##docs_sheet", rows, 260.0f * S);
            } else if (sh.is_object() && sh.value("text", std::string()).size() > 0) {
                drawCodeBox("##docs_sheet_txt", sh["text"].get<std::string>(),
                            st.fonts.mono, 240.0f * S);
            } else if (sh.is_string() && !sh.get<std::string>().empty()) {
                drawCodeBox("##docs_sheet_txt", sh.get<std::string>(), st.fonts.mono,
                            240.0f * S);
            }
            ImGui::Spacing();
            ImGui::PopID();
            ++si;
        }
        any = true;
    }
    if (!any) {
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
        ImGui::TextWrapped("The extractor returned no text for this file.");
        ImGui::PopStyleColor();
    }
}

// ---------------------------------------------------------------- preview pane

void drawPreviewHeader(const std::string& path, const char* kindLabel,
                       const AdaptiveSurface& surf, float S) {
    ImGui::PushStyleColor(ImGuiCol_Text, surf.textPrimary);
    ImGui::TextUnformatted(baseName(path).c_str());
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", path.c_str());
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    ImGui::SameLine(0, 8.0f * S);
    ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
    ImGui::Text("%s%s%s", kindLabel, ec ? "" : "  -  ", ec ? "" : fmtSize(sz).c_str());
    ImGui::PopStyleColor();
    ImGui::Spacing();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 a(ImGui::GetWindowPos().x + 6.0f * S, ImGui::GetCursorScreenPos().y);
    const ImVec2 b(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x - 6.0f * S, a.y);
    dl->AddLine(a, b, Palette::toU32(palette.glassBorder), 1.0f);
    ImGui::Spacing();
}

void drawTextPreview(AppState& st, DocsState& D, const std::string& path, bool isCsv,
                     const AdaptiveSurface& surf, float S) {
    ensureTextLoaded(D, path);
    pollDisk(D);
    if (!D.loadErr.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text,
            ImVec4(palette.statusErr[0], palette.statusErr[1], palette.statusErr[2], 1.0f));
        ImGui::TextWrapped("%s: %s", D.loadErr.c_str(), path.c_str());
        ImGui::PopStyleColor();
        return;
    }
    // Toolbar: Edit/Preview toggle + Save/Revert (read-only when the file is too large).
    if (D.truncated) {
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
        ImGui::TextWrapped("Large file - read-only preview of the first %.0f KB.",
                           kMaxEditBytes / 1024.0);
        ImGui::PopStyleColor();
    } else {
        if (ImGui::SmallButton(D.editMode ? "Preview" : "Edit")) {
            if (D.editMode) {
                // Leaving edit mode: drop stale bytes past the edited length.
                D.buf.resize(std::strlen(D.buf.c_str()));
                D.buf.reserve(D.buf.size() + 8192);
            }
            D.editMode = !D.editMode;
        }
        if (D.editMode) {
            ImGui::SameLine();
            ImGui::BeginDisabled(!D.dirty);
            if (ImGui::SmallButton("Save")) saveText(st, D, /*overwrite=*/false);
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::SmallButton("Revert")) reloadText(D);
        }
    }
    if (D.diskChanged) {
        // The file changed on disk (typically the agent rewrote it) under unsaved edits.
        ui::kit::inlineStatus("Changed on disk since you started editing.", ui::kit::Tone::Warn);
        if (ui::kit::secondaryButton("Reload (discard my edits)")) reloadText(D);
        ImGui::SameLine();
        if (ui::kit::dangerButton("Overwrite with my edits")) saveText(st, D, /*overwrite=*/true);
    }
    D.editorId = 0;
    ImGui::Spacing();
    const float bodyH = ImGui::GetContentRegionAvail().y;
    if (D.editMode && !D.truncated) {
        if (st.fonts.mono) ImGui::PushFont(st.fonts.mono);
        if (ImGui::InputTextMultiline("##docs_edit", D.buf.data(), D.buf.capacity(),
                                      ImVec2(-1.0f, bodyH)))
            D.dirty = true;
        D.editorId = ImGui::GetItemID();
        if (st.fonts.mono) ImGui::PopFont();
    } else if (isCsv) {
        const char delim = lowerExt(path) == ".tsv" ? '\t' : ',';
        CsvRows rows = parseCsv(D.buf.c_str(), delim);
        if (rows.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
            ImGui::TextWrapped("(empty file)");
            ImGui::PopStyleColor();
        } else {
            drawRowsTable("##docs_csv", rows, bodyH);
        }
    } else {
        drawCodeBox("##docs_code", D.buf, st.fonts.mono, bodyH);
    }
}

void drawImagePreview(AppState& st, DocsState& D, const std::string& path,
                      const AdaptiveSurface& surf, float S) {
    // Decoded off the frame, at native size.
    Tex t;
    bool loading = false;
    t.id = (unsigned int)(intptr_t)ui::copilot::asyncImageTexture(path, 1 << 30, &t.w, &t.h,
                                                                  &loading);
    if (!t.id || t.w <= 0 || t.h <= 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
        ImGui::TextUnformatted(loading ? "loading image\xe2\x80\xa6" : "could not load image");
        ImGui::PopStyleColor();
        if (loading) return;
        // Never a blank pane: show whatever text presentation the file itself supports.
        const DocKind fk = kindForExt(lowerExt(path));
        if (fk == DocKind::Text || fk == DocKind::Csv) {
            drawTextPreview(st, D, path, fk == DocKind::Csv, surf, S);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text,
                ImVec4(palette.statusWarn[0], palette.statusWarn[1], palette.statusWarn[2], 1.0f));
            ImGui::TextWrapped("Nothing decodable at this path yet - a render still being "
                               "written, or not an image file:\n%s", path.c_str());
            ImGui::PopStyleColor();
        }
        return;
    }
    const float capH = ImGui::GetTextLineHeightWithSpacing() + 6.0f * S;
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    // Fit the pane on both axes, aspect ratio preserved (never upscale past 1:1).
    const float sc = std::min(1.0f, std::min(avail.x / (float)t.w,
                                             std::max(1.0f, avail.y - capH) / (float)t.h));
    const float tw = (float)t.w * sc, th = (float)t.h * sc;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (avail.x - tw) * 0.5f));
    ImGui::Image((ImTextureID)(intptr_t)t.id, ImVec2(tw, th));
    ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
    ImGui::Text("%d x %d px", t.w, t.h);
    ImGui::PopStyleColor();
}

void drawOfficePreview(AppState& st, DocsState& D, const std::string& path,
                       const AdaptiveSurface& surf, float S) {
    if (!D.officeAvail) {
        ImGui::PushStyleColor(ImGuiCol_Text,
            ImVec4(palette.statusWarn[0], palette.statusWarn[1], palette.statusWarn[2], 1.0f));
        ImGui::TextWrapped(
            "Office/PDF text extraction is not available in this worker (office_extract "
            "missing) - preview only here. The file stays listed so the agent can open it "
            "directly.");
        ImGui::PopStyleColor();
        if (ImGui::SmallButton("Retry")) {
            D.officeAvail = true;
            D.officeErr.clear();
            D.officePath.clear();
        }
        return;
    }
    if (D.officePath != path && !D.officePending)
        requestOfficeExtract(st, D, path);
    if (D.officePending || D.officePath != path) {
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
        ImGui::TextWrapped("Extracting text (office_extract)...");
        ImGui::PopStyleColor();
        return;
    }
    if (!D.officeErr.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text,
            ImVec4(palette.statusErr[0], palette.statusErr[1], palette.statusErr[2], 1.0f));
        ImGui::TextWrapped("Extraction failed: %s", D.officeErr.c_str());
        ImGui::PopStyleColor();
        if (ImGui::SmallButton("Retry")) D.officePath.clear();
        return;
    }
    drawOfficeResult(st, D.officeResult, surf, S);
}

// The open Part/Assembly tab an entry names: an unsaved agent part by its tab title, a saved
// one by path. -1 when the entry is a plain file (or its doc is not open).
int modelTabFor(const AppState& st, const std::string& key, const std::string& projectDir) {
    const bool unsaved = key.rfind(kUnsavedKeyPrefix, 0) == 0;
    const std::string name = unsaved ? key.substr(kUnsavedKeyPrefix.size()) : std::string();
    const std::string fileKey = unsaved ? std::string() : comparablePath(lexicalPath(key));
    for (int i = 0; i < (int)st.docTabs.size(); ++i) {
        const AppState::DocTab& t = st.docTabs[(size_t)i];
        if (t.kind != AppState::DocTab::TabKind::Part &&
            t.kind != AppState::DocTab::TabKind::Assembly) continue;
        if (!agentDocInProject(t.path, t.projectDir, projectDir)) continue;
        if (unsaved ? (t.path.empty() && t.displayTitle() == name)
                    : (!t.path.empty() && comparablePath(lexicalPath(t.path)) == fileKey))
            return i;
    }
    return -1;
}

// A part/assembly the agent has open: its live shaded preview (same cache as the Active Work
// cards, so it follows every agent revision) plus a way to open it.
void drawLiveDocPreview(AppState& st, int tabIdx, const AdaptiveSurface& surf) {
    const AppState::DocTab& t = st.docTabs[(size_t)tabIdx];
    const std::string title = t.displayTitle();
    ImGui::PushStyleColor(ImGuiCol_Text, surf.textPrimary);
    ImGui::TextUnformatted(title.c_str());
    ImGui::PopStyleColor();
    if (!t.path.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", t.path.c_str());
    ImGui::SameLine(0, ui::metrics::cpMenuRowGap());
    ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
    ImGui::TextUnformatted(t.kind == AppState::DocTab::TabKind::Assembly ? "assembly" : "part");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    const float w = ImGui::GetContentRegionAvail().x;
    const float room = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 3.0f;
    const float h = std::max(std::min(w * 0.62f, room), ImGui::GetFrameHeight() * 4.0f);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    drawAgentDocPreview(st, tabIdx, p0, ImVec2(p0.x + w, p0.y + h));
    ImGui::Dummy(ImVec2(w, h));
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
    ImGui::TextWrapped("%s", t.aiPulse
        ? "An agent is editing this document; the preview follows each revision."
        : t.path.empty() ? "Not saved to disk yet. The preview shows the live document."
                         : "The preview shows the live document, including unsaved edits.");
    ImGui::PopStyleColor();
    if (ui::kit::secondaryButton("Open document")) openAgentDocTab(st, tabIdx);
}

// Another entry was picked while the text buffer has unsaved edits: ask inline, above the
// editor, before anything is thrown away.
void drawPendingSelectPrompt(AppState& st, DocsState& D) {
    if (D.pendingSelect.empty()) return;
    auto commit = [&D]() {
        D.selected = D.pendingSelect;
        D.selectedKind = D.pendingSelectKind;
        D.pendingSelect.clear();
        D.pendingSelectKind.clear();
    };
    if (!D.dirty) { commit(); return; }   // saved/reverted through the toolbar meanwhile
    const std::string msg = "Unsaved edits to " + baseName(D.textPath) + ".";
    ui::kit::inlineStatus(msg.c_str(), ui::kit::Tone::Warn);
    if (ui::kit::primaryButton("Save and switch") && saveText(st, D, /*overwrite=*/false))
        commit();
    ImGui::SameLine();
    if (ui::kit::dangerButton("Discard edits")) {
        D.dirty = false;
        D.textPath.clear();   // re-read from disk if the user comes back to this file
        commit();
    }
    ImGui::SameLine();
    if (ui::kit::secondaryButton("Keep editing")) {
        D.pendingSelect.clear();
        D.pendingSelectKind.clear();
    }
    ImGui::Spacing();
}

void drawPreview(AppState& st, DocsState& D, const AdaptiveSurface& surf, float S) {
    drawPendingSelectPrompt(st, D);
    if (D.selected.empty()) {
        emptyState("Select a document",
                   "Pick a file on the left, or attach one to your next message.");
        return;
    }
    if (const int tab = modelTabFor(st, D.selected, convProjectDir(st)); tab >= 0) {
        drawLiveDocPreview(st, tab, surf);
        return;
    }
    // An agent part with no file yet: not a missing file, so say what it actually is.
    if (D.selected.rfind(kUnsavedKeyPrefix, 0) == 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textPrimary);
        ImGui::TextUnformatted(D.selected.substr(kUnsavedKeyPrefix.size()).c_str());
        ImGui::PopStyleColor();
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
        ImGui::TextWrapped("The agent is working on this part in the session - nothing has been "
                           "written to disk for it yet. Save it from its document tab to read "
                           "it here.");
        ImGui::PopStyleColor();
        return;
    }
    const std::string& path = D.selected;
    // Out-of-band deletion is rare; stat once per selection and then only about once a
    // second, so a steady preview costs no syscall per frame.
    static std::string existsCachedPath;
    static double existsCheckedAt = 0.0;
    static bool existsCached = false;
    const double now = ImGui::GetTime();
    if (existsCachedPath != path || now - existsCheckedAt >= 1.0) {
        std::error_code ec;
        existsCached = std::filesystem::exists(path, ec);
        existsCachedPath = path;
        existsCheckedAt = now;
    }
    if (!existsCached) {
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textPrimary);
        ImGui::TextUnformatted(baseName(path).c_str());
        ImGui::PopStyleColor();
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text,
            ImVec4(palette.statusWarn[0], palette.statusWarn[1], palette.statusWarn[2], 1.0f));
        ImGui::TextWrapped("This file no longer exists on disk:\n%s", path.c_str());
        ImGui::PopStyleColor();
        return;
    }
    const std::string ext = lowerExt(path);
    DocKind kind = kindForExt(ext);
    // An artifact the agent tagged "image" is a render whatever its extension looks like.
    if (D.selectedKind == "image") kind = DocKind::Image;
    const char* kindLabel =
        kind == DocKind::Text ? "text" :
        kind == DocKind::Csv  ? "csv"  :
        kind == DocKind::Image ? "image" :
        kind == DocKind::Office ? "office/pdf" : ext.c_str();
    drawPreviewHeader(path, kindLabel, surf, S);
    if (kind == DocKind::Image) {
        if (chatShowRenders()) {
            drawImagePreview(st, D, path, surf, S);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
            ImGui::TextWrapped("Render previews are off (Settings > AI > show renders in chat).");
            ImGui::PopStyleColor();
        }
        return;
    }
    switch (kind) {
        case DocKind::Text:  drawTextPreview(st, D, path, false, surf, S); break;
        case DocKind::Csv:   drawTextPreview(st, D, path, true,  surf, S); break;
        case DocKind::Image: break;   // handled above
        case DocKind::Office: {
            drawOfficePreview(st, D, path, surf, S);
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
            ImGui::TextWrapped("Office and PDF files are preview-only here.");
            ImGui::PopStyleColor();
            break;
        }
        case DocKind::Other:
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
            ImGui::TextWrapped("No inline preview for '%s' files.",
                               ext.empty() ? "(no extension)" : ext.c_str());
            ImGui::PopStyleColor();
            break;
    }
}

// ---------------------------------------------------------------- list pane

// One clickable glass row: basename + right-aligned kind tag. Returns true on click;
// `removeClicked` is set when the trailing (x) of an attached row is hit.
bool docRow(DocsState& D, const DocEntry& e, bool selected, const AdaptiveSurface& surf,
            float S, bool& removeClicked) {
    removeClicked = false;
    // Renders get a two-line-tall thumbnail chip so the list is scannable at a glance.
    const bool wantThumb = !e.path.empty() && isImageEntry(e) && chatShowRenders();
    const float lineH  = ImGui::GetTextLineHeightWithSpacing();
    const float avail  = ImGui::GetContentRegionAvail().x;
    const float rowH   = (wantThumb ? lineH * 2.0f : lineH) + ui::metrics::cpMenuRowPadY();
    const float rowW   = avail - (e.attached ? 40.0f * S : 0.0f);
    ImGui::PushID(e.key.c_str());
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##hit", ImVec2(rowW, rowH));
    const bool visible = ImGui::IsItemVisible();
    const bool clicked = ImGui::IsItemClicked();
    const bool hovered = ImGui::IsItemHovered();
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ui::glassRowBackground(dl, p0, ImVec2(p0.x + rowW, p0.y + rowH), rowRoundDp(), false,
                           selected, selected ? 0.5f : 0.30f);
    const bool missing = !e.path.empty() && !pathExists(D, e.path);
    const ImVec4 txt = missing    ? surf.textTertiary
                     : selected   ? surf.textPrimary
                                  : surf.textSecondary;
    const ImVec2 tagSz = ImGui::CalcTextSize(e.kind.c_str());
    const float padX = ui::metrics::cpMenuRowPadX();
    const float textY = p0.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f;
    float nameX = p0.x + padX;
    // Only rows on screen ask for a thumbnail; it is decoded off the frame and appears when ready.
    if (wantThumb && visible) {
        Tex t;
        t.id = (unsigned int)(intptr_t)ui::copilot::asyncImageTexture(e.path, 256, &t.w, &t.h);
        if (t.id && t.w > 0 && t.h > 0) {
            const float chipH = lineH * 2.0f - 4.0f * S;
            const float chipW = std::min(chipH * (float)t.w / (float)t.h, chipH * 2.0f);
            const ImVec2 a(nameX, p0.y + (rowH - chipH) * 0.5f);
            dl->AddImageRounded((ImTextureID)(intptr_t)t.id, a,
                                ImVec2(a.x + chipW, a.y + chipH), ImVec2(0, 0), ImVec2(1, 1),
                                IM_COL32_WHITE, ui::metrics::cpMenuRowRound() * 0.5f);
            nameX = a.x + chipW + padX;
        }
    }
    const float nameMaxW = (p0.x + rowW - tagSz.x - padX) - nameX - ui::metrics::cpMenuRowGap();
    const std::string label = ellipsize(e.name.empty() ? baseName(e.path) : e.name,
                                        std::max(24.0f, nameMaxW));
    dl->AddText(ImVec2(nameX, textY), ImGui::ColorConvertFloat4ToU32(txt), label.c_str());
    dl->AddText(ImVec2(p0.x + rowW - tagSz.x - padX, textY),
                ImGui::ColorConvertFloat4ToU32(surf.textTertiary), e.kind.c_str());
    if (hovered) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
        ImGui::TextUnformatted(e.path.empty() ? e.name.c_str() : e.path.c_str());
        if (!e.tool.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
            ImGui::Text("from: %s", e.tool.c_str());
            ImGui::PopStyleColor();
        }
        if (e.path.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
            ImGui::TextUnformatted("not written to disk yet");
            ImGui::PopStyleColor();
        } else if (missing) {
            ImGui::PushStyleColor(ImGuiCol_Text,
                ImVec4(palette.statusWarn[0], palette.statusWarn[1], palette.statusWarn[2], 1.0f));
            ImGui::TextUnformatted("not found on disk");
            ImGui::PopStyleColor();
        }
        if (e.attached) {
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
            ImGui::TextUnformatted("attached to your next message");
            ImGui::PopStyleColor();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    if (e.attached) {
        ImGui::SameLine(0, ui::metrics::cpMenuRowGap());
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
        removeClicked = ImGui::SmallButton("(x)");
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Remove from your next message");
    }
    ImGui::PopID();
    return clicked;
}

void drawDocList(AppState& st, DocsState& D, const AdaptiveSurface& surf, float S) {
    const std::string projectDir = convProjectDir(st);

    // ---- attach affordances: straight into the composer's attachments ----
    if (!dialogsDisabled()) {
        if (ImGui::Button("Attach to next message", ImVec2(-1.0f, 0.0f))) {
            const std::string p = ui::openFileDialog(kDocsFilter);
            if (!p.empty()) attachPath(st, D, p, projectDir);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("The file goes to the agent with your next chat message "
                              "(same as the paperclip).");
    }
    {
        const char* kAddLabel = "Attach";
        const float gap  = ui::metrics::cpMenuLabelGap();
        const float addW = ImGui::CalcTextSize(kAddLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f;
        ImGui::SetNextItemWidth(std::max(60.0f * S, ImGui::GetContentRegionAvail().x - addW - gap));
        const bool entered = ImGui::InputTextWithHint("##docs_path", "path/to/file",
                                                      D.pathBuf, sizeof(D.pathBuf),
                                                      ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0, gap);
        ImGui::BeginDisabled(D.pathBuf[0] == '\0');
        if (ImGui::SmallButton(kAddLabel) || (entered && D.pathBuf[0] != '\0')) {
            attachPath(st, D, D.pathBuf, projectDir);
            D.pathBuf[0] = '\0';
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Attach this file to your next message. Relative paths start at "
                              "the project folder.");
    }
    ImGui::Spacing();

    // ---- entries: everything the agent touched first, then the next message's attachments ----
    std::vector<DocEntry> entries;
    std::unordered_set<std::string> seen;
    cachedArtifacts(st, D, projectDir, entries, seen);
    collectAgentDocs(st, projectDir, entries, seen);
    // The composer's pending attachments (paperclip or this pane) ride the next message, which
    // binds to this project. One already listed as agent output is marked, not duplicated.
    for (const auto& p : st.pendingAttachments) {
        if (!seen.insert(p).second) {
            for (auto& e : entries)
                if (e.path == p) e.attached = true;
            continue;
        }
        DocEntry e;
        e.path = p;
        e.name = baseName(p);
        e.key  = p;
        e.kind = "attached";
        e.attached = true;
        entries.push_back(std::move(e));
    }
    // ONE flat vector — selection still addresses entries[i] directly; the two labelled
    // sections are only a header drawn before each run.
    const size_t attachedFrom = (size_t)(
        std::stable_partition(entries.begin(), entries.end(),
                              [](const DocEntry& e) { return e.agentTouched; }) -
        entries.begin());
    // Selection survives panel visits but cannot survive project changes or row removal:
    // otherwise the right-hand preview exposes a document from another project. A file with
    // unsaved edits stays open so the edits are never dropped silently.
    if (!D.selected.empty() && !(D.dirty && D.textPath == D.selected) &&
        std::none_of(entries.begin(), entries.end(),
                     [&](const DocEntry& e) { return e.key == D.selected; }))
        D.selected.clear();
    if (entries.empty()) {
        const std::string name = lexicalPath(projectDir).filename().string();
        const std::string title = "Nothing for " +
            (name.empty() ? std::string("this project") : name) + " yet";
        emptyState(title.c_str(),
                   "Files agents create in this project show up here. Attach a file to send "
                   "it with your next message.");
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, surf.textPrimary);
    ImGui::Text("Documents (%d)", (int)entries.size());
    ImGui::PopStyleColor();
    ImGui::Spacing();

    int removeIdx = -1;
    D.selectedKind.clear();
    for (int i = 0; i < (int)entries.size(); ++i) {
        if (i == 0 && attachedFrom > 0) {
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
            ImGui::TextUnformatted("Agent output");
            ImGui::PopStyleColor();
        }
        if (i == (int)attachedFrom && attachedFrom < entries.size()) {
            ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
            ImGui::TextUnformatted("Attached to next message");
            ImGui::PopStyleColor();
        }
        const DocEntry& e = entries[(size_t)i];
        if (D.selected == e.key) D.selectedKind = e.kind;
        bool removeClicked = false;
        if (docRow(D, e, D.selected == e.key, surf, S, removeClicked))
            requestSelect(D, e.key, e.kind);
        if (removeClicked) removeIdx = i;
    }
    if (removeIdx >= 0 && entries[(size_t)removeIdx].attached) {
        const std::string p = entries[(size_t)removeIdx].path;
        st.pendingAttachments.erase(
            std::remove(st.pendingAttachments.begin(), st.pendingAttachments.end(), p),
            st.pendingAttachments.end());
        savePromptDraft(st, /*force=*/true);
        if (D.selected == p && !D.dirty && !entries[(size_t)removeIdx].agentTouched)
            D.selected.clear();
    }
}

}  // namespace

void drawDocsPanel(AppState& st) {
    const float S = ui::uiScale;
    DocsState& D = DS();

    // One adaptive glass surface for the whole pane (same recipe as drawActiveWorkView).
    const ImVec2 paneMin = ImGui::GetWindowPos();
    const ImRect paneRect(paneMin, ImVec2(paneMin.x + ImGui::GetWindowSize().x,
                                          paneMin.y + ImGui::GetWindowSize().y));
    const AdaptiveSurface& surf =
        adaptivePanel(panelId("ai_docs_panel_glass"), paneRect, GlassGroup::Global);

    const float availW = ImGui::GetContentRegionAvail().x;
    const float leftW  = std::clamp(availW * 0.32f, 190.0f * S, 340.0f * S);

    // Both content children scroll with the app's pill-on-hairline scrollbar (NoScrollbar
    // suppresses ImGui's default bar so the pill replaces it rather than doubling it) and
    // carry the shared menu gutter so rows never touch the glass edge.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(ui::metrics::cpMenuGutter(), ui::metrics::px(8.0f)));

    // ---- LEFT: session document list ----
    ImGui::BeginChild("##docs_left", ImVec2(leftW, 0.0f),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 c0 = ImGui::GetWindowPos();
        const ImVec2 c1(c0.x + ImGui::GetWindowSize().x, c0.y + ImGui::GetWindowSize().y);
        glassPanel(dl, ImRect(c0, c1), GlassLevel::Thin, rowRoundDp(), surf);
        drawDocList(st, D, surf, S);
    }
    drawWindowPillScrollbarV(surf);
    ImGui::EndChild();

    ImGui::SameLine(0.0f, ui::metrics::cpMenuRowGap());

    // ---- RIGHT: preview / edit ----
    ImGui::BeginChild("##docs_right", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 c0 = ImGui::GetWindowPos();
        const ImVec2 c1(c0.x + ImGui::GetWindowSize().x, c0.y + ImGui::GetWindowSize().y);
        glassPanel(dl, ImRect(c0, c1), GlassLevel::Thin, rowRoundDp(), surf);
        drawPreview(st, D, surf, S);
    }
    drawWindowPillScrollbarV(surf);
    ImGui::EndChild();

    ImGui::PopStyleVar();
}

}  // namespace ui
