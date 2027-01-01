// markdown_view — draws a Markdown file the way a repository page shows it. The parsing is
// ui/markdown_doc.h; this lays the blocks out at the width of the current window.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "ui/markdown_doc.h"

namespace ui {

struct Fonts;

class MarkdownView {
public:
    // Draws `text` from the cursor down and returns the link clicked this frame, "" for none.
    // `picturePath` turns a picture's source into a file on disk, "" when it cannot be shown;
    // its description is drawn instead. `anchor` scrolls to that heading once, then is cleared.
    std::string draw(const Fonts& fonts, const std::string& text,
                     const std::function<std::string(const std::string&)>& picturePath,
                     std::string& anchor);

private:
    std::string          text_;
    std::vector<MdBlock> blocks_;
    std::vector<float>   heights_;   // as last laid out; < 0 = not yet
    float                width_ = 0.0f, scale_ = 0.0f;
};

}  // namespace ui
