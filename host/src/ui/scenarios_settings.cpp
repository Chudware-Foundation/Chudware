#include "scenarios_internal.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../renderer.h"
#include "camera_anim.h"
#include "sim_manager.h"
#include "sketch_mode.h"
#include "ui_audit.h"
#include "layout.h"
#include "metrics.h"
#include "doc_tabs.h"
#include "settings_modal.h"
#include "copilot/copilot_internal.h"
#include "sim/sim_scene.h"
#include "../ui_theme.h"
#include "firmware/fw_workspace.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include "stb_image_write.h"
#include "imgui_impl_opengl3.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace scenario_detail {

// Real Copilot prose, header and metadata over a shaded mesh, with same-frame framebuffer
// references. Replays suppress only the targeted native font quads, leaving fills, geometry
// and other UI primitives intact. Black/white replays measure actual font coverage.
constexpr const char* kContrastProse =
    "The model preserves the W-shaped face and its critical dimensions as the camera moves. "
    "Every feature remains editable for review.";
constexpr const char* kContrastModel = "fixture";

struct ContrastGlyph {
    int vertex = 0;
    ImRect rect;
    bool wide = false;
    float alpha = 1.0f;
    unsigned int codepoint = 0;
};

struct ContrastTarget {
    ImGuiWindow* window = nullptr;
    std::vector<ContrastGlyph> glyphs;
};

struct ContrastFrame {
    int w = 0, h = 0, sceneW = 0, sceneH = 0;
    ImVec2 displayPos, scale, sceneMin, sceneMax;
    ImRect clip;
    std::vector<unsigned char> actual, background, black, white, scene;
    std::vector<ContrastGlyph> glyphs;
};

static struct TextContrastShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, capture = 0;
    double started = 0;
    std::string dir;
    ImGuiID inputId = 0;
    ImVec2 click;
    ImRect target;
    SceneShotInput input;
    ContrastFrame first, moved;
    nlohmann::json report = {{"scenario", "text_contrast"}, {"ok", false},
                             {"checks", nlohmann::json::array()},
                             {"captures", nlohmann::json::array()}};
} g_textContrast;

static bool contrastCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& p = g_textContrast;
    p.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("text_contrast: %s %s\n", ok ? "PASS" : "FAIL", name);
    std::fflush(stdout);
    if (!ok) {
        p.failed = p.done = true;
        p.report["failure"] = {{"name", name}, {"step", p.step}, {"evidence", evidence}};
    }
    return ok;
}

static ImGuiWindow* contrastProseWindow() {
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (!g) return nullptr;
    for (ImGuiWindow* window : g->Windows) {
        if (window->Active && !window->Hidden && window->DrawList &&
            std::strstr(window->Name, "Copilot") &&
            std::strstr(window->Name, "/##prose_sel_"))
            return window;
    }
    return nullptr;
}

static std::vector<ContrastGlyph> contrastGlyphs(ImGuiWindow* child) {
    std::vector<ContrastGlyph> out;
    if (!child || !child->DrawList) return out;
    ImDrawList* dl = child->DrawList;
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    for (int i = 0; i + 3 < dl->VtxBuffer.Size; ++i) {
        const auto& a = dl->VtxBuffer[i];
        const auto& b = dl->VtxBuffer[i + 1];
        const auto& c = dl->VtxBuffer[i + 2];
        const auto& d = dl->VtxBuffer[i + 3];
        if (!(a.uv.x < c.uv.x && a.uv.y < c.uv.y &&
              a.uv.y == b.uv.y && b.uv.x == c.uv.x &&
              c.uv.y == d.uv.y && d.uv.x == a.uv.x &&
              a.pos.x < c.pos.x && a.pos.y < c.pos.y))
            continue;
        const ImFontGlyph* match = nullptr;
        for (ImFont* font : atlas->Fonts) {
            for (const ImFontGlyph& glyph : font->Glyphs) {
                if (glyph.Visible && a.uv.x == glyph.U0 && a.uv.y == glyph.V0 &&
                    c.uv.x == glyph.U1 && c.uv.y == glyph.V1) {
                    match = &glyph;
                    break;
                }
            }
            if (match) break;
        }
        if (!match) continue;  // excludes the atlas white-pixel selection/caret rectangles
        out.push_back({i, ImRect(a.pos, c.pos), match->Codepoint == 'W',
                       float((a.col >> IM_COL32_A_SHIFT) & 0xff) / 255.0f, match->Codepoint});
        i += 3;
    }
    return out;
}

// Match the actual consecutive native font quads for a known rendered label, not a
// presumed pixel rectangle. The header paints its hits and fills in the same owner list.
static std::vector<ContrastGlyph> contrastTextRun(ImGuiWindow* owner, const char* text) {
    const auto glyphs = contrastGlyphs(owner);
    const size_t count = std::strlen(text);
    std::vector<ContrastGlyph> found;
    for (size_t i = 0; count && i + count <= glyphs.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < count; ++j) {
            if (glyphs[i + j].codepoint != static_cast<unsigned char>(text[j]) ||
                (j && glyphs[i + j].vertex != glyphs[i + j - 1].vertex + 4)) {
                match = false;
                break;
            }
        }
        if (match && (found.empty() || glyphs[i].rect.Min.y < found.front().rect.Min.y))
            found.assign(glyphs.begin() + i, glyphs.begin() + i + count);
    }
    return found;
}

static void contrastBox(Renderer& renderer) {
    Renderer::PartMesh part;
    part.body_id = 1;
    part.color[0] = part.color[1] = part.color[2] = 0.025f;
    part.roughness = 0.5f;
    auto& m = part.mesh;
    auto face = [&](const std::array<std::array<float, 3>, 4>& p,
                    const std::array<float, 3>& normal) {
        const uint32_t base = static_cast<uint32_t>(m.positions.size() / 3);
        for (const auto& v : p) {
            m.positions.insert(m.positions.end(), v.begin(), v.end());
            m.normals.insert(m.normals.end(), normal.begin(), normal.end());
        }
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    };
    face({{{-50,-50,5}, {50,-50,5}, {50,50,5}, {-50,50,5}}}, {0,0,1});
    face({{{-50,50,-5}, {50,50,-5}, {50,-50,-5}, {-50,-50,-5}}}, {0,0,-1});
    face({{{-50,-50,-5}, {50,-50,-5}, {50,-50,5}, {-50,-50,5}}}, {0,-1,0});
    face({{{50,50,-5}, {-50,50,-5}, {-50,50,5}, {50,50,5}}}, {0,1,0});
    face({{{-50,50,-5}, {-50,-50,-5}, {-50,-50,5}, {-50,50,5}}}, {-1,0,0});
    face({{{50,-50,-5}, {50,50,-5}, {50,50,5}, {50,-50,5}}}, {1,0,0});
    m.bbMin = Vec3(-50, -50, -5);
    m.bbMax = Vec3(50, 50, 5);
    m.center = Vec3(0, 0, 0);
    m.radius = std::sqrt(5025.0f);
    std::vector<Renderer::PartMesh> parts;
    parts.push_back(std::move(part));
    renderer.setMeshes(std::move(parts));
}

