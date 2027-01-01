#include "ui/widgets/markdown_view.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

#include "imgui.h"
#include "imgui_internal.h"   // RenderCheckMark

#include "ui/copilot/agent_text.h"
#include "ui/copilot/image_lightbox.h"
#include "ui/metrics.h"
#include "ui/widgets/kit.h"
#include "ui/widgets/kit_form.h"
#include "ui_theme.h"

namespace ui {
namespace {

using metrics::px;

constexpr int   kPictureEdge = 1024;   // texture size; a picture is never drawn wider than the page
constexpr float kShear       = 0.2f;   // the app ships no italic face
constexpr float kCodePad     = 3.0f;   // inside the wash of inline code, each side

struct Face { ImFont* font; float size; };

// One unbreakable piece of a line: a word, or a picture.
struct Atom {
    const MdSpan* span = nullptr;
    std::string   text;
    Face          face{};
    float         w = 0.0f, ascent = 0.0f, descent = 0.0f;
    bool          space = false;       // a space comes before it, so the line may break here
    bool          lineBreak = false;
    ImTextureID   picture = 0;
    std::string   file;                // the picture on disk
};

struct Painter {
    const Fonts& fonts;
    const std::function<std::string(const std::string&)>& picturePath;
    ImDrawList* dl;
    bool        hoverable;             // the mouse is over this window
    std::string clicked, hovered;

    float width(const Face& f, const char* b, const char* e) const {
        return f.font->CalcTextSizeA(f.size, FLT_MAX, 0.0f, b, e).x;
    }

    std::vector<Atom> atoms(const MdInline& spans, Face base, float maxW) const {
        std::vector<Atom> out;
        bool space = false;
        for (const MdSpan& s : spans) {
            if (s.lineBreak) {
                Atom a;
                a.lineBreak = true;
                out.push_back(a);
                space = false;
                continue;
            }
            Face face = base;
            if (s.code) face = {fonts.mono, base.size * 0.9f};
            else if (s.bold && base.font == fonts.body) face = {fonts.h2, base.size};
            const float k = face.size / face.font->FontSize;
            if (!s.image.empty()) {
                Atom a;
                a.span = &s;
                a.space = space;
                a.file = picturePath(s.image);
                int w = 0, h = 0;
                if (!a.file.empty()) a.picture = copilot::asyncImageTexture(a.file, kPictureEdge, &w, &h);
                if (a.picture && w > 0 && h > 0) {
                    const float want = s.imageW > 0.0f ? px(s.imageW) : s.imageW < 0.0f ? -s.imageW * maxW : px((float)w);
                    a.w = std::max(1.0f, std::min(want, maxW));
                    a.ascent = a.w * (float)h / (float)w;
                    out.push_back(std::move(a));
                    space = false;
                    continue;
                }
                a.picture = 0;
            }
            const std::string text = foldToAtlasGlyphs(s.image.empty() || !s.text.empty() ? s.text : "Picture");
            for (size_t i = 0; i < text.size();) {
                if (text[i] == ' ' || text[i] == '\t') { space = true; ++i; continue; }
                const size_t end = std::min(text.find_first_of(" \t", i), text.size());
                // A word wider than the column breaks where it has to.
                for (bool first = true; i < end; first = false) {
                    const char* stop = nullptr;
                    face.font->CalcTextSizeA(face.size, maxW, 0.0f, text.c_str() + i, text.c_str() + end, &stop);
                    size_t n = (size_t)(stop - (text.c_str() + i));
                    if (!n) for (n = 1; i + n < end && ((unsigned char)text[i + n] & 0xC0) == 0x80;) ++n;
                    Atom a;
                    a.span = &s;
                    a.face = face;
                    a.text = text.substr(i, n);
                    a.w = width(face, a.text.c_str(), a.text.c_str() + n) + (s.code ? kCodePad * uiScale * 2.0f : 0.0f);
                    a.ascent = face.font->Ascent * k;
                    a.descent = -face.font->Descent * k;
                    a.space = first ? space : true;
                    out.push_back(std::move(a));
                    i += n;
                }
                space = false;
            }
        }
        return out;
    }

