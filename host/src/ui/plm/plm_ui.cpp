// PLM Project Hub — shared page vocabulary (see plm_ui.h).
#include "plm_ui.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <unordered_map>

#include "core/app_state.h"
#include "graph_thumbs.h"
#include "ui/file_dialog.h"
#include "ui/icons.h"
#include "ui/metrics.h"
#include "ui/widgets/kit.h"
#include "ui_theme.h"

namespace ui {
namespace {

struct KindInfo { const char* key; const char* name; const char* icon; };
constexpr KindInfo kKinds[] = {
    {"part", "Part", "part"},
    {"assembly", "Assembly", "assembly"},
    {"drawing", "Drawing", "ws_drawing"},
    {"ecad", "Circuit board", "ecad_pcb"},
    {"cam", "Toolpaths", "ws_manufacture"},
    {"sim_study", "Simulation", "ws_simulate"},
    {"spec", "Specification", "file_doc"},
    {"requirements", "Requirements", "file_doc"},
    {"report", "Report", "file_doc"},
    {"datasheet", "Datasheet", "file_doc"},
    {"spreadsheet", "Spreadsheet", "file_data"},
    {"dataset", "Data table", "file_data"},
    {"image", "Image", "file_image"},
    {"software", "Code", "file_code"},
    {"linked_repo", "Code repository", "git"},
};

const KindInfo* findKind(const std::string& docType, const std::string& kind) {
    for (const std::string* k : {&docType, &kind})
        for (const auto& info : kKinds)
            if (*k == info.key) return &info;
    return nullptr;
}

// The content key of a file on disk, looked up once per project change instead of once per
// frame per visible row.
const std::string& thumbKeyFor(const std::string& abs) {
    static std::unordered_map<std::string, std::string> keys;
    static int gen = -1;
    if (gen != g_plmHub.generation) { keys.clear(); gen = g_plmHub.generation; }
    auto [it, fresh] = keys.try_emplace(abs);
    if (fresh) it->second = graphThumbKey("", 0.0, abs);
    return it->second;
}

}  // namespace

std::string plmItemName(const std::string& path) {
    size_t cut = path.find_last_of("/\\");
    std::string name = cut == std::string::npos ? path : path.substr(cut + 1);
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) name.resize(dot);
    return name;
}

const char* plmKindName(const std::string& docType, const std::string& kind) {
    const KindInfo* k = findKind(docType, kind);
    return k ? k->name : "Document";
}

const char* plmKindIcon(const std::string& docType, const std::string& kind) {
    const KindInfo* k = findKind(docType, kind);
    return k ? k->icon : "file_generic";
}

bool plmKindHasPicture(const std::string& kind) {
    return kind == "part" || kind == "assembly";
}

std::string plmAbsPath(AppState& st, const std::string& relPath) {
    std::string abs = st.plmProjectPath();
    if (!abs.empty() && abs.back() != '/' && abs.back() != '\\') abs += '/';
    abs += relPath;
    for (char& c : abs) if (c == '\\') c = '/';
    return abs;
}

void plmOpenItem(AppState& st, const std::string& relPath, const std::string& kind) {
    if (relPath.empty()) return;
    const std::string abs = plmAbsPath(st, relPath);
    if (kind == "deliverable" || kind == "requirements") {
        openExternalFile(abs);
        return;
    }
    st.requestOpenPath = abs;
    // Go to the design. Opening a drawing or a board moves on to its own workspace from here.
    st.activeWorkspace = AppState::Workspace::Model;
}

void plmDrawIcon(ImDrawList* dl, const char* name, ImVec2 center, float size, ImU32 ink) {
    drawIconGlass(dl, name, center, size, hasIconSdf(name) ? ink : IM_COL32_WHITE, 0);
}