static bool contrastReadPixels(int w, int h, bool scene, AppState& st,
                        std::vector<unsigned char>& pixels) {
    if (w <= 0 || h <= 0 || (scene && !st.renderer)) return false;
    pixels.resize(static_cast<size_t>(w) * h * 4);
    GLint oldReadFbo = 0, oldDrawFbo = 0, oldReadBuffer = 0, oldPackBuffer = 0;
    GLint oldAlignment = 0, oldRowLength = 0, oldSkipRows = 0, oldSkipPixels = 0, viewport[4];
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &oldReadFbo);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &oldDrawFbo);
    glGetIntegerv(GL_READ_BUFFER, &oldReadBuffer);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldPackBuffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &oldAlignment);
    glGetIntegerv(GL_PACK_ROW_LENGTH, &oldRowLength);
    glGetIntegerv(GL_PACK_SKIP_ROWS, &oldSkipRows);
    glGetIntegerv(GL_PACK_SKIP_PIXELS, &oldSkipPixels);
    glGetIntegerv(GL_VIEWPORT, viewport);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST), cull = glIsEnabled(GL_CULL_FACE);
    if (scene) {
        st.renderer->beginOverlay();
        glReadBuffer(GL_COLOR_ATTACHMENT0);
    } else {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glReadBuffer(GL_BACK);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    if (scene) st.renderer->endOverlay(false);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, oldDrawFbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, oldReadFbo);
    glReadBuffer(oldReadBuffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPackBuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, oldAlignment);
    glPixelStorei(GL_PACK_ROW_LENGTH, oldRowLength);
    glPixelStorei(GL_PACK_SKIP_ROWS, oldSkipRows);
    glPixelStorei(GL_PACK_SKIP_PIXELS, oldSkipPixels);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    if (scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (cull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    return true;
}

static bool contrastWritePng(const std::string& path, const std::vector<unsigned char>& pixels,
                      int w, int h) {
    if (w <= 0 || h <= 0 || pixels.size() != static_cast<size_t>(w) * h * 4) return false;
    std::vector<unsigned char> flipped(pixels.size());
    for (int y = 0; y < h; ++y)
        std::memcpy(flipped.data() + static_cast<size_t>(h - 1 - y) * w * 4,
                    pixels.data() + static_cast<size_t>(y) * w * 4, static_cast<size_t>(w) * 4);
    return stbi_write_png(path.c_str(), w, h, 4, flipped.data(), w * 4) != 0;
}

static void contrastReplay(int w, int h) {
    GLint drawFbo = 0, viewport[4];
    GLfloat clear[4];
    GLboolean colorMask[4];
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
    glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, w, h);
    glClearColor(ui::palette.windowBg[0], ui::palette.windowBg[1], ui::palette.windowBg[2], 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawFbo);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    glClearColor(clear[0], clear[1], clear[2], clear[3]);
    glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
    if (scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
}

static bool contrastCapture(AppState& st, ImGuiWindow* child, int w, int h, ContrastFrame& f,
                     const std::vector<ContrastTarget>& extra) {
    if (!child || !ImGui::GetDrawData()) return false;
    ui::simscene::ViewportCtx vp;
    if (!sceneShotViewport(st, vp)) return false;
    f.w = w; f.h = h;
    f.sceneW = vp.cam.ssWidth; f.sceneH = vp.cam.ssHeight;
    f.sceneMin = vp.imgMin; f.sceneMax = vp.imgMax;
    f.displayPos = ImGui::GetDrawData()->DisplayPos;
    f.scale = ImVec2(w / ImGui::GetDrawData()->DisplaySize.x,
                     h / ImGui::GetDrawData()->DisplaySize.y);
    f.clip = child->InnerClipRect;
    f.glyphs = contrastGlyphs(child);
    if (f.glyphs.empty() || f.sceneMax.x <= f.sceneMin.x || f.sceneMax.y <= f.sceneMin.y ||
        !contrastReadPixels(w, h, false, st, f.actual) ||
        !contrastReadPixels(f.sceneW, f.sceneH, true, st, f.scene))
        return false;

    struct ReferenceList {
        ImDrawList* dl = nullptr;
        const std::vector<ContrastGlyph>* glyphs = nullptr;
        std::vector<ImU32> colors;
        std::vector<ImDrawCallback> callbacks;
    };
    std::vector<ReferenceList> lists;
    lists.reserve(extra.size() + 1);
    lists.push_back({child->DrawList, &f.glyphs, {}, {}});
    for (const auto& target : extra) {
        if (!target.window || !target.window->DrawList || target.glyphs.empty()) return false;
        for (const auto& list : lists)
            if (list.dl == target.window->DrawList) return false;
        lists.push_back({target.window->DrawList, &target.glyphs, {}, {}});
    }
    for (auto& list : lists) {
        list.colors.reserve(list.glyphs->size() * 4);
        for (const auto& q : *list.glyphs)
            for (int k = 0; k < 4; ++k) list.colors.push_back(list.dl->VtxBuffer[q.vertex + k].col);
        list.callbacks.reserve(list.dl->CmdBuffer.Size);
        for (ImDrawCmd& cmd : list.dl->CmdBuffer) {
            list.callbacks.push_back(cmd.UserCallback);
            if (cmd.UserCallback) cmd.UserCallback = ImDrawCallback_ResetRenderState;
        }
    }
    auto renderReference = [&](int mode, std::vector<unsigned char>& pixels) {
        for (auto& list : lists) {
            size_t n = 0;
            for (const auto& q : *list.glyphs) for (int k = 0; k < 4; ++k) {
                const ImU32 original = list.colors[n++];
                list.dl->VtxBuffer[q.vertex + k].col = mode == 0 ? (original & ~IM_COL32_A_MASK)
                    : (mode == 1 ? IM_COL32(0, 0, 0, 255) : IM_COL32(255, 255, 255, 255));  // gui-lint: allow font-coverage reference endpoints, not UI colors
            }
        }
        contrastReplay(w, h);
        return contrastReadPixels(w, h, false, st, pixels);
    };
    const bool ok = renderReference(0, f.background) && renderReference(1, f.black) &&
                    renderReference(2, f.white);
    for (auto& list : lists) {
        size_t n = 0;
        for (const auto& q : *list.glyphs)
            for (int k = 0; k < 4; ++k) list.dl->VtxBuffer[q.vertex + k].col = list.colors[n++];
        for (int i = 0; i < list.dl->CmdBuffer.Size; ++i)
            list.dl->CmdBuffer[i].UserCallback = list.callbacks[i];
    }
    // Leave the live backbuffer in the actual state, not the white-mask reference.
    contrastReplay(w, h);
    return ok;
}

static double contrastLinear(double s) {
    s = std::clamp(s, 0.0, 1.0);
    return s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
}

static double contrastLuminance(const double rgb[3]) {
    return 0.2126 * contrastLinear(rgb[0]) + 0.7152 * contrastLinear(rgb[1]) +
           0.0722 * contrastLinear(rgb[2]);
}

static double contrastRatio(double a, double b) {
    return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
}

static const unsigned char* contrastPixel(const std::vector<unsigned char>& pixels,
                                   int w, int h, int x, int y) {
    if (x < 0 || x >= w || y < 0 || y >= h) return nullptr;
    return pixels.data() + (static_cast<size_t>(h - 1 - y) * w + x) * 4;
}

struct ContrastSample {
    bool valid = false, light = false, readable = false;
    double sceneLum = 0, backgroundLum = 0, inkLum = 0, ratio = 0, coverage = 0;
    std::array<int, 3> scene{}, background{}, actual{};
};

static ContrastSample contrastSample(const ContrastFrame& f, int x, int y, float vertexAlpha,
                              const ImRect* clip = nullptr) {
    ContrastSample s;
    const auto* a = contrastPixel(f.actual, f.w, f.h, x, y);
    const auto* b = contrastPixel(f.background, f.w, f.h, x, y);
    const auto* black = contrastPixel(f.black, f.w, f.h, x, y);
    const auto* white = contrastPixel(f.white, f.w, f.h, x, y);
    if (!a || !b || !black || !white) return s;
    s.coverage = (double(white[0]) - black[0]) / 255.0 * vertexAlpha;
    if (s.coverage < 0.72) return s;
    const float sx = f.displayPos.x + (x + 0.5f) / f.scale.x;
    const float sy = f.displayPos.y + (y + 0.5f) / f.scale.y;
    if (!(clip ? *clip : f.clip).Contains(ImVec2(sx, sy))) return s;
    const int ix = static_cast<int>((sx - f.sceneMin.x) * f.sceneW / (f.sceneMax.x - f.sceneMin.x));
    const int iy = static_cast<int>((sy - f.sceneMin.y) * f.sceneH / (f.sceneMax.y - f.sceneMin.y));
    const auto* scene = contrastPixel(f.scene, f.sceneW, f.sceneH, ix, iy);
    if (!scene) return s;
    double bg[3], raw[3], ink[3];
    for (int c = 0; c < 3; ++c) {
        s.scene[c] = scene[c]; s.background[c] = b[c]; s.actual[c] = a[c];
        raw[c] = scene[c] / 255.0;
        bg[c] = b[c] / 255.0;
        ink[c] = std::clamp((a[c] / 255.0 - bg[c] * (1.0 - s.coverage)) / s.coverage, 0.0, 1.0);
    }
    s.sceneLum = contrastLuminance(raw);
    s.backgroundLum = contrastLuminance(bg);
    s.inkLum = contrastLuminance(ink);
    const ImVec4 light = ui::adaptiveSurface(0.0f).textPrimary;
    const ImVec4 dark = ui::adaptiveSurface(1.0f).textPrimary;
    const double lightRgb[3] = {light.x, light.y, light.z}, darkRgb[3] = {dark.x, dark.y, dark.z};
    s.light = contrastRatio(s.backgroundLum, contrastLuminance(lightRgb)) >
              contrastRatio(s.backgroundLum, contrastLuminance(darkRgb));
    s.ratio = contrastRatio(s.backgroundLum, s.inkLum);
    s.readable = s.ratio >= 4.0 && (s.light ? s.inkLum > s.backgroundLum : s.inkLum < s.backgroundLum);
    s.valid = true;
    return s;
}

static nlohmann::json contrastSampleJson(const ContrastSample& s, int x, int y) {
    return {{"pixel", {x, y}}, {"scene_rgb", s.scene}, {"background_rgb", s.background},
            {"actual_rgb", s.actual}, {"scene_linear_luminance", s.sceneLum},
            {"background_linear_luminance", s.backgroundLum}, {"ink_linear_luminance", s.inkLum},
            {"ink_contrast", s.ratio}, {"coverage", s.coverage}, {"expected_light", s.light},
            {"readable", s.readable}};
}

static bool contrastMeasureLabel(const ContrastFrame& f, ImGuiWindow* owner,
                          const std::vector<ContrastGlyph>& glyphs,
                          const char* label, const char* checkName) {
    if (!owner || glyphs.size() != std::strlen(label))
        return contrastCheck(checkName, false, {{"label", label}, {"glyphs", glyphs.size()},
                                               {"owner", owner ? owner->Name : "(missing)"}});
    const ImRect clip(owner->Pos, ImVec2(owner->Pos.x + owner->Size.x, owner->Pos.y + owner->Size.y));
    int darkPixels = 0, lightChoice = 0, readable = 0, otherPixels = 0;
    nlohmann::json examples = nlohmann::json::array(), failures = nlohmann::json::array();
    for (const auto& q : glyphs) {
        const int x0 = std::max(0, int(std::floor((q.rect.Min.x - f.displayPos.x) * f.scale.x)));
        const int x1 = std::min(f.w, int(std::ceil((q.rect.Max.x - f.displayPos.x) * f.scale.x)));
        const int y0 = std::max(0, int(std::floor((q.rect.Min.y - f.displayPos.y) * f.scale.y)));
        const int y1 = std::min(f.h, int(std::ceil((q.rect.Max.y - f.displayPos.y) * f.scale.y)));
        for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
            const auto sample = contrastSample(f, x, y, q.alpha, &clip);
            if (!sample.valid) continue;
            if (sample.sceneLum >= 0.12) { ++otherPixels; continue; }
            ++darkPixels;
            lightChoice += sample.light;
            readable += sample.readable;
            if (examples.size() < 4) examples.push_back(contrastSampleJson(sample, x, y));
            if (!sample.readable && failures.size() < 4)
                failures.push_back(contrastSampleJson(sample, x, y));
        }
    }
    const bool choices = ui::activeTheme != ui::Theme::Light ? lightChoice * 10 >= darkPixels * 9
                                                             : lightChoice * 10 <= darkPixels;
    return contrastCheck(checkName,
        darkPixels >= 8 && readable * 10 >= darkPixels * 9 && choices,
        {{"label", label}, {"owner", owner->Name}, {"glyph_quads", glyphs.size()},
         {"dark_scene_pixels", darkPixels}, {"other_scene_pixels", otherPixels},
         {"dark_pixels_choosing_light", lightChoice}, {"readable_dark_pixels", readable},
         {"examples", examples}, {"failures", failures}});
}

struct ContrastCounts {
    int dark = 0, darkGood = 0, bright = 0, brightGood = 0;
    int darkLight = 0, brightLight = 0, splitDark = 0, splitBright = 0;
    int splitDarkGood = 0, splitBrightGood = 0;
    int candidatePixels = 0, coveragePixels = 0, validPixels = 0, intermediatePixels = 0;
    double maximumCoverage = 0.0;
    nlohmann::json maximumCoverageSample = nullptr;
    nlohmann::json examples = nlohmann::json::array();
};

static ContrastCounts contrastMeasure(const ContrastFrame& f, const ImRect& target) {
    ContrastCounts n;
    for (const auto& q : f.glyphs) {
        const int x0 = std::max(0, int(std::floor((q.rect.Min.x - f.displayPos.x) * f.scale.x)));
        const int x1 = std::min(f.w, int(std::ceil((q.rect.Max.x - f.displayPos.x) * f.scale.x)));
        const int y0 = std::max(0, int(std::floor((q.rect.Min.y - f.displayPos.y) * f.scale.y)));
        const int y1 = std::min(f.h, int(std::ceil((q.rect.Max.y - f.displayPos.y) * f.scale.y)));
        const bool split = q.wide && std::fabs(q.rect.Min.x - target.Min.x) < 1.0f &&
                           std::fabs(q.rect.Min.y - target.Min.y) < 1.0f;
        for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
            const auto* black = contrastPixel(f.black, f.w, f.h, x, y);
            const auto* white = contrastPixel(f.white, f.w, f.h, x, y);
            if (black && white) {
                ++n.candidatePixels;
                const double coverage = (double(white[0]) - black[0]) / 255.0 * q.alpha;
                if (coverage >= 0.72) ++n.coveragePixels;
                if (coverage > n.maximumCoverage) {
                    n.maximumCoverage = coverage;
                    n.maximumCoverageSample = {{"pixel", {x, y}}, {"vertex_alpha", q.alpha},
                        {"black", {black[0], black[1], black[2]}},
                        {"white", {white[0], white[1], white[2]}}};
                }
            }
            const auto s = contrastSample(f, x, y, q.alpha);
            if (!s.valid) continue;
            ++n.validPixels;
            if (s.sceneLum >= 0.12 && s.sceneLum <= 0.40) { ++n.intermediatePixels; continue; }
            if (s.sceneLum < 0.12) {
                ++n.dark; n.darkGood += s.readable; n.darkLight += s.light;
                if (split) { ++n.splitDark; n.splitDarkGood += s.readable; }
            } else {
                ++n.bright; n.brightGood += s.readable; n.brightLight += s.light;
                if (split) { ++n.splitBright; n.splitBrightGood += s.readable; }
            }
            if (n.examples.size() < 8 && (split || !s.readable))
                n.examples.push_back(contrastSampleJson(s, x, y));
        }
    }
    return n;
}