    // Lays `spans` out in a column and returns its height; `paint` also draws them.
    float flow(const MdInline& spans, ImVec2 at, float maxW, Face base, const float* ink, char align,
               bool paint) {
        const std::vector<Atom> all = atoms(spans, base, maxW);
        const float gapW = width(base, " ", nullptr), leading = base.size * 0.32f;
        const float ascent = base.font->Ascent * base.size / base.font->FontSize;
        float y = at.y;
        for (size_t i = 0; i < all.size();) {
            // The line takes whole words: pieces with no space between them stay together.
            size_t end = i;
            float w = 0.0f;
            while (end < all.size() && !all[end].lineBreak) {
                size_t next = end;
                float word = end > i && all[end].space ? gapW : 0.0f;
                do word += all[next++].w;
                while (next < all.size() && !all[next].lineBreak && !all[next].space);
                if (end > i && w + word > maxW + 0.5f) break;
                w += word;
                end = next;
            }
            float up = ascent, down = base.size - ascent;
            for (size_t a = i; a < end; ++a) {
                up = std::max(up, all[a].ascent);
                down = std::max(down, all[a].descent);
            }
            if (paint) {
                float x = at.x + (align == 'c' ? (maxW - w) * 0.5f : align == 'r' ? maxW - w : 0.0f);
                for (size_t a = i; a < end; ++a) {
                    const float lead = a > i && all[a].space ? gapW : 0.0f;
                    x += lead;
                    const bool joined = a > i && all[a - 1].span == all[a].span;
                    drawAtom(all[a], ImVec2(x, y + up), joined ? lead : 0.0f, ink);
                    x += all[a].w;
                }
            }
            y += up + down + leading;
            i = end < all.size() && all[end].lineBreak ? end + 1 : end;
        }
        return std::max(0.0f, y - at.y - leading);
    }

    // `back`: how far the piece's underline and wash reach back over the space before it.
    void drawAtom(const Atom& a, ImVec2 base, float back, const float* ink) {
        const MdSpan& s = *a.span;
        const ImVec2 mn(base.x, base.y - a.ascent), mx(base.x + a.w, base.y + a.descent);
        const bool link = !s.href.empty();
        const bool hot = hoverable && (link || a.picture) &&
                         ImGui::IsMouseHoveringRect(ImVec2(mn.x - back, mn.y), mx);
        if (a.picture) {
            dl->AddImageRounded(a.picture, mn, mx, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, px(4));
        } else {
            if (s.code)
                dl->AddRectFilled(ImVec2(mn.x - back, mn.y - px(1)), ImVec2(mx.x, mx.y + px(1)),
                                  kit::toneU32(kit::Tone::Neutral, 0.14f), px(4));
            const ImU32 col = Palette::toU32(link ? palette.accent : !s.image.empty() ? palette.textDim : ink);
            const int v0 = dl->VtxBuffer.Size;
            dl->AddText(a.face.font, a.face.size, ImVec2(mn.x + (s.code ? px(kCodePad) : 0.0f), mn.y), col,
                        a.text.c_str());
            if (s.italic)
                for (int v = v0; v < dl->VtxBuffer.Size; ++v)
                    dl->VtxBuffer[v].pos.x += (base.y - dl->VtxBuffer[v].pos.y) * kShear;
            const float line = metrics::stroke(1.0f);
            if (hot) dl->AddLine(ImVec2(mn.x - back, base.y + px(2)), ImVec2(mx.x, base.y + px(2)), col, line);
            if (s.strike) {
                const float mid = base.y - a.ascent * 0.32f;
                dl->AddLine(ImVec2(mn.x - back, mid), ImVec2(mx.x, mid), col, line);
            }
        }
        if (!hot) return;
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        hovered = link ? s.href : s.text;
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (link) clicked = s.href;
            else openImageLightbox(a.file);
        }
    }