void plmDrawThumb(AppState& st, ImDrawList* dl, const std::string& relPath,
                  const std::string& docType, const std::string& kind, ImVec2 mn, ImVec2 mx) {
    const float round = kit::chipRound();
    const float w = mx.x - mn.x, h = mx.y - mn.y;
    dl->AddRectFilled(mn, mx, Palette::toU32(palette.frameBg), round);
    if (plmKindHasPicture(kind) && !relPath.empty()) {
        const std::string abs = plmAbsPath(st, relPath);
        const GraphGridThumb t =
            graphThumbEnsure(st, st.plmProjectPath(), thumbKeyFor(abs), abs);
        if (t.tex && t.w > 0 && t.h > 0) {
            // Fill the tile and crop the overhang: the renders carry generous margins.
            const float tileAr = w / std::max(h, 1.0f), texAr = (float)t.w / (float)t.h;
            ImVec2 uv0(0, 0), uv1(1, 1);
            if (texAr > tileAr) {
                const float keep = tileAr / texAr;
                uv0.x = 0.5f - keep * 0.5f; uv1.x = 0.5f + keep * 0.5f;
            } else {
                const float keep = texAr / tileAr;
                uv0.y = 0.5f - keep * 0.5f; uv1.y = 0.5f + keep * 0.5f;
            }
            dl->AddImageRounded((ImTextureID)(intptr_t)t.tex, mn, mx, uv0, uv1,
                                IM_COL32_WHITE, round);
            dl->AddRect(mn, mx, controlBorderU32(0.6f), round, 0, metrics::stroke(1.0f));
            return;
        }
    }
    const float icon = std::min(metrics::px(32), std::min(w, h) * 0.55f);
    plmDrawIcon(dl, plmKindIcon(docType, kind),
                ImVec2((mn.x + mx.x) * 0.5f, (mn.y + mx.y) * 0.5f), icon,
                Palette::toU32(palette.textDim));
    dl->AddRect(mn, mx, controlBorderU32(0.6f), round, 0, metrics::stroke(1.0f));
}

void plmDrawAvatar(ImDrawList* dl, const std::string& name, ImVec2 center, float radius) {
    // Four palette roles that stay readable in both themes; the name picks one.
    const float* roles[] = {palette.accent, palette.accent2, palette.statusOk, palette.statusWarn};
    unsigned h = 0;
    for (unsigned char c : name) h = h * 31u + c;
    const float* role = roles[h % 4u];
    float fill[4];
    Palette::withAlpha(role, fill, 0.22f);
    dl->AddCircleFilled(center, radius, Palette::toU32(fill));
    std::string initials;
    bool start = true;
    for (unsigned char c : name) {
        if (std::isspace(c)) { start = true; continue; }
        if (start && c < 0x80 && initials.size() < 2) initials += (char)std::toupper(c);
        start = false;
    }
    if (initials.empty()) initials = "?";
    kit::inkCenteredText(dl, ImGui::GetFont(), radius * 0.95f, center, Palette::toU32(role),
                         initials.c_str());
}

std::string plmStatusText(const PlmItemRow& it) {
    if (it.lifecycle == "Released" && !it.rev.empty()) return "Rev " + it.rev + " released";
    if (!it.rev.empty() && !it.workingRev.empty() && it.workingRev != it.rev)
        return "Working on rev " + it.workingRev;
    if (!it.rev.empty()) return "Rev " + it.rev;
    return "Not released yet";
}

kit::Tone plmStatusTone(const PlmItemRow& it) {
    if (it.lifecycle == "Released") return kit::Tone::Ok;
    return it.rev.empty() ? kit::Tone::Neutral : kit::Tone::Accent;
}

bool plmBoxBegin(const char* id, const char* title, const char* link) {
    pushGlassChildStyle(10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metrics::px(14), metrics::px(12)));
    ImGui::BeginChild(id, ImVec2(0, 0),
                      ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders);
    bool clicked = false;
    if (title && title[0]) {
        ImGui::PushFont(g_plmHub.titleFont);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(title);
        ImGui::PopFont();
        if (link) {
            const float w = ImGui::CalcTextSize(link).x + ImGui::GetStyle().FramePadding.x * 2.0f;
            ImGui::SameLine(ImGui::GetContentRegionMax().x - w);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_Text, kit::toneVec(kit::Tone::Accent));
            clicked = ImGui::Button(link);
            ImGui::PopStyleColor(3);
        }
        ImGui::Dummy(ImVec2(0, metrics::px(2)));
    }
    return clicked;
}