static bool contrastMeasureFrame(const ContrastFrame& f, const char* phase, const ImRect& target) {
    const auto n = contrastMeasure(f, target);
    const bool lightInk = ui::activeTheme != ui::Theme::Light;
    const nlohmann::json evidence = {
        {"phase", phase}, {"glyph_quads", f.glyphs.size()}, {"scene_dark_pixels", n.dark},
        {"scene_bright_pixels", n.bright}, {"scene_dark_readable", n.darkGood},
        {"scene_bright_readable", n.brightGood}, {"dark_pixels_choosing_light", n.darkLight},
        {"bright_pixels_choosing_light", n.brightLight},
        {"target_W_scene_dark_pixels", n.splitDark}, {"target_W_scene_bright_pixels", n.splitBright},
        {"target_W_dark_readable", n.splitDarkGood}, {"target_W_bright_readable", n.splitBrightGood},
        {"coverage_method", n.splitDark && n.splitBright ? "split_glyph" : "precise_dark_light_pixels"},
        {"candidate_pixels", n.candidatePixels}, {"coverage_pixels", n.coveragePixels},
        {"valid_pixels", n.validPixels}, {"intermediate_scene_pixels", n.intermediatePixels},
        {"maximum_coverage", n.maximumCoverage}, {"maximum_coverage_sample", n.maximumCoverageSample},
        {"framebuffer", {f.w, f.h}}, {"scene_framebuffer", {f.sceneW, f.sceneH}},
        {"clip", {f.clip.Min.x, f.clip.Min.y, f.clip.Max.x, f.clip.Max.y}},
        {"examples", n.examples}};
    const bool enough = f.glyphs.size() >= 20 && n.dark >= 12 && n.bright >= 12;
    const bool readable = n.darkGood * 10 >= n.dark * 9 && n.brightGood * 10 >= n.bright * 9;
    const bool splitCovered = std::strcmp(phase, "split") != 0 || (n.splitDark > 0 && n.splitBright > 0);
    const bool splitReadable = !n.splitDark || !n.splitBright ||
        (n.splitDarkGood * 10 >= n.splitDark * 9 && n.splitBrightGood * 10 >= n.splitBright * 9);
    // The pinned slab hides the scene in every theme. The composited background, not the
    // unoccluded scene FBO, determines the right ink.
    const int litPixels = n.darkLight + n.brightLight, pixels = n.dark + n.bright;
    const bool choices = lightInk ? litPixels * 10 >= pixels * 9 : litPixels * 10 <= pixels;
    const std::string name = std::string(phase) + "_local_pixel_contrast";
    return contrastCheck(name.c_str(), enough && readable && splitCovered && splitReadable && choices, evidence);
}

static bool contrastMeasureMotion(const ContrastFrame& before, const ContrastFrame& after) {
    int transitioned = 0, readable = 0, compositedChoice = 0;
    nlohmann::json examples = nlohmann::json::array();
    if (before.w != after.w || before.h != after.h)
        return contrastCheck("same_frame_camera_response", false, {{"reason", "framebuffer_resized"}});
    bool sameLayout = before.glyphs.size() == after.glyphs.size();
    for (size_t i = 0; sameLayout && i < before.glyphs.size(); ++i) {
        const auto& a = before.glyphs[i].rect;
        const auto& b = after.glyphs[i].rect;
        sameLayout = std::fabs(a.Min.x - b.Min.x) < 0.1f && std::fabs(a.Min.y - b.Min.y) < 0.1f &&
                     std::fabs(a.Max.x - b.Max.x) < 0.1f && std::fabs(a.Max.y - b.Max.y) < 0.1f;
    }
    if (!sameLayout)
        return contrastCheck("same_frame_camera_response", false,
                             {{"reason", "prose_layout_changed"}, {"before_glyphs", before.glyphs.size()},
                              {"after_glyphs", after.glyphs.size()}});
    for (const auto& q : before.glyphs) {
        const int x0 = std::max(0, int(std::floor((q.rect.Min.x - before.displayPos.x) * before.scale.x)));
        const int x1 = std::min(before.w, int(std::ceil((q.rect.Max.x - before.displayPos.x) * before.scale.x)));
        const int y0 = std::max(0, int(std::floor((q.rect.Min.y - before.displayPos.y) * before.scale.y)));
        const int y1 = std::min(before.h, int(std::ceil((q.rect.Max.y - before.displayPos.y) * before.scale.y)));
        for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
            const auto a = contrastSample(before, x, y, q.alpha);
            const auto b = contrastSample(after, x, y, q.alpha);
            if (!a.valid || !b.valid || a.sceneLum <= 0.40 || b.sceneLum >= 0.12) continue;
            ++transitioned;
            readable += a.readable && b.readable;
            const bool lightInk = ui::activeTheme != ui::Theme::Light;   // the slab's, both times
            compositedChoice += a.light == lightInk && b.light == lightInk;
            if (examples.size() < 5)
                examples.push_back({{"before", contrastSampleJson(a, x, y)},
                                    {"after", contrastSampleJson(b, x, y)}});
        }
    }
    return contrastCheck("same_frame_camera_response",
                         transitioned >= 8 && readable * 10 >= transitioned * 9 &&
                             compositedChoice * 10 >= transitioned * 9,
                         {{"scene_bright_to_dark_pixels", transitioned}, {"readable_both", readable},
                          {"composited_choices_correct", compositedChoice}, {"examples", examples}});
}

void textContrastTick(AppState& st) {
    auto& p = g_textContrast;
    if (!p.init) {
        p.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        p.want = st.shot && mode && std::strcmp(mode, "text_contrast") == 0;
        if (!p.want) return;
        const char* dir = std::getenv("CHUDWARE_TEXT_CONTRAST_OUT");
        p.dir = dir && *dir ? dir : "scratch/text_contrast_shots";
        p.started = pipingNow();
        std::error_code ec;
        std::filesystem::create_directories(p.dir, ec);
        if (ec) {
            contrastCheck("output_directory", false, {{"path", p.dir}, {"error", ec.message()}});
            return;
        }
        // An explicit session override is accepted only within the scenario's private output
        // root. Without one, the normal per-CHUDWARE_SHOT private session store is used.
        const char* session = std::getenv("CHUDWARE_SESSIONS_DIR");
        if (session && *session) {
            auto root = std::filesystem::weakly_canonical(p.dir, ec);
            if (ec) {
                contrastCheck("private_session_root", false, {{"error", ec.message()}});
                return;
            }
            auto store = std::filesystem::weakly_canonical(session, ec);
            if (ec || store == root ||
                std::mismatch(root.begin(), root.end(), store.begin(), store.end()).first != root.end()) {
                contrastCheck("private_session_root", false, {{"output_root", root.string()},
                              {"session_dir", session}, {"error", ec.message()}});
                return;
            }
        }
        p.report["session_store"] = session && *session ? session : "per-shot private store";
    }
    if (!p.want || p.done) return;
    if (pipingNow() - p.started > 120.0) {
        contrastCheck("timeout", false, {{"step", p.step}, {"worker_started", st.workerStarted},
                                        {"prose_window", contrastProseWindow() != nullptr}});
        return;
    }
    if (!st.workerStarted || st.frame < 5 || p.capture) return;
    st.activeWorkspace = AppState::Workspace::Model;
    st.shotWorkspacePin = static_cast<int>(AppState::Workspace::Model);
    st.showAIPanel = true;
    auto& io = ImGui::GetIO();
    if (p.step < 5) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    switch (p.step) {
    case 0: {
        if (!contrastCheck("renderer_available", st.renderer != nullptr, {})) return;
        glfwSetWindowSize(st.win, static_cast<int>(ui::metrics::px(1280.0f)),
                          static_cast<int>(ui::metrics::px(1000.0f)));
        st.showFeatureTree = false;
        st.settings.copilotCollapsed = false;
        st.showSessionsPicker = st.showAISettingsOverlay = st.showTaskList = st.showArtifacts = false;
        st.designStarted = true;
        st.chat.clear();
        ChatMsg m;
        // A restored message is already past the native entrance fade; retain a real timestamp
        // for the metadata row without making the pixel gate depend on rendering speed.
        m.ts = chatNowEpoch() - 60.0;
        m.model = kContrastModel;
        m.text = kContrastProse;
        st.chat.push_back(std::move(m));
        st.displayStyle = 0;
        st.orthographic = true;
        st.showGroundShadow = false;
        st.showRealView = false;
        st.showTriad = false;
        st.showPlane[0] = st.showPlane[1] = st.showPlane[2] = false;
        st.planesUserToggled = true;
        st.animActive = false;
        ui::cancelCameraAnimation();
        st.yaw = 0.0f; st.pitch = 90.0f; st.zoom = 2.0f;
        st.pan[0] = st.pan[1] = st.pan[2] = 0.0f;
        contrastBox(*st.renderer);
        // The dark box needs a bright scene beside it, whatever canvas the theme brings.
        {
            const ui::Palette light = ui::themePalette(ui::Theme::Light);
            std::copy_n(light.viewportTop, 4, ui::palette.viewportTop);
            std::copy_n(light.viewportMid, 4, ui::palette.viewportMid);
            std::copy_n(light.viewportBottom, 4, ui::palette.viewportBottom);
        }
        p.report["mesh"] = {{"kind", "shaded_closed_box"}, {"triangles", 12},
                            {"dimensions", {100, 100, 10}}, {"material_rgb", {0.025, 0.025, 0.025}}};
        p.report["theme"] = ui::themeId(ui::activeTheme);
        p.report["ui_scale"] = ui::uiScale;
        p.step = 1;
        break;
    }
    case 1: {
        ImGuiWindow* child = contrastProseWindow();
        ui::simscene::ViewportCtx vp;
        if (!child || !sceneShotViewport(st, vp)) return;
        const auto glyphs = contrastGlyphs(child);
        const auto wide = std::find_if(glyphs.begin(), glyphs.end(), [](const auto& q) { return q.wide; });
        if (wide == glyphs.end()) return;
        const float edge[3] = {50.0f, 0.0f, 5.0f};
        ImVec2 projected;
        if (!ui::simscene::worldToScreen(vp, edge, projected)) return;
        const ImVec2 target((wide->rect.Min.x + wide->rect.Max.x) * 0.5f,
                            (child->InnerClipRect.Min.y + child->InnerClipRect.Max.y) * 0.5f);
        const float dx = projected.x - target.x, dy = target.y - projected.y;
        if (std::fabs(dx) > 0.75f || std::fabs(dy) > 0.75f) {
            const float worldPerPixel = 2.0f * vp.cam.halfHeight / (vp.imgMax.y - vp.imgMin.y);
            st.pan[0] += (vp.cam.right.x * dx + vp.cam.up.x * dy) * worldPerPixel;
            st.pan[1] += (vp.cam.right.y * dx + vp.cam.up.y * dy) * worldPerPixel;
            st.pan[2] += (vp.cam.right.z * dx + vp.cam.up.z * dy) * worldPerPixel;
            return;
        }
        p.target = wide->rect;
        p.inputId = child->ChildId;
        p.click = ImVec2((wide->rect.Min.x + wide->rect.Max.x) * 0.5f,
                         (wide->rect.Min.y + wide->rect.Max.y) * 0.5f);
        p.report["target_glyph"] = {{"character", "W"},
            {"rect", {p.target.Min.x, p.target.Min.y, p.target.Max.x, p.target.Max.y}},
            {"projected_edge", {projected.x, projected.y}}, {"alignment_error", {dx, dy}}};
        p.capture = 1; p.step = 2;
        break;
    }
    case 3: {
        const auto& cam = st.renderer->camera();
        const auto backdrop = ui::viewportBackdrop();
        if (!backdrop.valid()) return;
        // Translate the real camera by 48 logical pixels so previously bright pixels of the
        // SAME glyphs are covered by the box on the next rendered frame.
        const float worldPerPixel = 2.0f * cam.halfHeight / (backdrop.screenMax.y - backdrop.screenMin.y);
        const float shift = ui::metrics::px(48.0f) * worldPerPixel;
        st.pan[0] -= cam.right.x * shift;
        st.pan[1] -= cam.right.y * shift;
        st.pan[2] -= cam.right.z * shift;
        p.report["camera_shift_logical_pixels"] = ui::metrics::px(48.0f);
        p.capture = 2; p.step = 4;
        break;
    }
    case 5:
        if (p.input.click(p.click)) p.step = 6;
        break;
    case 6:
        if (!contrastCheck("native_prose_focus", ImGui::GetInputTextState(p.inputId) != nullptr &&
                           ImGui::GetCurrentContext()->ActiveId == p.inputId,
                           {{"item_id", p.inputId}, {"active_id", ImGui::GetCurrentContext()->ActiveId}})) return;
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_A, true);
        p.step = 7;
        break;
    case 7:
        io.AddKeyEvent(ImGuiKey_A, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        p.step = 8;
        break;
    case 8: {
        const std::string selected = chatInputSelection(p.inputId);
        if (!contrastCheck("native_select_all", selected == kContrastProse, {{"selection", selected}})) return;
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_C, true);
        p.step = 9;
        break;
    }
    case 9:
        io.AddKeyEvent(ImGuiKey_C, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        p.step = 10;
        break;
    case 10: {
        const char* clipboard = ImGui::GetClipboardText();
        const std::string copied = clipboard ? clipboard : "";
        if (!contrastCheck("native_copy_plain_prose", copied == kContrastProse, {{"clipboard", copied}})) return;
        p.capture = 3; p.step = 11;
        break;
    }
    default: break;
    }
}

