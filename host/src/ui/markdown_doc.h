// markdown_doc — GitHub-flavored Markdown read into blocks the UI can lay out: headings,
// paragraphs, nested lists, task items, tables, code, quotes, links and pictures, plus the HTML
// tags READMEs commonly use (<img>, <a>, <br>, <b>, <p align="center">). Free of ImGui so
// host/tests/test_markdown_doc.cpp links the real parser. Drawing: ui/widgets/markdown_view.h.
#pragma once

#include <string>
#include <vector>

namespace ui {

struct MdSpan {
    std::string text;            // for a picture, its description
    std::string href;            // link target, "" = not a link
    std::string image;           // picture source, "" = text
    float       imageW = 0.0f;   // width asked for: > 0 pixels, < 0 a fraction of the column
    bool bold = false, italic = false, code = false, strike = false;
    bool lineBreak = false;      // ends the line; carries no text
};
using MdInline = std::vector<MdSpan>;

enum class MdKind { Heading, Paragraph, Code, Rule, Table };

struct MdBlock {
    MdKind      kind = MdKind::Paragraph;
    int         level = 0;       // heading 1..6
    int         indent = 0;      // list nesting
    int         quote = 0;       // quote nesting
    std::string marker;          // list marker in front of this block: "-", "3.", "[ ]", "[x]"
    bool        center = false;
    std::string anchor;          // heading id, as GitHub derives it
    std::string code;            // Code: the raw text
    MdInline    spans;           // Heading, Paragraph
    std::vector<std::vector<MdInline>> rows;   // Table: the header row first
    std::vector<char>                  align;  // Table: 'l', 'c' or 'r' per column
};

std::vector<MdBlock> parseMarkdown(const std::string& text);

// Where a link or picture in `baseFile` (a path inside the repository) leads.
struct MdTarget {
    enum Kind { None, Url, File } kind = None;   // None: unsupported, or outside the repository
    std::string path;     // the URL, or the repository path without a trailing slash
    std::string anchor;   // heading id in that file
};
MdTarget resolveMarkdownLink(const std::string& baseFile, const std::string& href);

}  // namespace ui
