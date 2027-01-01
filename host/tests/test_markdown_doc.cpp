#include "ui/markdown_doc.h"

#include <chrono>
#include <iostream>
#include <string>

// Markdown as the Source control page reads it: what a README uses, and input that must not hang.
namespace {
int failures = 0;
void check(bool ok, const std::string& label) {
    if (ok) return;
    std::cerr << "FAIL: " << label << '\n';
    ++failures;
}
// "b{bold}" per span: b bold, i italic, c code, s strike; "<href>" after a link; "!src" a picture.
std::string show(const ui::MdInline& spans) {
    std::string out;
    for (const auto& s : spans) {
        if (s.lineBreak) { out += "|"; continue; }
        const std::string f = std::string(s.bold ? "b" : "") + (s.italic ? "i" : "") +
                              (s.code ? "c" : "") + (s.strike ? "s" : "");
        std::string t = s.image.empty() ? s.text : "!" + s.image + "!" + s.text;
        out += f.empty() ? t : f + "{" + t + "}";
        if (!s.href.empty()) out += "<" + s.href + ">";
    }
    return out;
}
void inl(const std::string& in, const std::string& want) {
    const auto b = ui::parseMarkdown(in);
    const std::string got = b.size() == 1 ? show(b[0].spans) : std::to_string(b.size()) + " blocks";
    check(got == want, in + " -> " + got + ", expected " + want);
}
void link(const std::string& base, const std::string& href, const std::string& want) {
    const auto t = ui::resolveMarkdownLink(base, href);
    const std::string got = t.kind == ui::MdTarget::None ? "none"
        : (t.kind == ui::MdTarget::Url ? "url " : "file ") + t.path + (t.anchor.empty() ? "" : "#" + t.anchor);
    check(got == want, base + " + " + href + " -> " + got + ", expected " + want);
}
}  // namespace

int main() {
    using ui::MdKind;
    inl("plain **bold** *it* `co*de*` ~~no~~", "plain b{bold} i{it} c{co*de*} s{no}");
    inl("**bold, *both* end**", "b{bold, }bi{both}b{ end}");
    inl("***both***", "bi{both}");
    inl("***a** b*", "bi{a}i{ b}");
    inl("snake_case_name and 2 * 3 * 4", "snake_case_name and 2 * 3 * 4");
    inl("\\*not\\* &amp; &#176;", "*not* & \xc2\xb0");
    inl("[a](b.md \"t\") \xc2\xb7 [c](<d e.md>)", "a<b.md> \xc2\xb7 c<d e.md>");
    inl("[x](https://a.b/c_(d))", "x<https://a.b/c_(d)>");
    inl("[![alt](i.png)](go)", "!i.png!alt<go>");
    inl("see https://a.b/c.", "see https://a.b/c<https://a.b/c>.");
    inl("[text][Ref]\n\n[ref]: to.md", "text<to.md>");
    inl("[not a link] and [x] y", "[not a link] and [x] y");
    inl("one  \ntwo\nthree", "one|two three");
    inl("a<br>b <b>c</b> <img src=\"p.png\" alt='q' width=50%>", "a|b b{c} !p.png!q");
    inl("a <!-- hidden --> b < c", "a  b < c");

    {
        const auto b = ui::parseMarkdown("# Top \xc2\xb7 One!\n\nText\n\nSub\n---\n## Sub ##\n***\n");
        check(b.size() == 5, "headings: " + std::to_string(b.size()) + " blocks");
        check(b[0].kind == MdKind::Heading && b[0].level == 1 && b[0].anchor == "top--one", "h1 " + b[0].anchor);
        check(b[2].level == 2 && b[2].anchor == "sub", "setext heading");
        check(b[3].level == 2 && b[3].anchor == "sub-1" && show(b[3].spans) == "Sub", "repeated heading");
        check(b[4].kind == MdKind::Rule, "rule");
    }
    {
        const auto b = ui::parseMarkdown("- a\n  more\n  1. b\n- [x] c\n\n  second\n\nafter\n* d");
        check(b.size() == 6, "lists: " + std::to_string(b.size()) + " blocks");
        check(b[0].marker == "-" && b[0].indent == 1 && show(b[0].spans) == "a more", "item");
        check(b[1].marker == "1." && b[1].indent == 2, "nested item");
        check(b[2].marker == "[x]" && show(b[2].spans) == "c", "task");
        check(b[3].marker.empty() && b[3].indent == 1, "second paragraph of an item");
        check(b[4].indent == 0 && b[5].marker == "-", "list after text");
    }
    {
        const auto b = ui::parseMarkdown("| A | B |\n|:-:|--:|\n| `x\\|y` | ![i](p.png) |\n| only |\n\nend");
        check(b.size() == 2 && b[0].kind == MdKind::Table, "table");
        check(b[0].align == std::vector<char>{'c', 'r'} && b[0].rows.size() == 3, "table shape");
        check(show(b[0].rows[1][0]) == "c{x|y}" && show(b[0].rows[1][1]) == "!p.png!i", "table cells");
        check(b[0].rows[2].size() == 2 && b[0].rows[2][1].empty(), "short row");
    }
    {
        const auto b = ui::parseMarkdown("```cpp\nint a; // **x**\n\n<!-- kept\n[r]: kept\n```\n> [!NOTE]\n> hi\n> > deep");
        check(b.size() == 4 && b[0].code == "int a; // **x**\n\n<!-- kept\n[r]: kept", "fence");
        check(show(b[1].spans) == "b{Note}" && b[1].quote == 1 && b[3].quote == 2, "alert and quotes");
    }
    {
        const auto b = ui::parseMarkdown("<p align=\"center\">\n<img src=\"a.png\" width=\"40\">\n</p>\n\n<h1 align=\"center\">T</h1>\n\nx");
        check(b.size() == 3 && b[0].center && b[0].spans[0].imageW == 40.0f, "centered picture");
        check(b[1].kind == MdKind::Heading && b[1].center && !b[2].center, "html heading");
    }

    link("README.md", "docs/a.md#Part-1", "file docs/a.md#part-1");
    link("docs/x/a.md", "../b%20c.png", "file docs/b c.png");
    link("docs/a.md", "/top.md", "file top.md");
    link("docs/a.md", "#here", "file docs/a.md#here");
    link("README.md", "docs/", "file docs");
    link("README.md", "https://x.y/z#q", "url https://x.y/z#q");
    for (const char* bad : {"../secret.png", "docs/../../x", "/../x", "%2e%2e/x", "file:///etc/passwd", "C:/x",
                            "a/C%3A/x", "..%5Cx", "\\\\host\\x", "//host/x", "mailto:a@b.c", "javascript:x", ""})
        link("README.md", bad, "none");

    // Unclosed and deeply nested input stays fast and finite.
    const auto start = std::chrono::steady_clock::now();
    for (const char* piece : {"[", "*a ", "**a ", "`` ` ", "<a ", ">", "- ", "![", "_a ", "|", "~~", "(", "<!--", "&"}) {
        std::string big;
        while (big.size() < 50000) big += piece;
        ui::parseMarkdown(big);
        ui::parseMarkdown("x | y\n--|--\n" + big);
    }
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::cout << "hostile input: " << s << " s\n";
    check(s < 10.0, "hostile input took " + std::to_string(s) + " s");

    if (!failures) std::cout << "ok\n";
    return failures ? 1 : 0;
}
