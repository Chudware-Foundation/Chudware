// Title, notes and colour legend drawn into an exported picture, at the picture's own size.
// CPU only, so it does not depend on the window's scale, theme or fonts in use.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "../../result_ramp.h"

struct ImFont;
struct ImFontAtlas;

namespace ui {

struct FilmLegend {
    bool on = false;
    std::string title, unit;
    std::vector<std::string> notes;
    // The colours run from lo to hi in the solver's unit; labels show them times `scale`.
    float lo = 0.0f, hi = 1.0f;
    double scale = 1.0;
    bool open = false;  // the top label stands for everything above it too ("5+")
    result_ramp::Display display;
};

struct FilmCaption {
    std::string title;               // top left
    std::string live;                // bottom left, changes with the frame
    std::vector<std::string> notes;  // under `live`
    FilmLegend legend;
    bool darkText = true;
};

class FilmLabels {
public:
    FilmLabels(const std::string& assets, int width, int height);
    ~FilmLabels();

    // The part of the picture that stays free for the model, in pixels from the top left.
    struct Box { float x0, y0, x1, y1; };
    Box clear(const FilmCaption& caption) const;
    void draw(std::vector<unsigned char>& rgba, const FilmCaption& caption) const;

private:
    float textWidth(ImFont* font, const std::string& text) const;
    std::vector<std::string> wrap(ImFont* font, const std::string& text, float width) const;
    void text(std::vector<unsigned char>& rgba, ImFont* font, float x, float y,
              const std::string& text, const float ink[3]) const;
    float legendWidth(const FilmLegend& legend) const;
    float notesHeight(const FilmCaption& caption) const;

    int w_, h_;
    float unit_, margin_;
    std::unique_ptr<ImFontAtlas> atlas_;
    ImFont *big_ = nullptr, *mid_ = nullptr, *small_ = nullptr;
    unsigned char* glyphs_ = nullptr;
    int atlasW_ = 0, atlasH_ = 0;
};

}  // namespace ui