bool textContrastEndFrame(AppState& st, int w, int h, const char* screenshotPath, bool& done) {
    auto& p = g_textContrast;
    if (!p.want) return false;
    ++st.frame;
    if (p.capture == 1 || p.capture == 2) {
        const int capture = p.capture;
        p.capture = 0;
        ImGuiWindow* child = contrastProseWindow();
        ImGuiWindow* header = nullptr;
        ImGuiWindow* metadata = nullptr;
        std::vector<ContrastGlyph> chatGlyphs, sessionsGlyphs, modelGlyphs;
        std::vector<ContrastTarget> extra;
        bool targetsReady = true;
        if (capture == 1) {
            header = ImGui::FindWindowByName("Copilot###AI");
            metadata = child ? child->ParentWindow : nullptr;
            chatGlyphs = contrastTextRun(header, "Chat");
            sessionsGlyphs = contrastTextRun(header, "Sessions");
            modelGlyphs = contrastTextRun(metadata, kContrastModel);
            targetsReady = contrastCheck("native_header_metadata_glyph_runs",
                header && metadata && chatGlyphs.size() == std::strlen("Chat") &&
                    sessionsGlyphs.size() == std::strlen("Sessions") &&
                    modelGlyphs.size() == std::strlen(kContrastModel),
                {{"header", header ? header->Name : "(missing)"},
                 {"metadata_owner", metadata ? metadata->Name : "(missing)"},
                 {"chat_glyphs", chatGlyphs.size()}, {"sessions_glyphs", sessionsGlyphs.size()},
                 {"metadata_glyphs", modelGlyphs.size()}});
            if (targetsReady) {
                std::vector<ContrastGlyph> headerGlyphs = chatGlyphs;
                headerGlyphs.insert(headerGlyphs.end(), sessionsGlyphs.begin(), sessionsGlyphs.end());
                extra.push_back({header, std::move(headerGlyphs)});
                extra.push_back({metadata, modelGlyphs});
            }
        }
        ContrastFrame f;
        if (targetsReady && !contrastCheck("capture_real_prose_and_scene",
                child && child->ChildId == p.inputId && contrastCapture(st, child, w, h, f, extra),
                {{"phase", capture}, {"window", child ? child->Name : "(missing)"},
                 {"expected_id", p.inputId}, {"actual_id", child ? child->ChildId : 0}})) {
            // The failure is reported and captured below.
        } else if (targetsReady) {
            const std::string prefix = p.dir + (capture == 1 ? "/01_split" : "/02_moved");
            const bool written = contrastWritePng(prefix + ".png", f.actual, w, h) &&
                                 contrastWritePng(prefix + "_background.png", f.background, w, h) &&
                                 (capture != 2 || !screenshotPath ||
                                  contrastWritePng(screenshotPath, f.actual, w, h));
            if (contrastCheck("capture_written", written, {{"prefix", prefix}})) {
                p.report["captures"].push_back(prefix + ".png");
                p.report["captures"].push_back(prefix + "_background.png");
                if (contrastMeasureFrame(f, capture == 1 ? "split" : "moved", p.target) &&
                    (capture != 1 ||
                     (contrastMeasureLabel(f, header, chatGlyphs, "Chat", "header_chat_dark_contrast") &&
                      contrastMeasureLabel(f, header, sessionsGlyphs, "Sessions", "header_sessions_dark_contrast") &&
                      contrastMeasureLabel(f, metadata, modelGlyphs, kContrastModel,
                                           "assistant_metadata_dark_contrast")))) {
                    if (capture == 1) {
                        p.first = std::move(f);
                        p.step = 3;
                    } else if (contrastMeasureMotion(p.first, f)) {
                        p.moved = std::move(f);
                        p.step = 5;
                    }
                }
            }
        }
    } else if (p.capture == 3) {
        p.capture = 0;
        std::vector<unsigned char> pixels;
        bool read = contrastReadPixels(w, h, false, st, pixels);
        int changed = 0;
        if (read && w == p.moved.w && h == p.moved.h) {
            for (const auto& q : p.moved.glyphs) {
                const int x0 = std::max(0, int(std::floor((q.rect.Min.x - p.moved.displayPos.x) * p.moved.scale.x)));
                const int x1 = std::min(w, int(std::ceil((q.rect.Max.x - p.moved.displayPos.x) * p.moved.scale.x)));
                const int y0 = std::max(0, int(std::floor((q.rect.Min.y - p.moved.displayPos.y) * p.moved.scale.y)));
                const int y1 = std::min(h, int(std::ceil((q.rect.Max.y - p.moved.displayPos.y) * p.moved.scale.y)));
                for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
                    const auto* black = contrastPixel(p.moved.black, w, h, x, y);
                    const auto* white = contrastPixel(p.moved.white, w, h, x, y);
                    const auto* bg = contrastPixel(p.moved.background, w, h, x, y);
                    const auto* now = contrastPixel(pixels, w, h, x, y);
                    if (black && white && bg && now && std::abs(int(white[0]) - int(black[0])) < 8 &&
                        std::max({std::abs(int(now[0]) - int(bg[0])),
                                  std::abs(int(now[1]) - int(bg[1])),
                                  std::abs(int(now[2]) - int(bg[2]))}) >= 10)
                        ++changed;
                }
            }
        }
        const std::string path = p.dir + "/03_native_selection.png";
        const bool written = read && contrastWritePng(path, pixels, w, h);
        if (contrastCheck("native_selection_fill_visible", written && changed >= 20,
                          {{"non_glyph_pixels_changed", changed}, {"capture", path}})) {
            p.report["captures"].push_back(path);
            p.report["ok"] = true;
            p.done = true;
        }
    }
    if (p.done) {
        if (p.failed) {
            const std::string failure = p.dir + "/FAILED.png";
            if (writeBackbufferPng(failure.c_str(), w, h))
                p.report["captures"].push_back(failure);
        }
        p.report["seconds"] = pipingNow() - p.started;
        const std::string reportPath = p.dir + "/report.json";
        std::ofstream out(reportPath, std::ios::trunc);
        out << p.report.dump(2) << '\n';
        out.close();
        std::printf("text_contrast: report -> %s ok=%d\n", reportPath.c_str(),
                    int(p.report.value("ok", false)));
        std::fflush(stdout);
        swapScenarioFrame(st.win);
        done = true;
        if (p.failed || !out) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
        return true;
    }
    swapScenarioFrame(st.win);
    done = false;
    return true;
}
// Exercise real command-search and quick-settings gestures, then inspect the rendered section
// windows rather than merely checking the requested route value.
static struct SettingsRouteShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0, route = 0, scrollTicks = 0;
    double started = 0;
    const char* capture = nullptr;  // file name of the next frame's screenshot
    SceneShotInput input;
    nlohmann::json checks = nlohmann::json::array();
} g_settingsRoute;

void settingsRouteTick(AppState& st) {
    auto& p = g_settingsRoute;
    if (!p.init) {
        p.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        p.want = st.shot && mode && std::strcmp(mode, "settings_routes") == 0;
        if (!p.want) return;
        std::filesystem::create_directories("scratch/settings_routes_shots");
        p.started = pipingNow();
    }
    if (!p.want || p.done) return;
    ui::audit::observedItems();
    auto fail = [&](const char* name) {
        p.checks.push_back({{"name", name}, {"ok", false}, {"step", p.step},
                            {"route", p.route}, {"items", ui::audit::observedItems()},
                            {"windows", ui::audit::observedWindows()}});
        p.failed = p.done = true;
    };
    if (pipingNow() - p.started > 180.0) { fail("timeout"); return; }
    if (!st.workerStarted || st.frame < 5) return;
    if (p.settle > 0) { --p.settle; return; }
    auto next = [&](int step, int settle = 5) { p.step = step; p.settle = settle; };
    auto hasWindow = [](const char* fragment) {
        for (const auto& w : ui::audit::observedWindows())
            if (w.value("window", std::string()).find(fragment) != std::string::npos) return true;
        return false;
    };
    auto click = [&](const char* label, const char* window) {
        if (p.input.phase) return p.input.click(p.input.point);
        const auto* item = shotItem(label, true, window);
        if (!item) {
            if (shotItem(label, false, window)) {
                shotScrollTo(label, window, true);
            } else if (!window) {
                for (const auto& w : ui::audit::observedWindows()) {
                    if (w.value("window", std::string()).find("cp_settings") == std::string::npos ||
                        !w.value("wheel_enabled", false)) continue;
                    const auto& pos = w["wheel_point"];
                    auto& io = ImGui::GetIO();
                    io.AddMousePosEvent(pos[0].get<float>(), pos[1].get<float>());
                    if (p.scrollTicks++ % 4 == 1) io.AddMouseWheelEvent(0.0f, -1.0f);
                    break;
                }
            }
            return false;
        }
        return p.input.click(shotPoint(*item));
    };
    // Every AI tab and section route is reached through search: tabs, then sections inside tabs.
    static const char* queries[] = {"Session knobs", "Model roles", "Role prompts",
        "Skill editor", "Rule triggers", "Artifact validity", "Tool families", "Prompt assembly",
        "Task list preference", "Harness organization", "Vision routing", "Compaction",
        "Project memory", "Auto-Learn", "LSP", "Max subagent nesting", "Maintenance",
        "Developer", "AI provider"};
    static const char* windows[] = {"##ai_harness_session", "##ai_basic_models", "##roleeditor",
        "##set_skill_list", "##set_trig_list", "##bench_artifact",
        "##ai_tools_global", "##ai_dev_preview",
        "##ai_harness_session", "##ai_harness_org", "##ai_vision_routing", "##ai_compaction",
        "##ai_memory", "##ai_memory", "##tab_coding", "##ai_subagent_limits", "##gen_system",
        "##tab_developer", "##tab_providers"};
    static_assert(sizeof(queries) == sizeof(windows), "one expected window per search query");
    switch (p.step) {
    case 0:
        st.showAIPanel = true;
        st.settings.copilotCollapsed = false;
        st.showAISettingsOverlay = true;
        next(1, 12);
        break;
    case 1:
        if (click("Prompts##q_open_prompts", nullptr)) next(2);
        break;
    case 2:
        if (!hasWindow("##roleeditor") || st.showAISettingsOverlay) {
            fail("quick_prompts_opens_prompt_editor"); return;
        }
        p.checks.push_back({{"name", "quick_prompts_opens_prompt_editor"}, {"ok", true}});
        next(3);
        break;
    case 3:
        if (p.route == static_cast<int>(sizeof(queries) / sizeof(queries[0]))) { next(7); break; }
        st.showCommandSearch = true;
        next(4);
        break;
    case 4:
        ImGui::GetIO().AddInputCharactersUTF8(queries[p.route]);
        next(5);
        break;
    case 5:
        // Exercise both search activation paths.
        if (p.route % 2 == 0) {
            if (p.input.key(ImGuiKey_Enter)) next(6, 15);
        } else if (click("##row", "CommandSearch")) {
            next(6, 15);
        }
        break;
    case 6:
        if (st.showCommandSearch || !hasWindow(windows[p.route])) {
            fail(queries[p.route]); return;
        }
        p.checks.push_back({{"name", queries[p.route]}, {"ok", true},
                            {"activation", p.route % 2 == 0 ? "enter" : "click"},
                            {"section_window", windows[p.route]}});
        ++p.route;
        next(3);
        break;
    // A command on many ribbon tabs is listed once, under its full name too.
    case 7:
        if (!st.docMirror.hasDoc()) { ui::createNewDoc(st, 0); next(7, 15); break; }
        st.openSettings = false;
        st.showCommandSearch = true;
        next(8);
        break;
    case 8:
        ImGui::GetIO().AddInputCharactersUTF8("reference plane");
        next(9);
        break;
    case 9: {
        int rows = 0;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("label", std::string()) == "##row" &&
                item.value("window", std::string()).find("CommandSearch") != std::string::npos)
                ++rows;
        if (rows != 1) { fail("search_lists_a_command_once"); return; }
        p.checks.push_back({{"name", "search_lists_a_command_once"}, {"ok", true}});
        p.capture = "search_command.png";
        next(10);
        break;
    }
    case 10:
        if (p.input.key(ImGuiKey_Escape)) next(11);
        break;
    // Down then Enter runs the second result: Equations, then Design Table.
    case 11:
        st.showCommandSearch = true;
        next(12);
        break;
    case 12:
        ImGui::GetIO().AddInputCharactersUTF8("file view");
        next(13);
        break;
    case 13:
        if (p.input.key(ImGuiKey_DownArrow)) { p.capture = "search_actions.png"; next(14); }
        break;
    case 14:
        if (p.input.key(ImGuiKey_Enter)) next(15);
        break;
    case 15:
        if (st.showCommandSearch || st.showEquations || !st.showDesignTablePanel) {
            fail("search_arrow_keys_choose_a_result"); return;
        }
        p.checks.push_back({{"name", "search_arrow_keys_choose_a_result"}, {"ok", true}});
        st.showDesignTablePanel = false;
        st.showCommandSearch = true;
        next(16);
        break;
    // Outside a sketch, Exit Sketch is refused with the reason and the window stays open.
    case 16:
        ImGui::GetIO().AddInputCharactersUTF8("exit sketch");
        next(17);
        break;
    case 17:
        if (p.input.key(ImGuiKey_Enter)) next(18);
        break;
    case 18:
        if (!st.showCommandSearch || !shotItem("Start a 2D sketch first.", true, "CommandSearch")) {
            fail("search_explains_an_unavailable_command"); return;
        }
        p.checks.push_back({{"name", "search_explains_an_unavailable_command"}, {"ok", true}});
        p.done = true;
        break;
    }
}