void plmBoxEnd() {
    ImGui::EndChild();
    ImGui::PopStyleVar();
    popGlassChildStyle();
}

std::string plmWhen(const std::string& iso) {
    const long long at = plmIsoToUnix(iso);
    if (at <= 0) return iso;
    const std::time_t now = std::time(nullptr), t = (std::time_t)at;
    if (now - t < 12 * 3600) return kit::fmtAgo((double)at);
    std::tm a{}, b{};
#ifdef _WIN32
    localtime_s(&a, &t); localtime_s(&b, &now);
#else
    localtime_r(&t, &a); localtime_r(&now, &b);
#endif
    char buf[48];
    std::tm midnight = b;
    midnight.tm_hour = midnight.tm_min = midnight.tm_sec = 0;
    const std::time_t today = std::mktime(&midnight);
    if (t >= today) std::strftime(buf, sizeof(buf), "Today, %H:%M", &a);
    else if (t >= today - 86400) std::strftime(buf, sizeof(buf), "Yesterday, %H:%M", &a);
    else std::strftime(buf, sizeof(buf), a.tm_year == b.tm_year ? "%b %d" : "%b %d, %Y", &a);
    return buf;
}

std::string plmDay(const std::string& isoDate) {
    int y = 0, m = 0, d = 0;
    if (std::sscanf(isoDate.c_str(), "%d-%d-%d", &y, &m, &d) != 3 || m < 1 || m > 12)
        return isoDate;
    static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%s %d, %d", kMonths[m - 1], d, y);
    return buf;
}

std::string plmCount(int n, const char* one, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

bool plmTextAt(ImDrawList* dl, ImFont* font, ImVec2 pos, ImU32 col, const std::string& text,
               float maxW) {
    if (font) ImGui::PushFont(font);
    const std::string shown = kit::elide(text.c_str(), maxW);
    dl->AddText(pos, col, shown.c_str());
    if (font) ImGui::PopFont();
    return shown != text;
}

bool plmContains(const std::string& text, const std::string& want) {
    return std::search(text.begin(), text.end(), want.begin(), want.end(), [](char a, char b) {
        return std::tolower((unsigned char)a) == std::tolower((unsigned char)b);
    }) != text.end();
}

void plmDrawTextDiff(AppState& st, const std::string& text, float maxH) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kit::toneVec(kit::Tone::Neutral, 0.06f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, maxH));
    ImGui::BeginChild("##text", ImVec2(0, 0),
                      ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY,
                      ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, metrics::px(4)));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushFont(st.fonts.mono);
    const float lineH = ImGui::GetTextLineHeightWithSpacing(), lead = metrics::px(2);
    size_t at = 0;
    bool first = true;
    while (at <= text.size()) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        if (line.rfind("---", 0) == 0 || line.rfind("+++", 0) == 0) continue;
        if (line.rfind("@@", 0) == 0) {
            if (!first) ImGui::Separator();
            first = false;
            continue;
        }
        const char sign = line.empty() ? ' ' : line[0];
        const float* ink = sign == '+' ? palette.diffAdd : sign == '-' ? palette.diffDel
                                                                       : palette.textDim;
        if (sign == '+' || sign == '-') {
            float wash[4];
            Palette::withAlpha(ink, wash, 0.12f);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            dl->AddRectFilled(ImVec2(ImGui::GetWindowPos().x, p.y - lead),
                              ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowWidth(),
                                     p.y - lead + lineH),
                              Palette::toU32(wash));
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(ink[0], ink[1], ink[2], 1.0f));
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PopFont();
    ImGui::PopStyleVar();
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

}  // namespace ui
