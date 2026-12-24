#include "film_labels.h"

#include <algorithm>
#include <cmath>
#include <sstream>

#include "imgui.h"
#include "imgui_internal.h"  // ImTextCharFromUtf8

#include "../glyph_ranges.h"
#include "../widgets/kit.h"

namespace ui {
namespace {

constexpr float kDark[3] = {0.10f, 0.12f, 0.15f}, kLight[3] = {0.95f, 0.96f, 0.98f};

// One colour over a pixel that may be see-through itself.
void over(unsigned char* px, const float rgb[3], float alpha) {
    const float below = px[3] / 255.0f * (1.0f - alpha), sum = alpha + below;
    if (sum <= 0.0f) return;
    for (int c = 0; c < 3; ++c)
        px[c] = (unsigned char)std::lround((rgb[c] * 255.0f * alpha + px[c] * below) / sum);
    px[3] = (unsigned char)std::lround(sum * 255.0f);
}

// Round values between lo and hi, 1-2-5 steps, clear of both ends.
std::vector<double> innerTicks(double lo, double hi) {
    std::vector<double> out;
    const double span = hi - lo;
    if (!(span > 0.0) || !std::isfinite(span)) return out;
    const double power = std::pow(10.0, std::floor(std::log10(span / 4.0)));
    double step = power;
    for (double m : {1.0, 2.0, 5.0, 10.0})
        if (span / (m * power) <= 5.5) { step = m * power; break; }
    for (double v = std::ceil(lo / step) * step; v < hi; v += step)
        if (v - lo > span * 0.08 && hi - v > span * 0.08) out.push_back(std::fabs(v) < step * 1e-6 ? 0.0 : v);
    return out;
}

}  // namespace

FilmLabels::FilmLabels(const std::string& assets, int width, int height)
    : w_(width), h_(height), unit_(std::min(height, width) / 1080.0f), margin_(40.0f * unit_),
      atlas_(new ImFontAtlas) {
    static constexpr auto kRanges = glyphs::fontRanges<ImWchar>(glyphs::kBody);
    const auto font = [&](const char* file, float size) {
        ImFontConfig config;
        config.OversampleH = config.OversampleV = 1;
        config.PixelSnapH = true;
        return atlas_->AddFontFromFileTTF((assets + "/fonts/" + file).c_str(),
                                          std::max(9.0f, std::round(size * unit_)), &config, kRanges.v);
    };
    atlas_->Flags |= ImFontAtlasFlags_NoMouseCursors | ImFontAtlasFlags_NoBakedLines;
    big_ = font("Rubik-SemiBold.ttf", 40.0f);
    mid_ = font("Rubik-Medium.ttf", 30.0f);
    small_ = font("Rubik-Regular.ttf", 24.0f);
    if (big_ && mid_ && small_) atlas_->GetTexDataAsAlpha8(&glyphs_, &atlasW_, &atlasH_);
}

FilmLabels::~FilmLabels() = default;

float FilmLabels::textWidth(ImFont* font, const std::string& text) const {
    if (!glyphs_) return 0.0f;
    float width = 0.0f;
    for (const char *at = text.c_str(), *end = at + text.size(); at < end;) {
        unsigned c = 0;
        at += std::max(1, ImTextCharFromUtf8(&c, at, end));
        if (const ImFontGlyph* glyph = font->FindGlyph((ImWchar)c)) width += glyph->AdvanceX;
    }
    return width;
}

std::vector<std::string> FilmLabels::wrap(ImFont* font, const std::string& text,
                                          float width) const {
    std::vector<std::string> lines(1);
    std::istringstream words(text);
    for (std::string word; words >> word;) {
        const std::string longer = lines.back().empty() ? word : lines.back() + " " + word;
        if (lines.back().empty() || textWidth(font, longer) <= width) lines.back() = longer;
        else lines.push_back(word);
    }
    return lines;
}

void FilmLabels::text(std::vector<unsigned char>& rgba, ImFont* font, float x, float y,
                      const std::string& text, const float ink[3]) const {
    if (!glyphs_) return;
    float pen = std::round(x);
    y = std::round(y);
    for (const char *at = text.c_str(), *end = at + text.size(); at < end;) {
        unsigned c = 0;
        at += std::max(1, ImTextCharFromUtf8(&c, at, end));
        const ImFontGlyph* glyph = font->FindGlyph((ImWchar)c);
        if (!glyph) continue;
        const int sx = (int)std::lround(glyph->U0 * atlasW_), sy = (int)std::lround(glyph->V0 * atlasH_);
        const int gw = (int)std::lround(glyph->U1 * atlasW_) - sx, gh = (int)std::lround(glyph->V1 * atlasH_) - sy;
        const int dx = (int)std::lround(pen + glyph->X0), dy = (int)std::lround(y + glyph->Y0);
        for (int j = std::max(0, -dy); glyph->Visible && j < gh && dy + j < h_; ++j)
            for (int i = std::max(0, -dx); i < gw && dx + i < w_; ++i)
                if (const unsigned char a = glyphs_[(size_t)(sy + j) * atlasW_ + sx + i])
                    over(&rgba[((size_t)(dy + j) * w_ + dx + i) * 4], ink, a / 255.0f);
        pen += glyph->AdvanceX;
    }
}

float FilmLabels::legendWidth(const FilmLegend& legend) const {
    if (!legend.on) return 0.0f;
    // At least wide enough for its numbers, and for the title in two or three lines.
    float width = 230.0f * unit_;
    for (const auto& note : legend.notes) width = std::max(width, std::min(textWidth(small_, note), 330.0f * unit_));
    return width;
}

float FilmLabels::notesHeight(const FilmCaption& caption) const {
    if (!glyphs_) return 0.0f;
    float height = caption.live.empty() ? 0.0f : mid_->FontSize * 1.4f;
    for (const auto& note : caption.notes)
        height += wrap(small_, note, w_ - margin_ * 2.0f).size() * small_->FontSize * 1.35f;
    return height;
}

FilmLabels::Box FilmLabels::clear(const FilmCaption& caption) const {
    const float legend = legendWidth(caption.legend), notes = notesHeight(caption);
    return {margin_, margin_ + (caption.title.empty() || !glyphs_ ? 0.0f : big_->FontSize * 1.5f),
            w_ - margin_ - (legend > 0.0f ? legend + margin_ : 0.0f),
            h_ - margin_ - (notes > 0.0f ? notes + margin_ * 0.4f : 0.0f)};
}

void FilmLabels::draw(std::vector<unsigned char>& rgba, const FilmCaption& caption) const {
    if (!glyphs_) return;
    const float* ink = caption.darkText ? kDark : kLight;
    if (!caption.title.empty()) {
        std::string title = caption.title;
        while (title.size() > 4 && textWidth(big_, title) > w_ - margin_ * 2.0f) {
            // Cut whole characters, never the middle of one.
            title.resize(title.size() - (title.size() > 3 && title.compare(title.size() - 3, 3, "...") == 0 ? 4 : 1));
            while (!title.empty() && ((unsigned char)title.back() & 0x80)) title.pop_back();
            title += "...";
        }
        text(rgba, big_, margin_, margin_, title, ink);
    }

    float y = h_ - margin_ - notesHeight(caption);
    if (!caption.live.empty()) {
        text(rgba, mid_, margin_, y, caption.live, ink);
        y += mid_->FontSize * 1.4f;
    }
    for (const auto& note : caption.notes)
        for (const auto& line : wrap(small_, note, w_ - margin_ * 2.0f)) {
            text(rgba, small_, margin_, y, line, ink);
            y += small_->FontSize * 1.35f;
        }

    const FilmLegend& legend = caption.legend;
    if (!legend.on) return;
    const Box box = clear(caption);
    const float left = w_ - margin_ - legendWidth(legend), line = small_->FontSize * 1.3f;
    float top = box.y0;
    for (const auto& row : wrap(mid_, legend.title, legendWidth(legend))) {
        text(rgba, mid_, left, top, row, ink);
        top += mid_->FontSize * 1.2f;
    }
    std::vector<std::string> rows;
    if (!legend.unit.empty()) rows.push_back(legend.unit);
    rows.insert(rows.end(), legend.notes.begin(), legend.notes.end());
    for (const auto& row : rows)
        for (const auto& part : wrap(small_, row, legendWidth(legend))) {
            text(rgba, small_, left, top, part, ink);
            top += line;
        }
    top += line;
    const float height = std::min(box.y1 - top - line, 560.0f * unit_), barW = 34.0f * unit_;
    if (height < line * 3.0f || !(legend.hi > legend.lo)) return;
    const int x0 = (int)std::lround(left), x1 = (int)std::lround(left + barW);
    const int y0 = (int)std::lround(top), y1 = (int)std::lround(top + height);
    for (int py = y0; py < y1; ++py) {
        const float at = (y1 - 1 - py) / float(std::max(1, y1 - 1 - y0));
        float rgb[3];
        result_ramp::color(legend.display, legend.lo + (legend.hi - legend.lo) * at, legend.lo, legend.hi, rgb);
        for (int px = std::max(0, x0); px < x1 && px < w_; ++px) over(&rgba[((size_t)py * w_ + px) * 4], rgb, 1.0f);
    }
    const double lo = legend.lo * legend.scale, hi = legend.hi * legend.scale;
    std::vector<double> ticks = innerTicks(lo, hi);
    ticks.push_back(lo);
    ticks.push_back(hi);
    const int thick = std::max(1, (int)std::lround(2.0f * unit_));
    for (double v : ticks) {
        const float ty = y1 - float((v - lo) / (hi - lo)) * (y1 - y0);
        for (int j = 0; j < thick; ++j)
            for (int px = x1; px < x1 + 8.0f * unit_ && px < w_; ++px) {
                const int py = std::clamp((int)ty - thick / 2 + j, 0, h_ - 1);
                over(&rgba[((size_t)py * w_ + px) * 4], ink, 1.0f);
            }
        text(rgba, small_, x1 + 16.0f * unit_, ty - small_->FontSize * 0.5f,
             kit::fmtValue(v, 4) + (legend.open && v == hi ? "+" : ""), ink);
    }
}

}  // namespace ui