bool settingsRouteEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& p = g_settingsRoute;
    if (!p.want) return false;
    ++st.frame;
    if (p.capture) {
        const std::string path = std::string("scratch/settings_routes_shots/") + p.capture;
        writeBackbufferPng(path.c_str(), dw, dh, nullptr);
        p.capture = nullptr;
    }
    if (p.done)
        writeBackbufferPng("scratch/settings_routes_shots/final.png", dw, dh, screenshotPath);
    std::ofstream out("scratch/settings_routes_shots/report.json", std::ios::trunc);
    out << nlohmann::json({{"ok", p.done && !p.failed}, {"checks", p.checks}}).dump(2) << '\n';
    out.close();
    swapScenarioFrame(st.win);
    done = p.done;
    if (!out || (p.done && p.failed)) {
        core::framestats::flushReport();
        std::fflush(nullptr);
        std::_Exit(EXIT_FAILURE);
    }
    return true;
}
// Exercises persisted model assignments with an isolated APPDATA and the real picker/RPC.
static struct ModelSettingsShot {
    bool init = false, want = false, done = false, failed = false;
    bool queryPending = false, queryReady = false, noProviders = false;
    int step = 0, settle = 0, popupAttempts = 0, scrollTicks = 0;
    double started = 0, reloadAt = 0;
    SceneShotInput input;
    nlohmann::json reply, checks = nlohmann::json::array(), baseline,
                   captures = nlohmann::json::array();
    std::filesystem::path lockPath;
    std::filesystem::perms lockPermissions = std::filesystem::perms::unknown;
    bool lockRestricted = false;
    std::string capture;
} g_modelSettings;

static bool modelSettingsRestoreLock() {
    auto& p = g_modelSettings;
    if (!p.lockRestricted) return true;
    std::error_code ec;
    std::filesystem::permissions(p.lockPath, p.lockPermissions,
                                 std::filesystem::perm_options::replace, ec);
    if (!ec) p.lockRestricted = false;
    return !ec;
}

static bool modelSettingsRestrictLock(std::string& error) {
    auto& p = g_modelSettings;
    namespace fs = std::filesystem;
    const fs::path root = fs::absolute("scratch/model_settings_private").lexically_normal();
    const fs::path config = root / "Chudware" / "config.json";
    const fs::path lock = root / "Chudware" / "config.json.lock";
    std::error_code ec;
    if (p.lockRestricted || fs::canonical(root, ec) != root || ec) {
        error = "Private APPDATA must be a real, non-symlink directory.";
        return false;
    }
    const auto configStatus = fs::symlink_status(config, ec);
    if (ec || !fs::is_regular_file(configStatus) || fs::canonical(config, ec) != config || ec) {
        error = "Private config.json is missing or is not a regular, non-symlink file.";
        return false;
    }
    const auto lockStatus = fs::symlink_status(lock, ec);
    if (ec || !fs::is_regular_file(lockStatus) || fs::canonical(lock, ec) != lock || ec ||
        (lockStatus.permissions() & fs::perms::owner_write) == fs::perms::none) {
        error = "Private config lock is missing, not writable, or not a regular non-symlink file.";
        return false;
    }
    if (!flushConfigWrites()) {
        error = "Could not flush private GUI config writes before restricting the lock.";
        return false;
    }
    p.lockPath = lock;
    p.lockPermissions = lockStatus.permissions();
    fs::permissions(lock, fs::perms::owner_write | fs::perms::group_write |
                           fs::perms::others_write, fs::perm_options::remove, ec);
    if (ec) { error = ec.message(); return false; }
    p.lockRestricted = true;
    // Privileged users or ACLs can bypass mode bits; refuse rather than claim a failure was tested.
    std::fstream probe(lock, std::ios::in | std::ios::out | std::ios::app);
    if (probe.is_open()) {
        probe.close();
        error = "Private config lock remains writable despite the permission restriction.";
        modelSettingsRestoreLock();
        return false;
    }
    return true;
}