    float table(const MdBlock& b, ImVec2 at, float maxW, Face base, bool paint) {
        const size_t cols = b.align.size();
        const float padX = px(10), padY = px(6);
        const float room = std::max(px(20) * (float)cols, maxW - (padX * 2.0f + 1.0f) * (float)cols - px(1));
        const Face head{fonts.h2, base.size};
        // Every column gets its longest word, then a share of what is left by how much it wants.
        std::vector<float> least(cols, px(24)), want(cols, px(24));
        for (size_t r = 0; r < b.rows.size(); ++r)
            for (size_t c = 0; c < cols; ++c) {
                float line = 0.0f, word = 0.0f;
                const float gapW = width(base, " ", nullptr);
                for (const Atom& a : atoms(b.rows[r][c], r ? base : head, room)) {
                    if (a.lineBreak) { line = word = 0.0f; continue; }
                    line += a.w + (a.space ? gapW : 0.0f);
                    word = a.space ? a.w : word + a.w;
                    want[c] = std::max(want[c], line);
                    least[c] = std::max(least[c], std::min(word, a.picture ? px(80) : px(160)));
                }
            }
        float sumWant = 0.0f, sumLeast = 0.0f;
        for (size_t c = 0; c < cols; ++c) { sumWant += want[c]; sumLeast += least[c]; }
        std::vector<float> w = want;
        if (sumWant > room)
            for (size_t c = 0; c < cols; ++c)
                w[c] = sumLeast >= room ? least[c] * room / sumLeast
                     : least[c] + (room - sumLeast) * (want[c] - least[c]) / std::max(1.0f, sumWant - sumLeast);
        float total = 0.0f;
        for (float& v : w) { v = std::floor(v) + 1.0f; total += v + padX * 2.0f; }

        const ImU32 edge = Palette::toU32(palette.border);
        const float line = metrics::stroke(1.0f);
        float y = at.y;
        for (size_t r = 0; r < b.rows.size(); ++r) {
            const Face face = r ? base : head;
            float h = base.size;
            for (size_t c = 0; c < cols; ++c)
                h = std::max(h, flow(b.rows[r][c], ImVec2(0, 0), w[c], face, palette.text, 'l', false));
            h += padY * 2.0f;
            if (paint) {
                if (r == 0 || r % 2 == 0)
                    dl->AddRectFilled(ImVec2(at.x, y), ImVec2(at.x + total, y + h),
                                      kit::toneU32(kit::Tone::Neutral, r ? 0.05f : 0.10f));
                float x = at.x;
                for (size_t c = 0; c < cols; ++c) {
                    flow(b.rows[r][c], ImVec2(x + padX, y + padY), w[c], face, palette.text, b.align[c], true);
                    dl->AddLine(ImVec2(x, y), ImVec2(x, y + h), edge, line);
                    x += w[c] + padX * 2.0f;
                }
                dl->AddLine(ImVec2(x, y), ImVec2(x, y + h), edge, line);
                dl->AddLine(ImVec2(at.x, y), ImVec2(x, y), edge, line);
                if (r + 1 == b.rows.size()) dl->AddLine(ImVec2(at.x, y + h), ImVec2(x, y + h), edge, line);
            }
            y += h;
        }
        return y - at.y;
    }

    float code(const MdBlock& b, ImVec2 at, float maxW, int id, bool paint) {
        ImGui::PushFont(fonts.mono);
        const std::string text = foldToAtlasGlyphs(b.code);
        const float pad = px(10);
        const ImVec2 size = ImGui::CalcTextSize(text.c_str(), text.c_str() + text.size());
        const bool wide = size.x + pad * 2.0f > maxW;
        const float h = std::max(size.y, ImGui::GetTextLineHeight()) + pad * 2.0f +
                        (wide ? ImGui::GetStyle().ScrollbarSize : 0.0f);
        if (paint) {
            dl->AddRectFilled(at, ImVec2(at.x + maxW, at.y + h), kit::toneU32(kit::Tone::Neutral, 0.10f), px(6));
            if (wide) {
                // Long lines scroll sideways inside their own box.
                ImGui::SetCursorScreenPos(at);
                ImGui::PushID(id);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
                ImGui::BeginChild("##code", ImVec2(maxW, h), ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoBackground);
                ImGui::TextUnformatted(text.c_str(), text.c_str() + text.size());
                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopID();
            } else {
                dl->AddText(ImVec2(at.x + pad, at.y + pad), Palette::toU32(palette.text), text.c_str(),
                            text.c_str() + text.size());
            }
        }
        ImGui::PopFont();
        return h;
    }

    float block(const MdBlock& b, ImVec2 at, float maxW, int id, bool paint) {
        const Face body{fonts.body, fonts.body->FontSize};
        const float indent = px(22);
        for (int q = 0; q < b.quote; ++q) { at.x += px(16); maxW -= px(16); }
        at.x += indent * (float)b.indent;
        maxW = std::max(px(60), maxW - indent * (float)b.indent);
        const char align = b.center ? 'c' : 'l';
        const float* ink = b.quote ? palette.textDim : palette.text;
        if (paint && !b.marker.empty()) marker(b.marker, at, body, ink);
        switch (b.kind) {
            case MdKind::Heading: {
                const Face face = b.level == 1   ? Face{fonts.h1, fonts.h1->FontSize}
                                  : b.level == 2 ? Face{fonts.h1, fonts.h1->FontSize * 0.8f}
                                  : b.level == 3 ? Face{fonts.h2, fonts.h2->FontSize * 1.05f}
                                                 : Face{fonts.h2, body.size};
                float h = flow(b.spans, at, maxW, face, ink, align, paint);
                if (b.level <= 2) {
                    h += px(6);
                    if (paint) dl->AddLine(ImVec2(at.x, at.y + h), ImVec2(at.x + maxW, at.y + h),
                                           Palette::toU32(palette.border), metrics::stroke(1.0f));
                }
                return h;
            }
            case MdKind::Paragraph: return flow(b.spans, at, maxW, body, ink, align, paint);
            case MdKind::Code:      return code(b, at, maxW, id, paint);
            case MdKind::Table:     return table(b, at, maxW, body, paint);
            case MdKind::Rule:
                if (paint) dl->AddRectFilled(at, ImVec2(at.x + maxW, at.y + px(3)), Palette::toU32(palette.border));
                return px(3);
        }
        return 0.0f;
    }