void modelSettingsTick(AppState& st) {
    auto& p = g_modelSettings;
    if (!p.init) {
        p.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        p.want = st.shot && mode && std::strcmp(mode, "model_settings") == 0;
        if (!p.want) return;
        std::filesystem::create_directories("scratch/model_settings_shots");
        p.started = pipingNow();
        const char* data = std::getenv("APPDATA");
        const auto expected = std::filesystem::absolute("scratch/model_settings_private").lexically_normal();
        if (!data || std::filesystem::path(data).lexically_normal() != expected) {
            p.checks.push_back({{"name", "isolated_appdata_required"}, {"ok", false},
                                {"expected", expected.string()}});
            p.failed = p.done = true;
            return;
        }
        std::error_code pathError;
        const auto scratch = expected.parent_path();
        if (std::filesystem::canonical(scratch, pathError) != scratch || pathError) {
            p.checks.push_back({{"name", "private_scratch_must_not_be_symlinked"}, {"ok", false}});
            p.failed = p.done = true;
            return;
        }
        std::filesystem::create_directories(expected, pathError);
        const auto privateConfig = expected / "Chudware" / "config.json";
        const auto privateLock = expected / "Chudware" / "config.json.lock";
        if (pathError || std::filesystem::canonical(expected, pathError) != expected || pathError ||
            std::filesystem::weakly_canonical(privateConfig, pathError) != privateConfig || pathError ||
            std::filesystem::weakly_canonical(privateLock, pathError) != privateLock || pathError) {
            p.checks.push_back({{"name", "private_config_must_not_be_symlinked"}, {"ok", false}});
            p.failed = p.done = true;
            return;
        }
        const char* sessions = std::getenv("CHUDWARE_SESSIONS_DIR");
        const char* daemon = std::getenv("CHUDWARE_ENGINE_DAEMON");
        if (!sessions || std::filesystem::path(sessions).lexically_normal() != expected / "sessions" ||
            !daemon || std::strcmp(daemon, "0") != 0) {
            p.checks.push_back({{"name", "isolated_sessions_and_daemon_required"}, {"ok", false}});
            p.failed = p.done = true;
            return;
        }
        if (std::getenv("CHUDWARE_THEME")) {
            p.checks.push_back({{"name", "theme_override_must_be_unset"}, {"ok", false}});
            p.failed = p.done = true;
            return;
        }
        // Test metadata is intentionally synthetic; it tests routing and filtering,
        // not whether any model exists or a real account can use it.
        std::vector<ui::BridgeModelMeta> models;
        auto addFixture = [&](const char* provider, const char* id, const char* name,
                              std::vector<std::string> efforts, bool vision) {
            ui::BridgeModelMeta m;
            m.provider = provider; m.id = id; m.name = name;
            m.reasoningEffortsKnown = true; m.reasoningEfforts = std::move(efforts);
            m.visionKnown = true; m.vision = vision;
            models.push_back(std::move(m));
        };
        addFixture("openai-codex", "fixture-terra", "Fixture Terra", {"low", "high"}, false);
        addFixture("openai-codex", "fixture-sol", "Fixture Sol", {"off", "minimal", "xhigh"}, true);
        addFixture("anthropic", "fixture-claude", "Fixture Claude", {"low", "medium"}, true);
        addFixture("zenmux", "fixture-zenmux", "Fixture ZenMux", {}, false);
        addFixture("google", "fixture-disabled", "Fixture Disabled", {}, false);
        // Extra synthetic entries exercise a scrollable catalog without asserting real availability.
        for (int i = 0; i < 16; ++i) {
            const std::string id = "fixture-scroll-" + std::to_string(i);
            const std::string name = "Fixture scroll " + std::to_string(i);
            addFixture("openai-codex", id.c_str(), name.c_str(), {}, false);
        }
        ui::setModelSettingsScenarioCatalog(st, std::move(models));
        st.settings.showAdvanced = false;
        st.settings.composerFollowRoles = true;
    }
    if (!p.want || p.done) return;
    ui::audit::observedItems();
    auto check = [&](const char* name, bool ok, const nlohmann::json& evidence) {
        p.checks.push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
        if (!ok) {
            if (!modelSettingsRestoreLock())
                p.checks.push_back({{"name", "restore_private_lock_permissions"}, {"ok", false},
                                    {"path", p.lockPath.string()}});
            p.failed = p.done = true;
            p.capture = "scratch/model_settings_shots/failed.png";
        }
        return ok;
    };
    if (pipingNow() - p.started > 180.0) {
        check("timeout", false, {{"step", p.step}, {"items", ui::audit::observedItems()}});
        return;
    }
    if (!st.workerStarted || st.frame < 5 || !p.capture.empty()) return;
    // These are synthetic rows, not a claim about provider credentials or entitlement.
    st.signedInBridgeProviders.clear();
    if (!p.noProviders) {
        st.signedInBridgeProviders.insert("openai-codex");
        st.signedInBridgeProviders.insert("anthropic");
    }
    st.signedInBridgeProviders.insert("google");
    st.settings.disabledProviders.insert("google");
    if (p.settle > 0) { --p.settle; return; }
    auto next = [&](int step, int settle = 8) { p.step = step; p.settle = settle; };
    auto click = [&](const char* label, const char* window = nullptr) {
        if (p.input.phase) return p.input.click(p.input.point);
        const auto* item = shotItem(label, true, window);
        if (!item) { shotScrollTo(label, window, true); return false; }
        return p.input.click(shotPoint(*item));
    };
    auto byIndex = [&](const char* native, int index) -> const nlohmann::json* {
        for (const auto& item : ui::audit::observedItems()) {
            if (item.value("window", std::string()).find("##ai_basic_models") == std::string::npos ||
                item.value("native_label", std::string()) != native || !item.value("enabled", false)) continue;
            if (index-- == 0) return &item;
        }
        return nullptr;
    };
    auto clickIndex = [&](const char* native, int index, const char* seek) {
        if (p.input.phase) return p.input.click(p.input.point);
        const auto* item = byIndex(native, index);
        if (!item || !item->value("visible", false)) {
            shotScrollTo(item ? native : seek, "##ai_basic_models", true, item); return false;
        }
        return p.input.click(shotPoint(*item));
    };
    auto clickNative = [&](const char* native, const char* window, const char* seek) {
        if (p.input.phase) return p.input.click(p.input.point);
        const nlohmann::json* target = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("window", std::string()).find(window) != std::string::npos &&
                item.value("native_label", std::string()) == native && item.value("enabled", false)) {
                target = &item; break;
            }
        if (!target || !target->value("visible", false)) {
            shotScrollTo(target ? native : seek, window, true, target); return false;
        }
        return p.input.click(shotPoint(*target));
    };
    auto query = [&](const char* method = "ai_roles_get", nlohmann::json args = nlohmann::json::object()) {
        if (p.queryPending || p.queryReady) return;
        p.queryPending = true;
        st.rpc.call(method, args, [](const core::RpcResult& r) {
            auto& q = g_modelSettings;
            q.reply = r.ok ? r.result : nlohmann::json{{"rpc_error", r.err}};
            q.queryPending = false;
            q.queryReady = true;
        });
    };
    auto draftVisible = [&]() {
        return shotItem("Unsaved model assignment. Retry or discard this change.", false,
                        "##ai_basic_models") &&
               shotItem("Retry save", false, "##ai_basic_models") &&
               shotItem("Discard change", false, "##ai_basic_models");
    };
    auto draftPresent = [&]() {
        return shotItem("Unsaved model assignment. Retry or discard this change.", false,
                        "##ai_basic_models") ||
               shotItem("Saving model assignment...", false, "##ai_basic_models");
    };
    auto fullyVisible = [](const nlohmann::json* item) {
        if (!item || !item->value("visible", false)) return false;
        const auto& rect = (*item)["full_rect"];
        const auto& clip = (*item)["clip"];
        return rect[0].get<float>() >= clip[0].get<float>() - 1.0f &&
               rect[1].get<float>() >= clip[1].get<float>() - 1.0f &&
               rect[2].get<float>() <= clip[2].get<float>() + 1.0f &&
               rect[3].get<float>() <= clip[3].get<float>() + 1.0f;
    };
    auto frameDraft = [&]() {
        const char* status = "Unsaved model assignment. Retry or discard this change.";
        const auto* draft = shotItem(status, false, "##ai_basic_models");
        const auto* retry = shotItem("Retry save", false, "##ai_basic_models");
        const auto* discard = shotItem("Discard change", false, "##ai_basic_models");
        if (!draft) return false;  // The save may still be in flight.
        if (fullyVisible(draft) && fullyVisible(retry) && fullyVisible(discard)) return true;
        shotScrollTo(status, "##ai_basic_models", true, draft);
        return false;
    };
    auto verticallyOrdered = [](const nlohmann::json* upper, const nlohmann::json* lower) {
        return upper && lower && (*upper)["full_rect"][3].get<float>() <=
                                 (*lower)["full_rect"][1].get<float>() + 1.0f;
    };
    auto popupStatus = []() -> const nlohmann::json* {
        for (const auto& item : ui::audit::observedItems()) {
            const auto window = item.value("window", std::string());
            if (item.value("text_only", false) &&
                window.find("##Combo") != std::string::npos &&
                window.find("##model_results") == std::string::npos)
                return &item;
        }
        return nullptr;
    };
    const char* terra = "openai-codex \xc2\xb7 Fixture Terra";
    const char* sol = "openai-codex \xc2\xb7 Fixture Sol";
    const char* claude = "anthropic \xc2\xb7 Fixture Claude";
    switch (p.step) {
    case 0:
        // Seed only isolated synthetic assignments; no model, provider or session is invoked.
        query("ai_roles_set", {
            {"advanced_overrides", true},
            {"chat_assignment", {{"mode", "fixed"}, {"provider", "openai-codex"}, {"model", "fixture-terra"}}},
            {"model_sizes", {{"small", {{"mode", "fixed"}, {"provider", "missing-provider"}, {"model", "missing-model"}}},
                             {"medium", {{"mode", "default"}}}, {"large", {{"mode", "default"}}}}},
            {"roles", {{"advisor", {{"mode", "fixed"}, {"provider", "openai-codex"}, {"model", "fixture-terra"}, {"thinking", "max"}}},
                       {"task", {{"mode", "fixed"}, {"provider", "anthropic"}, {"model", "fixture-claude"}, {"thinking", "medium"}}}}}
        });
        if (!p.queryReady) break;
        if (!check("fixture_assignments_seeded", p.reply.value("ok", false), p.reply)) return;
        p.baseline = p.reply; p.queryReady = false;
        st.showCommandSearch = true; next(1); break;
    case 1:
        ImGui::GetIO().AddInputCharactersUTF8("Model roles");
        next(2); break;
    case 2:
        if (p.input.key(ImGuiKey_Enter)) next(3, 30);
        break;
    case 3: {
        // Basic is the starting disclosure (a search jump to the Models tab leaves it alone);
        // if anything turned Advanced on, turn it off with the real checkbox before checking Basic.
        if (st.settings.showAdvanced || p.input.phase) {
            if (click("##kit_check", "##settings_nav")) next(3, 8);
            break;
        }
        const auto* chat = byIndex("##role_pick", 0);
        const auto* small = byIndex("##role_pick", 1);
        const auto* medium = byIndex("##role_pick", 2);
        const auto* large = byIndex("##role_pick", 3);
        if (!chat || !small || !medium || !large) break;
        if (!check("basic_chat_and_three_sizes", !st.settings.showAdvanced &&
                   shotItem("Chat model", false, "##ai_basic_models") &&
                   shotItem("Small", false, "##ai_basic_models") &&
                   shotItem("Medium", false, "##ai_basic_models") &&
                   shotItem("Large", false, "##ai_basic_models"),
                   {{"chat", *chat}, {"small", *small}, {"medium", *medium}, {"large", *large},
                    {"advanced", st.settings.showAdvanced}, {"items", ui::audit::observedItems()}})) return;
        if (!check("unavailable_exact_saved_identity_visible",
                   small->value("label", std::string()).find("missing-provider") != std::string::npos &&
                   small->value("label", std::string()).find("missing-model") != std::string::npos &&
                   small->value("label", std::string()).find("unavailable") != std::string::npos,
                   *small)) return;
        ui::applyTheme(ui::Theme::Dark, st.scale); st.settings.theme = "dark";
        p.capture = "scratch/model_settings_shots/01_basic_dark.png"; next(4); break;
    }
    case 4:
        ui::applyTheme(ui::Theme::Light, st.scale); st.settings.theme = "light";
        p.capture = "scratch/model_settings_shots/02_basic_light.png"; next(5); break;
    case 5:
        if (clickIndex("##role_pick", 3, "Large")) next(6);
        break;
    case 6: {
        const auto* filter = shotItem("##role_filt", false, "##Combo");
        const auto* fallback = shotItem("Use chat model", false, "##Combo");
        const auto* first = shotItem(terra, false, "##Combo");
        const auto* second = shotItem(sol, false, "##Combo");
        if (!check("picker_rows_and_filter_fit_without_overlap",
                   fullyVisible(filter) && fullyVisible(fallback) && fullyVisible(first) &&
                   fullyVisible(second) && verticallyOrdered(filter, fallback) &&
                   verticallyOrdered(fallback, first) && verticallyOrdered(first, second) &&
                   (*first)["full_rect"][3].get<float>() - (*first)["full_rect"][1].get<float>() >=
                       ImGui::GetFrameHeight() - 1.0f,
                   {{"filter", filter ? *filter : nlohmann::json()},
                    {"fallback", fallback ? *fallback : nlohmann::json()},
                    {"first", first ? *first : nlohmann::json()},
                    {"second", second ? *second : nlohmann::json()}})) return;
        if (!check("only_fixture_available_models_in_picker",
                   first && second && shotItem(claude, false, "##Combo") &&
                   !shotItem("zenmux \xc2\xb7 Fixture ZenMux", false, "##Combo") &&
                   !shotItem("google \xc2\xb7 Fixture Disabled", false, "##Combo"),
                   {{"items", ui::audit::observedItems()}})) return;
        p.capture = "scratch/model_settings_shots/03_picker.png"; next(600); break;
    }
    case 600: {
        const nlohmann::json* list = nullptr;
        for (const auto& window : ui::audit::observedWindows()) {
            const auto name = window.value("window", std::string());
            if (name.find("##Combo") != std::string::npos &&
                name.find("##model_results") != std::string::npos) {
                list = &window; break;
            }
        }
        if (!check("large_catalog_has_bounded_scroll", list &&
                   list->value("scroll_max_y", 0.0f) > 0.0f,
                   {{"list", list ? *list : nlohmann::json()}})) return;
        if (list->value("scroll_y", 0.0f) > 1.0f) {
            if (!check("filter_remains_visible_after_list_scroll",
                       fullyVisible(shotItem("##role_filt", false, "##Combo")), *list)) return;
            p.capture = "scratch/model_settings_shots/03_picker_scrolled.png"; next(7); break;
        }
        const auto& point = (*list)["wheel_point"];
        ImGui::GetIO().AddMousePosEvent(point[0].get<float>(), point[1].get<float>());
        if (p.scrollTicks++ % 4 == 1) ImGui::GetIO().AddMouseWheelEvent(0.0f, -1.0f);
        break;
    }
    case 7:
        if (click("##role_filt", "##Combo")) {
            ImGui::GetIO().AddInputCharactersUTF8("no-such-fixture");
            next(701);
        }
        break;
    case 701: {
        const auto* filter = shotItem("##role_filt", false, "##Combo");
        const auto* status = popupStatus();
        if (!check("empty_filter_status_fits_popup",
                   !shotItem(sol, false, "##Combo") && !shotItem(terra, false, "##Combo") &&
                   fullyVisible(filter) && fullyVisible(status) && verticallyOrdered(filter, status),
                   {{"filter", filter ? *filter : nlohmann::json()},
                    {"status", status ? *status : nlohmann::json()}})) return;
        p.capture = "scratch/model_settings_shots/03_picker_empty.png"; next(702); break;
    }
    case 702:
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
        if (p.input.key(ImGuiKey_A)) {
            ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
            ImGui::GetIO().AddInputCharactersUTF8("Sol");
            next(8);
        }
        break;
    case 8:
        if (!check("catalog_search_filters_actual_rows",
                   shotItem(sol, false, "##Combo") &&
                   !shotItem(terra, false, "##Combo") && !shotItem(claude, false, "##Combo"),
                   {{"items", ui::audit::observedItems()}})) return;
        next(801); break;
    case 801:
        if (p.input.key(ImGuiKey_DownArrow)) next(802);
        break;
    case 802:
        if (p.input.key(ImGuiKey_Enter)) next(9, 25);
        break;
    case 9:
        query();
        if (!p.queryReady) break;
        if (!check("large_change_preserves_explicit_chat",
                   p.reply.value("ok", false) &&
                   p.reply.value("chat_assignment", nlohmann::json::object()) == p.baseline["chat_assignment"] &&
                   p.reply.value("model_sizes", nlohmann::json::object()).value("large", nlohmann::json::object())
                       .value("model", std::string()) == "fixture-sol" &&
                   p.reply["model_sizes"]["small"] == p.baseline["model_sizes"]["small"], p.reply)) return;
        p.baseline = p.reply; p.queryReady = false; next(10); break;
    case 10:
        if (click("Advanced overrides", "##ai_basic_models")) next(11);
        break;
    case 11: {
        query();
        if (!p.queryReady) break;
        if (!check("expansion_does_not_change_routing",
                   p.reply.value("chat_assignment", nlohmann::json::object()) == p.baseline["chat_assignment"] &&
                   p.reply.value("model_sizes", nlohmann::json::object()) == p.baseline["model_sizes"] &&
                   p.reply.value("roles", nlohmann::json::object()) == p.baseline["roles"] &&
                   p.reply.value("active_role_overrides", nlohmann::json::array()) == p.baseline["active_role_overrides"],
                   p.reply)) return;
        p.queryReady = false;
        next(110, 0); break;
    }
    case 110: {
        // The settings poll can temporarily disable controls while the RPC settles;
        // disabled items still provide evidence of the rendered saved value.
        const auto effort = p.baseline["roles"]["advisor"].value("thinking", std::string());
        const nlohmann::json* advisorEffort = nullptr;
        for (const auto& item : ui::audit::observedItems()) {
            if (item.value("window", std::string()).find("##ai_basic_models") != std::string::npos &&
                item.value("native_label", std::string()) == "##role_think") {
                advisorEffort = &item;
                break;
            }
        }
        // At larger UI scales the expanded role grid starts below the viewport. Scroll the
        // real Settings body until the entire control is visible before checking or capturing it.
        if (!fullyVisible(advisorEffort)) {
            shotScrollTo(advisorEffort ? "##role_think" : "Advisor", "##ai_basic_models",
                         true, advisorEffort);
            break;
        }
        if (!check("saved_effort_rendered",
                   !effort.empty() && fullyVisible(advisorEffort) &&
                   advisorEffort->value("label", std::string()).compare(0, effort.size(), effort) == 0,
                   {{"saved_effort", effort},
                    {"control", advisorEffort ? *advisorEffort : nlohmann::json()}})) return;
        p.capture = "scratch/model_settings_shots/04_advanced_unsupported.png"; next(12); break;
    }
    case 12:
        if (clickIndex("##role_think", 0, "Advisor")) next(13);
        break;
    case 13:
        if (!check("terra_exact_effort_ladder", shotItem("Runtime default", false, "##Combo") &&
                   shotItem("low", false, "##Combo") && shotItem("high", false, "##Combo") &&
                   !shotItem("minimal", false, "##Combo") && !shotItem("xhigh", false, "##Combo") &&
                   !shotItem("max", false, "##Combo"),
                   {{"items", ui::audit::observedItems()}})) return;
        p.capture = "scratch/model_settings_shots/05_terra_efforts.png"; next(14); break;
    case 14:
        if (p.input.key(ImGuiKey_Escape)) next(15);
        break;
    case 15:
        if (clickIndex("##role_pick", 4, "Advisor")) next(16);
        break;
    case 16:
        // A completed mouse gesture does not guarantee that ImGui opened the popup.
        // Reacquire the real picker if the previous popup was still closing, and
        // bound the retries so a broken transition remains an observable failure.
        if (!p.input.phase && !shotItem("##role_filt", false, "##Combo")) {
            if (++p.popupAttempts > 3) {
                check("advisor_picker_opened", false, {{"items", ui::audit::observedItems()}});
                return;
            }
            next(15);
            break;
        }
        {
            // A per-role override offers tiers first and never "follow the chat model".
            static bool tiersChecked = false;
            if (!tiersChecked && !p.input.phase) {
                tiersChecked = true;
                if (!check("override_picker_offers_tiers_not_chat_model",
                           shotItem("Small tier", false, "##Combo") &&
                           shotItem("Medium tier", false, "##Combo") &&
                           shotItem("Large tier", false, "##Combo") &&
                           !shotItem("Use chat model", false, "##Combo"),
                           {{"items", ui::audit::observedItems()}})) return;
            }
        }
        if (click(sol, "##Combo")) { p.popupAttempts = 0; next(17, 25); }
        break;
    case 17:
        query();
        if (!p.queryReady) break;
        if (!check("single_override_preserves_unrelated_routes",
                   p.reply.value("roles", nlohmann::json::object()).value("advisor", nlohmann::json::object())
                       .value("model", std::string()) == "fixture-sol" &&
                   p.reply["roles"]["advisor"].value("thinking", std::string()) == "max" &&
                   p.reply["roles"]["task"] == p.baseline["roles"]["task"] &&
                   p.reply["model_sizes"] == p.baseline["model_sizes"] &&
                   p.reply["chat_assignment"] == p.baseline["chat_assignment"], p.reply)) return;
        p.baseline = p.reply; p.queryReady = false; next(18); break;
    case 18:
        if (clickIndex("##role_think", 0, "Advisor")) next(19);
        break;
    case 19:
        if (!check("sol_exact_effort_ladder", shotItem("Runtime default", false, "##Combo") &&
                   shotItem("off", false, "##Combo") && shotItem("minimal", false, "##Combo") &&
                   shotItem("xhigh", false, "##Combo") && !shotItem("low", false, "##Combo") &&
                   !shotItem("high", false, "##Combo") && !shotItem("max", false, "##Combo"),
                   {{"items", ui::audit::observedItems()}})) return;
        p.capture = "scratch/model_settings_shots/06_sol_efforts.png"; next(20); break;
    case 20:
        if (click("xhigh", "##Combo")) next(200, 25);
        break;
    case 200:
        query();
        if (!p.queryReady) break;
        if (!check("effort_choice_preserves_exact_model_and_other_assignments",
                   p.reply["roles"]["advisor"].value("provider", std::string()) == "openai-codex" &&
                   p.reply["roles"]["advisor"].value("model", std::string()) == "fixture-sol" &&
                   p.reply["roles"]["advisor"].value("thinking", std::string()) == "xhigh" &&
                   p.reply["roles"]["task"] == p.baseline["roles"]["task"] &&
                   p.reply["model_sizes"] == p.baseline["model_sizes"] &&
                   p.reply["chat_assignment"] == p.baseline["chat_assignment"], p.reply)) return;
        p.baseline = p.reply; p.queryReady = false; next(21); break;
    case 21:
        if (click("Advanced overrides", "##ai_basic_models")) next(220);
        break;
    case 220:
        if (click("##kit_check", "##settings_nav")) next(221);
        break;
    case 221:
        query();
        if (!p.queryReady) break;
        if (!check("advanced_disclosure_preserves_assignments",
                   st.settings.showAdvanced &&
                   p.reply["assignment_mode"] == p.baseline["assignment_mode"] &&
                   p.reply["chat_assignment"] == p.baseline["chat_assignment"] &&
                   p.reply["model_sizes"] == p.baseline["model_sizes"] &&
                   p.reply["roles"] == p.baseline["roles"] &&
                   p.reply["active_role_overrides"] == p.baseline["active_role_overrides"], p.reply)) return;
        p.queryReady = false;
        p.capture = "scratch/model_settings_shots/06_advanced_disclosure.png"; next(222); break;
    case 222:
        if (click("##kit_check", "##settings_nav")) next(223);
        break;
    case 223:
        query();
        if (!p.queryReady) break;
        if (!check("basic_disclosure_restores_same_assignments",
                   !st.settings.showAdvanced &&
                   p.reply["assignment_mode"] == p.baseline["assignment_mode"] &&
                   p.reply["chat_assignment"] == p.baseline["chat_assignment"] &&
                   p.reply["model_sizes"] == p.baseline["model_sizes"] &&
                   p.reply["roles"] == p.baseline["roles"] &&
                   p.reply["active_role_overrides"] == p.baseline["active_role_overrides"], p.reply)) return;
        p.queryReady = false; p.noProviders = true; next(224, 20); break;
    case 224: {
        const auto* large = byIndex("##role_pick", 3);
        if (!large) break;
        query();
        if (!p.queryReady) break;
        if (!check("signout_preserves_unavailable_identity",
                   large->value("label", std::string()).find("fixture-sol") != std::string::npos &&
                   large->value("label", std::string()).find("unavailable") != std::string::npos &&
                   p.reply["model_sizes"] == p.baseline["model_sizes"] &&
                   p.reply["roles"] == p.baseline["roles"], {{"picker", *large}, {"response", p.reply}})) return;
        p.queryReady = false; next(225); break;
    }
    case 225:
        if (clickIndex("##role_pick", 3, "Large")) next(226);
        break;
    case 226: {
        const auto* filter = shotItem("##role_filt", false, "##Combo");
        const auto* fallback = shotItem("Use chat model", false, "##Combo");
        const auto* status = popupStatus();
        const auto* manage = shotItem("Manage providers", false, "##Combo");
        if (!check("one_row_popup_has_visible_filter_status_and_navigation",
                   fullyVisible(filter) && fullyVisible(fallback) && fullyVisible(status) &&
                   fullyVisible(manage) && verticallyOrdered(filter, fallback) &&
                   verticallyOrdered(fallback, status) && verticallyOrdered(status, manage) &&
                   !shotItem(terra, false, "##Combo") && !shotItem(sol, false, "##Combo") &&
                   !shotItem(claude, false, "##Combo"),
                   {{"filter", filter ? *filter : nlohmann::json()},
                    {"fallback", fallback ? *fallback : nlohmann::json()},
                    {"status", status ? *status : nlohmann::json()},
                    {"manage", manage ? *manage : nlohmann::json()}})) return;
        p.capture = "scratch/model_settings_shots/06_one_row_popup.png"; next(227); break;
    }
    case 227:
        if (click("Manage providers", "##Combo")) next(228);
        break;
    case 228: {
        bool providerWindow = false;
        for (const auto& window : ui::audit::observedWindows())
            if (window.value("window", std::string()).find("##tab_providers") != std::string::npos)
                providerWindow = true;
        if (!check("empty_picker_opens_provider_settings", providerWindow,
                   {{"windows", ui::audit::observedWindows()}})) return;
        p.noProviders = false;
        st.showCommandSearch = true; next(229); break;
    }
    case 229:
        ImGui::GetIO().AddInputCharactersUTF8("Model roles");
        next(230); break;
    case 230:
        if (p.input.key(ImGuiKey_Enter)) next(231, 30);
        break;
    case 231: {
        if (st.settings.showAdvanced || p.input.phase) {
            if (click("##kit_check", "##settings_nav")) next(231);
            break;
        }
        const auto* large = byIndex("##role_pick", 3);
        if (!large) break;
        query();
        if (!p.queryReady) break;
        if (!check("return_to_models_retains_exact_assignments",
                   large->value("label", std::string()) == sol &&
                   p.reply["model_sizes"] == p.baseline["model_sizes"] &&
                   p.reply["roles"] == p.baseline["roles"] &&
                   p.reply["chat_assignment"] == p.baseline["chat_assignment"],
                   {{"picker", *large}, {"response", p.reply}})) return;
        p.queryReady = false; next(22); break;
    }
    case 22: {
        std::string error;
        const bool restricted = modelSettingsRestrictLock(error);
        if (!check("restrict_private_config_lock", restricted, {{"error", error}})) return;
        next(23); break;
    }
    case 23:
        if (clickIndex("##role_pick", 3, "Large")) next(24);
        break;
    case 24:
        if (!p.input.phase && !shotItem("##role_filt", false, "##Combo")) {
            if (++p.popupAttempts > 3) {
                check("large_picker_opened", false, {{"items", ui::audit::observedItems()}});
                return;
            }
            next(23);
            break;
        }
        if (click(claude, "##Combo")) { p.popupAttempts = 0; next(25, 25); }
        break;
    case 25: {
        if (!frameDraft()) break;
        const auto* draft = shotItem("Unsaved model assignment. Retry or discard this change.",
                                     false, "##ai_basic_models");
        const nlohmann::json* error = nullptr;
        for (const auto& item : ui::audit::observedItems()) {
            if (item.value("window", std::string()).find("##ai_basic_models") == std::string::npos ||
                !item.value("text_only", false)) continue;
            const float bottom = item["full_rect"][3].get<float>();
            const float statusTop = (*draft)["full_rect"][1].get<float>();
            if (bottom <= statusTop + 1.0f &&
                statusTop - bottom <= 2.0f * ImGui::GetTextLineHeightWithSpacing()) {
                error = &item; break;
            }
        }
        if (error && !fullyVisible(error)) {
            shotScrollTo("Unsaved model assignment. Retry or discard this change.",
                         "##ai_basic_models", true, draft);
            break;
        }
        if (!check("failed_save_exposes_error_and_controls", fullyVisible(error) && draftVisible(),
                   {{"error", error ? *error : nlohmann::json()}, {"draft", *draft}})) return;
        p.capture = "scratch/model_settings_shots/07_unsaved_error.png"; next(250); break;
    }
    case 250: {
        const nlohmann::json* pending = nullptr;
        for (const auto& item : ui::audit::observedItems()) {
            if (item.value("window", std::string()).find("##ai_basic_models") != std::string::npos &&
                item.value("native_label", std::string()) == "##role_pick" &&
                item.value("label", std::string()) == claude) {
                pending = &item; break;
            }
        }
        if (!fullyVisible(pending)) {
            shotScrollTo(pending ? "##role_pick" : "Large", "##ai_basic_models", true, pending);
            break;
        }
        if (!check("failed_save_exposes_pending_choice",
                   !pending->value("enabled", true), {{"picker", *pending}})) return;
        p.reloadAt = pipingNow();
        p.capture = "scratch/model_settings_shots/07_unsaved.png"; next(26); break;
    }
    case 26:
        if (pipingNow() - p.reloadAt < 6.0) break;
        if (!frameDraft()) break;
        query();
        if (!p.queryReady) break;
        if (!check("failed_save_keeps_confirmed_and_draft",
                   p.reply.value("model_sizes", nlohmann::json::object()) == p.baseline["model_sizes"] &&
                   draftVisible(), {{"response", p.reply}, {"items", ui::audit::observedItems()}})) return;
        p.queryReady = false;
        if (!check("restore_lock_before_retry", modelSettingsRestoreLock(), nlohmann::json::object())) return;
        next(27); break;
    case 27:
        if (click("Retry save", "##ai_basic_models")) next(28, 25);
        break;
    case 28:
        query();
        if (!p.queryReady) break;
        if (!check("retry_persists_only_after_ack", p.reply.value("model_sizes", nlohmann::json::object())
                   .value("large", nlohmann::json::object()).value("model", std::string()) == "fixture-claude" &&
                   !draftPresent(), p.reply)) return;
        p.baseline = p.reply; p.queryReady = false; next(29); break;
    case 29: {
        std::string error;
        if (!check("restrict_lock_for_discard", modelSettingsRestrictLock(error), {{"error", error}})) return;
        next(30); break;
    }
    case 30:
        if (clickIndex("##role_pick", 3, "Large")) next(31);
        break;
    case 31:
        if (click(sol, "##Combo")) next(32, 25);
        break;
    case 32:
        if (!frameDraft()) break;
        query();
        if (!p.queryReady) break;
        if (!check("discard_draft_not_confirmed", p.reply["model_sizes"] == p.baseline["model_sizes"],
                   {{"response", p.reply}, {"items", ui::audit::observedItems()}})) return;
        p.queryReady = false;
        if (!check("restore_lock_before_discard", modelSettingsRestoreLock(), nlohmann::json::object())) return;
        next(33); break;
    case 33:
        if (click("Discard change", "##ai_basic_models")) next(34, 25);
        break;
    case 34:
        query();
        if (!p.queryReady) break;
        if (!check("discard_restores_confirmed_assignment",
                   p.reply["model_sizes"] == p.baseline["model_sizes"] && !draftPresent(), p.reply)) return;
        p.queryReady = false;
        // Compaction lives on the Context tab.
        st.openSettings = true; st.openSettingsTab = SettingsAiContext;
        next(35, 20); break;
    case 35:
        if (clickNative("##comp_mode", "##ai_compaction", "Compaction (next turn)")) next(36);
        break;
    case 36:
        if (click("Snapcompact", "##Combo")) next(37, 20);
        break;
    case 37: {
        const auto config = readConfigJson();
        const auto strategy = config.value("agent", nlohmann::json::object())
                                    .value("compaction_strategy", std::string());
        if (!check("snapcompact_preserved_for_text_only_chat",
                   strategy == "snapcompact" &&
                   shotItem("Unavailable for this model: image input required. The selection is preserved.",
                            false, "##ai_compaction") &&
                   shotItem("Compaction (next turn)", false, "##ai_compaction") &&
                   shotItem("No live agent session. Session controls are unavailable.", false, "##ai_compaction") &&
                   shotItem("Policy saved for future sessions; no live application reported.", false, "##ai_compaction"),
                   {{"strategy", strategy}, {"items", ui::audit::observedItems()}})) return;
        p.capture = "scratch/model_settings_shots/08_compaction_pending.png"; next(371); break;
    }
    case 371:
        // The auto-compaction threshold sits under the method, on the same tab.
        if (clickNative("##comp_threshold", "##ai_compaction", "Compact at")) next(372);
        break;
    case 372:
        if (click("500K tokens", "##Combo")) next(373, 20);
        break;
    case 373:
        if (click("Add", "##ai_compaction")) next(374, 20);
        break;
    case 374: {
        const auto config = readConfigJson();
        const auto compaction = config.value("agent", nlohmann::json::object())
                                      .value("compaction", nlohmann::json::object());
        const auto overrides = compaction.value("model_thresholds", nlohmann::json::object());
        bool line = false;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("window", std::string()).find("##ai_compaction") != std::string::npos &&
                item.value("label", std::string()).find(" compacts at ") != std::string::npos)
                line = true;
        if (!check("compaction_threshold_saved",
                   compaction.value("threshold_tokens", 0) == 500000 && overrides.size() == 1 &&
                   overrides.begin().value() == 400000 && line &&
                   shotItem("Per-model overrides", false, "##ai_compaction") &&
                   shotItem("Threshold saved for future sessions; no live application reported.",
                            false, "##ai_compaction"),
                   {{"compaction", compaction}, {"items", ui::audit::observedItems()}})) return;
        p.capture = "scratch/model_settings_shots/09_compaction_threshold.png"; next(38); break;
    }
    case 38:
        // Back to the Models tab for the narrow-width checks.
        st.openSettings = true; st.openSettingsTab = SettingsAiModels;
        glfwSetWindowSize(st.win, 1000, 720);
        next(39, 20); break;
    case 39: {
        const auto* small = byIndex("##role_pick", 1);
        if (!small || !small->value("visible", false)) {
            shotScrollTo(small ? "##role_pick" : "Small", "##ai_basic_models", true, small); break;
        }
        const nlohmann::json* caption = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("text_only", false) &&
                item.value("window", std::string()).find("##ai_basic_models") != std::string::npos &&
                item.value("label", std::string()).find("missing-provider") != std::string::npos &&
                item.value("label", std::string()).find("missing-model") != std::string::npos) {
                caption = &item; break;
            }
        if (!caption || !caption->value("visible", false) ||
            (*caption)["full_rect"][1].get<float>() < (*caption)["clip"][1].get<float>() - 1 ||
            (*caption)["full_rect"][3].get<float>() > (*caption)["clip"][3].get<float>() + 1) {
            shotScrollTo("Small", "##ai_basic_models", true, caption ? caption : small); break;
        }
        const auto& full = (*caption)["full_rect"];
        const auto& clip = (*caption)["clip"];
        if (!check("narrow_full_unavailable_identity_visible",
                   full[0].get<float>() >= clip[0].get<float>() - 1 &&
                   full[1].get<float>() >= clip[1].get<float>() - 1 &&
                   full[2].get<float>() <= clip[2].get<float>() + 1 &&
                   full[3].get<float>() <= clip[3].get<float>() + 1, *caption)) return;
        p.capture = "scratch/model_settings_shots/09_narrow.png";
        ui::audit::AuditOptions opt;
        opt.regions = ui::audit::RegionFloating; opt.frames = 3; opt.maxFrames = 80;
        if (!ui::audit::begin("model_settings_narrow", opt)) break;
        next(40, 0); break;
    }
    case 40: {
        if (ui::audit::active()) break;
        const auto audit = ui::audit::lastResult();
        nlohmann::json findings = nlohmann::json::array();
        for (const char* field : {"conflicts", "overflows"})
            for (const auto& finding : audit.value(field, nlohmann::json::array()))
                if (finding.value("window", std::string()).find("Settings") != std::string::npos)
                    findings.push_back(finding);
        if (!check("narrow_settings_no_clipping_or_id_conflicts",
                   !audit.value("truncated", true) && findings.empty(),
                   {{"content_scale", st.scale},
                    {"findings", findings}})) return;
        const auto payload = ui::composerTurnPayload(st.settings, nlohmann::json::object());
        const auto route = buildAgentJobRpcRoute("example", "", "scenario", false, payload, false);
        if (!check("composer_follow_routes_without_pin", st.settings.composerFollowRoles &&
                   !route.params.contains("provider") &&
                   !route.params.contains("model"), route.params)) return;
        const auto explicitPayload = ui::composerTurnPayload(st.settings,
            {{"provider", "anthropic"}, {"model", "explicit-test"}});
        if (!check("composer_explicit_override_wins",
                   explicitPayload.value("provider", std::string()) == "anthropic" &&
                   explicitPayload.value("model", std::string()) == "explicit-test", explicitPayload)) return;
        p.done = true; p.capture = "scratch/model_settings_shots/10_final.png"; break;
    }
    }
}

bool modelSettingsEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& p = g_modelSettings;
    if (!p.want) return false;
    if (p.done && !modelSettingsRestoreLock()) {
        p.failed = true;
        p.checks.push_back({{"name", "restore_private_lock_permissions"}, {"ok", false},
                            {"path", p.lockPath.string()}});
    }
    ++st.frame;
    if (!p.capture.empty()) {
        const bool saved = writeBackbufferPng(p.capture.c_str(), dw, dh, p.done ? screenshotPath : nullptr);
        p.captures.push_back({{"path", p.capture}, {"written", saved}});
        if (!saved) {
            p.failed = p.done = true;
            p.checks.push_back({{"name", "screenshot_write"}, {"ok", false}, {"path", p.capture}});
        }
        p.capture.clear();
    }
    std::ofstream out("scratch/model_settings_shots/report.json", std::ios::trunc);
    out << nlohmann::json({{"ok", p.done && !p.failed}, {"checks", p.checks},
                           {"step", p.step}, {"query_pending", p.queryPending},
                           {"query_ready", p.queryReady}, {"command_search_open", st.showCommandSearch},
                           {"captures", p.captures}, {"catalog", "synthetic fixture; not provider availability"},
                           {"policy_apply", "synthetic no-live-session acknowledgement; no runtime request"}}).dump(2) << '\n';
    out.close();
    swapScenarioFrame(st.win);
    done = p.done;
    if (!out || (p.done && p.failed)) {
        core::framestats::flushReport();
        std::fflush(nullptr);
        std::_Exit(EXIT_FAILURE);
    }
    return true;
}

}  // namespace scenario_detail