    void marker(const std::string& m, ImVec2 at, Face f, const float* ink) const {
        const ImU32 col = Palette::toU32(ink);
        const float mid = at.y + f.size * 0.5f;
        if (m == "-") {
            dl->AddCircleFilled(ImVec2(at.x - px(11), mid), px(2.5f), col);
        } else if (m[0] == '[') {
            const float s = px(13);
            const ImVec2 mn(at.x - px(19), mid - s * 0.5f);
            dl->AddRect(mn, ImVec2(mn.x + s, mn.y + s), Palette::toU32(palette.textDim), px(3), 0, metrics::stroke(1.0f));
            if (m == "[x]")
                ImGui::RenderCheckMark(dl, ImVec2(mn.x + px(2.5f), mn.y + px(2.5f)), Palette::toU32(palette.accent), s - px(5));
        } else {
            dl->AddText(f.font, f.size, ImVec2(at.x - px(5) - width(f, m.c_str(), nullptr), at.y), col, m.c_str());
        }
    }
};

float gapBefore(const MdBlock& b, const MdBlock* prev) {
    if (!prev) return 0.0f;
    if (b.kind == MdKind::Heading) return px(b.level <= 2 ? 20 : 16);
    return px(!b.marker.empty() && prev->indent > 0 ? 5 : 12);
}

}  // namespace

std::string MarkdownView::draw(const Fonts& fonts, const std::string& text,
                               const std::function<std::string(const std::string&)>& picturePath,
                               std::string& anchor) {
    const float w = ImGui::GetContentRegionAvail().x;
    if (text != text_) {
        text_ = text;
        blocks_ = parseMarkdown(text);
        heights_.clear();
    }
    if (heights_.size() != blocks_.size() || w != width_ || uiScale != scale_)
        heights_.assign(blocks_.size(), -1.0f);
    width_ = w;
    scale_ = uiScale;

    Painter p{fonts, picturePath, ImGui::GetWindowDrawList(), ImGui::IsWindowHovered(), {}, {}};
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float clipTop = p.dl->GetClipRectMin().y, clipBottom = p.dl->GetClipRectMax().y;
    float y = start.y;
    for (size_t i = 0; i < blocks_.size(); ++i) {
        const MdBlock& b = blocks_[i];
        const float top = y, gap = gapBefore(b, i ? &blocks_[i - 1] : nullptr);
        y += gap;
        if (!anchor.empty() && b.anchor == anchor) {
            ImGui::SetScrollY(y - start.y);
            anchor.clear();
        }
        // Blocks out of sight keep the height they had; the rest are laid out again, since a
        // picture changes its block once it has loaded.
        const bool seen = y < clipBottom && (heights_[i] < 0.0f || y + heights_[i] > clipTop);
        if (seen || heights_[i] < 0.0f)
            heights_[i] = p.block(b, ImVec2(start.x, y), w, (int)i, seen);
        y += heights_[i];
        for (int q = 0; q < b.quote && y > clipTop && top < clipBottom; ++q) {
            const bool same = i && blocks_[i - 1].quote > q;
            const float x = start.x + px(16) * (float)q;
            p.dl->AddRectFilled(ImVec2(x, same ? top : top + gap), ImVec2(x + px(3), y),
                                Palette::toU32(palette.border));
        }
    }
    anchor.clear();   // a heading that is not there
    ImGui::SetCursorScreenPos(start);
    ImGui::Dummy(ImVec2(w, std::max(1.0f, y - start.y)));
    if (!p.hovered.empty()) kit::tooltip(p.hovered.c_str());
    return p.clicked;
}

}  // namespace ui
