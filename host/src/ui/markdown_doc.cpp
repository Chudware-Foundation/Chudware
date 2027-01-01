#include "markdown_doc.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string_view>

namespace ui {
namespace {

using sv = std::string_view;

// Files come from repositories other people wrote. These bound the work an unclosed bracket or
// a tower of ">" can ask for.
constexpr size_t kMaxLookahead = 2000;
constexpr int    kMaxNesting   = 12;

using Refs = std::map<std::string, std::string>;

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n'; }
bool isAlnum(char c) { return std::isalnum((unsigned char)c) != 0 || (unsigned char)c >= 0x80; }
bool isPunct(char c) { return std::ispunct((unsigned char)c) != 0; }

sv trim(sv s) {
    while (!s.empty() && isSpace(s.front())) s.remove_prefix(1);
    while (!s.empty() && isSpace(s.back())) s.remove_suffix(1);
    return s;
}
std::string lower(sv s) {
    std::string out(s);
    for (char& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}
bool startsWith(sv s, sv head) { return s.substr(0, head.size()) == head; }

size_t runLength(sv s, size_t at) {
    size_t n = at;
    while (n < s.size() && s[n] == s[at]) ++n;
    return n - at;
}

void appendUtf8(std::string& out, unsigned cp) {
    if (cp < 0x80) out += (char)cp;
    else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | (cp >> 6 & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | cp >> 18); out += (char)(0x80 | (cp >> 12 & 0x3F));
        out += (char)(0x80 | (cp >> 6 & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
    }
}

// "&amp;" at s[at]: appends the character and returns the entity's length, 0 when it is not one.
size_t entity(sv s, size_t at, std::string& out) {
    const size_t end = s.substr(at, 12).find(';');
    if (end == sv::npos || end < 2) return 0;
    const sv name = s.substr(at + 1, end - 1);
    if (name[0] == '#') {
        const bool hex = name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
        const std::string digits(name.substr(hex ? 2 : 1));
        char* stop = nullptr;
        const unsigned long cp = std::strtoul(digits.c_str(), &stop, hex ? 16 : 10);
        if (digits.empty() || *stop || cp < 0x20 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000))
            return 0;
        appendUtf8(out, (unsigned)cp);
        return end + 1;
    }
    static const struct { const char* name; const char* text; } kNames[] = {
        {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""}, {"apos", "'"}, {"nbsp", "\xc2\xa0"},
        {"copy", "\xc2\xa9"}, {"reg", "\xc2\xae"}, {"deg", "\xc2\xb0"}, {"times", "\xc3\x97"},
        {"middot", "\xc2\xb7"}, {"ndash", "\xe2\x80\x93"}, {"mdash", "\xe2\x80\x94"},
        {"hellip", "\xe2\x80\xa6"}, {"bull", "\xe2\x80\xa2"},
    };
    for (const auto& n : kNames)
        if (name == n.name) { out += n.text; return end + 1; }
    return 0;
}

struct Tag {
    std::string name;      // lower case, without the slash
    bool        closing = false;
    size_t      length = 0;
    std::map<std::string, std::string> attrs;
};

// An HTML tag at s[at] == '<'. Its length is 0 when the text there is not a tag.
Tag readTag(sv s, size_t at) {
    Tag t;
    size_t i = at + 1;
    if (i < s.size() && s[i] == '/') { t.closing = true; ++i; }
    const size_t nameAt = i;
    while (i < s.size() && std::isalnum((unsigned char)s[i])) ++i;
    if (i == nameAt || !std::isalpha((unsigned char)s[nameAt])) return t;
    const std::string name = lower(s.substr(nameAt, i - nameAt));
    const size_t limit = std::min(s.size(), at + kMaxLookahead);
    if (s.substr(i, limit - i).find('>') == sv::npos) return t;
    while (i < limit) {
        while (i < limit && (isSpace(s[i]) || s[i] == '/')) ++i;
        if (i >= limit) return t;
        if (s[i] == '>') { t.name = name; t.length = i + 1 - at; return t; }
        const size_t keyAt = i;
        while (i < limit && !isSpace(s[i]) && s[i] != '=' && s[i] != '>' && s[i] != '/') ++i;
        if (i == keyAt) return t;
        const std::string key = lower(s.substr(keyAt, i - keyAt));
        std::string value;
        if (i < limit && s[i] == '=') {
            ++i;
            if (i < limit && (s[i] == '"' || s[i] == '\'')) {
                const size_t end = s.find(s[i], i + 1);
                if (end == sv::npos || end >= limit) return t;
                value = s.substr(i + 1, end - i - 1);
                i = end + 1;
            } else {
                const size_t valueAt = i;
                while (i < limit && !isSpace(s[i]) && s[i] != '>') ++i;
                value = s.substr(valueAt, i - valueAt);
            }
        }
        t.attrs.emplace(key, value);
    }
    return t;
}

// Index of the run of n backticks that closes the one before `from`, npos when there is none.
size_t closingTicks(sv s, size_t from, size_t n) {
    const size_t limit = std::min(s.size(), from + kMaxLookahead);
    for (size_t i = from; i < limit;) {
        if (s[i] != '`') { ++i; continue; }
        const size_t run = runLength(s, i);
        if (run == n) return i;
        i += run;
    }
    return sv::npos;
}

// Steps over an escape or a code span at s[i], so its characters are never delimiters.
bool skipLiteral(sv s, size_t& i) {
    if (s[i] == '\\' && i + 1 < s.size()) { i += 2; return true; }
    if (s[i] == '`') {
        const size_t n = runLength(s, i), end = closingTicks(s, i + n, n);
        i = end == sv::npos ? i + n : end + n;
        return true;
    }
    return false;
}

// Index of the `close` matching the `open` at s[at].
size_t matching(sv s, size_t at, char open, char close) {
    int depth = 0;
    const size_t limit = std::min(s.size(), at + kMaxLookahead);
    if (s.substr(at, limit - at).find(close) == sv::npos) return sv::npos;
    for (size_t i = at; i < limit;) {
        if (skipLiteral(s, i)) continue;
        if (s[i] == open) ++depth;
        else if (s[i] == close && --depth == 0) return i;
        ++i;
    }
    return sv::npos;
}

// Index of the n-character emphasis delimiter that closes one opened before `from`.
size_t closingEmphasis(sv s, size_t from, char c, size_t n) {
    const size_t limit = std::min(s.size(), from + kMaxLookahead);
    for (size_t i = from; i < limit;) {
        if (skipLiteral(s, i)) continue;
        if (s[i] != c) { ++i; continue; }
        const size_t run = runLength(s, i), end = i + run;
        const bool closes = i > from && !isSpace(s[i - 1]) &&
                            (c != '_' || end >= s.size() || !isAlnum(s[end]));
        if (closes && (run == n || (run == 3 && n < 3))) return end - n;
        i = end;
    }
    return sv::npos;
}

std::string unescape(sv s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && isPunct(s[i + 1])) { out += s[++i]; continue; }
        if (s[i] == '&')
            if (const size_t n = entity(s, i, out)) { i += n - 1; continue; }
        out += s[i];
    }
    return out;
}

// "(target "title")" at s[at]: the target, and where the text goes on.
bool linkTarget(sv s, size_t at, std::string& target, size_t& next) {
    const size_t end = matching(s, at, '(', ')');
    if (end == sv::npos) return false;
    sv inside = trim(s.substr(at + 1, end - at - 1));
    if (!inside.empty() && inside[0] == '<') {
        const size_t close = inside.find('>');
        if (close == sv::npos) return false;
        inside = inside.substr(1, close - 1);
    } else {
        size_t i = 0;
        while (i < inside.size() && !isSpace(inside[i])) ++i;
        inside = inside.substr(0, i);
    }
    target = unescape(inside);
    next = end + 1;
    return true;
}

float imageWidth(const Tag& t) {
    const auto it = t.attrs.find("width");
    if (it == t.attrs.end()) return 0.0f;
    const float w = (float)std::atof(it->second.c_str());
    if (w <= 0.0f) return 0.0f;
    return it->second.find('%') != std::string::npos ? -std::min(w, 100.0f) / 100.0f : w;
}

std::string plainText(const MdInline& spans) {
    std::string out;
    for (const auto& s : spans) out += s.lineBreak ? std::string(" ") : s.text;
    return out;
}

void parseInline(sv s, const MdSpan& style, const Refs& refs, int depth, MdInline& out) {
    const MdSpan base = style;
    MdSpan now = style;
    std::string text;
    const auto flush = [&] {
        if (text.empty()) return;
        MdSpan span = now;
        span.text = std::move(text);
        text.clear();
        out.push_back(std::move(span));
    };
    const auto breakLine = [&] {
        flush();
        MdSpan b;
        b.lineBreak = true;
        out.push_back(b);
    };
    for (size_t i = 0; i < s.size();) {
        const char c = s[i];
        if (c == '\\' && i + 1 < s.size() && isPunct(s[i + 1])) { text += s[i + 1]; i += 2; continue; }
        if (c == '\n') { breakLine(); ++i; continue; }
        if (c == '&') {
            if (const size_t n = entity(s, i, text)) { i += n; continue; }
        }
        if (c == '`') {
            const size_t n = runLength(s, i), end = closingTicks(s, i + n, n);
            if (end == sv::npos) { text.append(n, '`'); i += n; continue; }
            sv code = s.substr(i + n, end - i - n);
            if (code.size() > 2 && code.front() == ' ' && code.back() == ' ')
                code = code.substr(1, code.size() - 2);
            flush();
            MdSpan span = now;
            span.code = true;
            span.text = code;
            std::replace(span.text.begin(), span.text.end(), '\n', ' ');
            out.push_back(std::move(span));
            i = end + n;
            continue;
        }
        const bool picture = c == '!' && i + 1 < s.size() && s[i + 1] == '[';
        if ((c == '[' || picture) && depth < kMaxNesting) {
            const size_t open = picture ? i + 1 : i, close = matching(s, open, '[', ']');
            if (close != sv::npos) {
                const sv label = s.substr(open + 1, close - open - 1);
                std::string target;
                size_t next = close + 1;
                bool found = false;
                if (next < s.size() && s[next] == '(') found = linkTarget(s, next, target, next);
                if (!found) {
                    sv name = label;
                    if (next < s.size() && s[next] == '[') {
                        const size_t end = matching(s, next, '[', ']');
                        if (end != sv::npos) {
                            if (end > next + 1) name = s.substr(next + 1, end - next - 1);
                            next = end + 1;
                        }
                    }
                    const auto it = refs.find(lower(trim(name)));
                    if (it != refs.end()) { target = it->second; found = true; }
                }
                if (found) {
                    flush();
                    MdSpan inner = now;
                    if (picture) {
                        MdInline alt;
                        parseInline(label, MdSpan{}, refs, depth + 1, alt);
                        inner.text = plainText(alt);
                        inner.image = target;
                        out.push_back(std::move(inner));
                    } else {
                        inner.href = target;
                        parseInline(label, inner, refs, depth + 1, out);
                    }
                    i = next;
                    continue;
                }
            }
        }
        if (c == '<') {
            if (startsWith(s.substr(i), "<!--")) {
                const size_t end = s.find("-->", i + 4);
                i = end == sv::npos ? s.size() : end + 3;
                continue;
            }
            const sv rest = s.substr(i, kMaxLookahead);
            if (startsWith(rest, "<http://") || startsWith(rest, "<https://")) {
                const size_t end = rest.find('>');
                if (end != sv::npos && rest.substr(0, end).find(' ') == sv::npos) {
                    flush();
                    MdSpan link = now;
                    link.text = link.href = rest.substr(1, end - 1);
                    out.push_back(std::move(link));
                    i += end + 1;
                    continue;
                }
            }
            if (const Tag t = readTag(s, i); t.length) {
                const auto attr = [&](const char* key) {
                    const auto it = t.attrs.find(key);
                    return it == t.attrs.end() ? std::string() : unescape(it->second);
                };
                const auto set = [&](bool MdSpan::*flag) {
                    flush();
                    now.*flag = !t.closing || base.*flag;
                };
                if (t.name == "br" || t.name == "li" || t.name == "tr") {
                    if (!t.closing) breakLine();
                } else if (t.name == "img") {
                    flush();
                    MdSpan img = now;
                    img.image = attr("src");
                    img.text = attr("alt");
                    img.imageW = imageWidth(t);
                    if (!img.image.empty()) out.push_back(std::move(img));
                } else if (t.name == "a") {
                    flush();
                    now.href = t.closing ? base.href : attr("href");
                } else if (t.name == "b" || t.name == "strong" || t.name == "summary" ||
                           t.name == "th") {
                    set(&MdSpan::bold);
                } else if (t.name == "i" || t.name == "em") {
                    set(&MdSpan::italic);
                } else if (t.name == "code" || t.name == "kbd") {
                    set(&MdSpan::code);
                } else if (t.name == "s" || t.name == "del") {
                    set(&MdSpan::strike);
                } else if (t.name == "td" && t.closing) {
                    text += ' ';
                }
                i += t.length;
                continue;
            }
        }
        if (c == '~' && runLength(s, i) == 2 && depth < kMaxNesting) {
            const size_t end = s.substr(0, std::min(s.size(), i + kMaxLookahead)).find("~~", i + 2);
            if (end != sv::npos && end > i + 2) {
                flush();
                MdSpan inner = now;
                inner.strike = true;
                parseInline(s.substr(i + 2, end - i - 2), inner, refs, depth + 1, out);
                i = end + 2;
                continue;
            }
        }
        if (c == '*' || c == '_') {
            const size_t run = runLength(s, i), after = i + run;
            const bool opens = run <= 3 && after < s.size() && !isSpace(s[after]) &&
                               (c != '_' || i == 0 || !isAlnum(s[i - 1]));
            bool done = false;
            if (opens && depth < kMaxNesting) {
                // "***" opens both at once, or one around the other.
                static const size_t kTry[3][3] = {{1, 0, 0}, {2, 0, 0}, {3, 1, 2}};
                for (const size_t n : kTry[run - 1]) {
                    if (!n || done) continue;
                    const size_t end = closingEmphasis(s, i + n, c, n);
                    if (end == sv::npos) continue;
                    flush();
                    MdSpan inner = now;
                    if (n != 2) inner.italic = true;
                    if (n != 1) inner.bold = true;
                    parseInline(s.substr(i + n, end - i - n), inner, refs, depth + 1, out);
                    i = end + n;
                    done = true;
                }
            }
            if (!done) { text.append(run, c); i = after; }
            continue;
        }
        if (c == 'h' && now.href.empty() && (i == 0 || !isAlnum(s[i - 1])) &&
            (startsWith(s.substr(i), "http://") || startsWith(s.substr(i), "https://"))) {
            size_t end = i;
            while (end < s.size() && !isSpace(s[end]) && s[end] != '<') ++end;
            while (end > i && std::strchr(".,;:!?'\"*_)", s[end - 1])) {
                // A closing bracket belongs to the address when the address opened it.
                if (s[end - 1] == ')' && s.substr(i, end - i).find('(') != sv::npos) break;
                --end;
            }
            flush();
            MdSpan link = now;
            link.text = link.href = s.substr(i, end - i);
            out.push_back(std::move(link));
            i = end;
            continue;
        }
        text += c;
        ++i;
    }
    flush();
}

// ---- blocks -------------------------------------------------------------------

size_t indentOf(sv line) {
    size_t n = 0;
    while (n < line.size() && line[n] == ' ') ++n;
    return n;
}
bool blank(sv line) { return trim(line).empty(); }

bool isRule(sv line) {
    char mark = 0;
    int n = 0;
    for (char c : trim(line)) {
        if (c == ' ') continue;
        if ((c != '-' && c != '*' && c != '_') || (mark && c != mark)) return false;
        mark = c;
        ++n;
    }
    return n >= 3;
}

int headingLevel(sv line) {
    const sv t = trim(line);
    if (t.empty() || t[0] != '#' || indentOf(line) > 3) return 0;
    const size_t n = runLength(t, 0);
    return n <= 6 && (n == t.size() || t[n] == ' ') ? (int)n : 0;
}

// The fence characters a line opens code with, or "".
sv fenceOf(sv line) {
    const sv t = trim(line);
    if (t.size() < 3 || (t[0] != '`' && t[0] != '~')) return {};
    const size_t n = runLength(t, 0);
    if (n < 3 || (t[0] == '`' && t.find('`', n) != sv::npos)) return {};
    return t.substr(0, n);
}

struct ListMark { std::string marker; size_t content = 0; };   // content = 0: not a list item

ListMark listMark(sv line) {
    ListMark m;
    size_t i = indentOf(line);
    const size_t at = i;
    if (i >= line.size()) return m;
    if (line[i] == '-' || line[i] == '*' || line[i] == '+') {
        if (isRule(line)) return m;
        m.marker = "-";
        ++i;
    } else {
        while (i < line.size() && i - at < 9 && std::isdigit((unsigned char)line[i])) ++i;
        if (i == at || i >= line.size() || (line[i] != '.' && line[i] != ')')) return m;
        m.marker = std::string(line.substr(at, i - at)) + ".";
        ++i;
    }
    if (i < line.size() && line[i] != ' ') return m;
    const size_t gap = i < line.size() ? indentOf(line.substr(i)) : 0;
    m.content = i + (gap >= 1 && gap <= 4 ? gap : 1);
    return m;
}

std::vector<sv> tableCells(sv line) {
    line = trim(line);
    if (!line.empty() && line.front() == '|') line.remove_prefix(1);
    std::vector<sv> cells;
    size_t from = 0;
    for (size_t i = 0; i < line.size();) {
        if (skipLiteral(line, i)) continue;
        if (line[i] == '|') { cells.push_back(trim(line.substr(from, i - from))); from = i + 1; }
        ++i;
    }
    if (from < line.size() || cells.empty())
        cells.push_back(trim(line.substr(std::min(from, line.size()))));
    return cells;
}

// The row of dashes under a table's header: one alignment per column, empty when it is not one.
std::vector<char> tableAlign(sv line) {
    std::vector<char> out;
    if (line.find('-') == sv::npos || line.find('|') == sv::npos) return out;
    for (sv cell : tableCells(line)) {
        const bool l = !cell.empty() && cell.front() == ':', r = cell.size() > 1 && cell.back() == ':';
        cell = cell.substr(l, cell.size() - l - r);
        if (cell.empty() || cell.find_first_not_of('-') != sv::npos) return {};
        out.push_back(l && r ? 'c' : r ? 'r' : 'l');
    }
    return out;
}

// GitHub's heading id: lower case, punctuation dropped, spaces to hyphens.
std::string headingAnchor(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = (unsigned char)text[i];
        if (c == ' ') out += '-';
        else if (c == '-' || c == '_' || std::isalnum(c)) out += (char)std::tolower(c);
        else if (c == 0xC2 && i + 1 < text.size()) ++i;          // Latin-1 signs such as a middle dot
        else if (c == 0xE2 && i + 2 < text.size()) i += 2;       // dashes, quotes, arrows, symbols
        else if (c >= 0x80) out += (char)c;
    }
    return out;
}

struct Parser {
    Refs refs;
    std::vector<MdBlock> out;
    std::map<std::string, int> anchors;
    bool center = false;

    MdInline inlineOf(sv s) const {
        MdInline spans;
        parseInline(s, MdSpan{}, refs, 0, spans);
        return spans;
    }

    void heading(sv text, int level, int indent, int quote) {
        MdBlock b;
        b.kind = MdKind::Heading;
        b.level = level;
        b.indent = indent;
        b.quote = quote;
        b.center = center;
        b.spans = inlineOf(trim(text));
        b.anchor = headingAnchor(plainText(b.spans));
        const int seen = anchors[b.anchor]++;
        if (seen) b.anchor += "-" + std::to_string(seen);
        out.push_back(std::move(b));
    }

    // One run of text lines. HTML wrappers inside it set the alignment of what follows, and may
    // make it a heading.
    void paragraph(const std::vector<sv>& lines, int indent, int quote) {
        std::string text;
        for (size_t i = 0; i < lines.size(); ++i) {
            sv line = lines[i].substr(indentOf(lines[i]));
            const bool last = i + 1 == lines.size();
            bool hard = line.size() >= 2 && line.substr(line.size() - 2) == "  ";
            line = trim(line);
            if (!line.empty() && line.back() == '\\' && !last) { hard = true; line.remove_suffix(1); }
            text += line;
            if (!last) text += hard ? '\n' : ' ';
        }
        bool closes = false;
        int level = 0;
        for (size_t i = text.find('<'); i != std::string::npos; i = text.find('<', i + 1)) {
            const Tag t = readTag(text, i);
            if (!t.length) continue;
            const bool head = t.name.size() == 2 && t.name[0] == 'h' && t.name[1] >= '1' && t.name[1] <= '6';
            if (!head && t.name != "p" && t.name != "div") continue;
            if (t.closing) { closes = true; continue; }
            if (head) level = t.name[1] - '0';
            const auto align = t.attrs.find("align");
            center = align != t.attrs.end() && lower(align->second) == "center";
        }
        MdInline spans = inlineOf(text);
        while (!spans.empty() && (spans.front().lineBreak || (spans.front().image.empty() && trim(spans.front().text).empty())))
            spans.erase(spans.begin());
        if (!spans.empty()) {
            if (level) {
                heading(text, level, indent, quote);
            } else {
                MdBlock b;
                b.indent = indent;
                b.quote = quote;
                b.center = center;
                b.spans = std::move(spans);
                out.push_back(std::move(b));
            }
        }
        if (closes) center = false;
    }

    void code(const std::vector<sv>& lines, int indent, int quote) {
        MdBlock b;
        b.kind = MdKind::Code;
        b.indent = indent;
        b.quote = quote;
        for (size_t i = 0; i < lines.size(); ++i) { if (i) b.code += '\n'; b.code += lines[i]; }
        out.push_back(std::move(b));
    }

    void blocks(const std::vector<sv>& lines, int indent, int quote) {
        std::vector<sv> para;
        const auto flush = [&] {
            if (!para.empty()) paragraph(para, indent, quote);
            para.clear();
        };
        const bool nest = indent + quote < kMaxNesting;
        for (size_t i = 0; i < lines.size();) {
            const sv line = lines[i];
            if (blank(line)) { flush(); ++i; continue; }

            if (const sv fence = fenceOf(line); !fence.empty()) {
                flush();
                const size_t strip = indentOf(line);
                std::vector<sv> body;
                for (++i; i < lines.size(); ++i) {
                    const sv end = trim(lines[i]);
                    if (end.size() >= fence.size() && end[0] == fence[0] && runLength(end, 0) == end.size()) break;
                    body.push_back(lines[i].substr(std::min(strip, indentOf(lines[i]))));
                }
                if (i < lines.size()) ++i;
                code(body, indent, quote);
                continue;
            }
            if (para.empty() && indentOf(line) >= 4) {
                std::vector<sv> body;
                for (; i < lines.size() && (blank(lines[i]) || indentOf(lines[i]) >= 4); ++i)
                    body.push_back(lines[i].substr(std::min<size_t>(4, lines[i].size())));
                while (blank(body.back())) body.pop_back();
                code(body, indent, quote);
                continue;
            }
            if (const int level = headingLevel(line)) {
                flush();
                sv text = trim(trim(line).substr((size_t)level));
                const size_t last = text.find_last_not_of('#');
                if (last == sv::npos) text = {};
                else if (last + 1 < text.size() && text[last] == ' ') text = trim(text.substr(0, last));
                heading(text, level, indent, quote);
                ++i;
                continue;
            }
            if (!para.empty() && indentOf(line) < 4) {
                const sv t = trim(line);
                if ((t[0] == '=' || t[0] == '-') && runLength(t, 0) == t.size()) {
                    std::string text;
                    for (const sv p : para) { if (!text.empty()) text += ' '; text += trim(p); }
                    para.clear();
                    heading(text, t[0] == '=' ? 1 : 2, indent, quote);
                    ++i;
                    continue;
                }
            }
            if (isRule(line)) {
                flush();
                MdBlock b;
                b.kind = MdKind::Rule;
                b.indent = indent;
                b.quote = quote;
                out.push_back(std::move(b));
                ++i;
                continue;
            }
            if (trim(line)[0] == '>' && nest) {
                flush();
                std::vector<std::string> own;   // an alert's title replaces its "[!NOTE]" line
                std::vector<sv> inner;
                for (; i < lines.size() && !blank(lines[i]); ++i) {
                    sv t = trim(lines[i]);
                    if (t[0] == '>') {
                        t = lines[i].substr(lines[i].find('>') + 1);
                        if (!t.empty() && t[0] == ' ') t.remove_prefix(1);
                    } else if (listMark(lines[i]).content || headingLevel(lines[i]) ||
                               !fenceOf(lines[i]).empty()) {
                        break;
                    }
                    inner.push_back(t);
                }
                const sv first = trim(inner[0]);
                if (first.size() > 4 && startsWith(first, "[!") && first.back() == ']') {
                    std::string title = lower(first.substr(2, first.size() - 3));
                    title[0] = (char)std::toupper((unsigned char)title[0]);
                    own.push_back("**" + title + "**");
                    inner[0] = own[0];
                    inner.insert(inner.begin() + 1, sv());
                }
                blocks(inner, indent, quote + 1);
                continue;
            }
            const ListMark mark = listMark(line);
            // Only "1." may interrupt a paragraph, so a line that starts with a year stays text.
            if (mark.content && nest && (para.empty() || mark.marker == "-" || mark.marker == "1.")) {
                flush();
                std::vector<sv> inner;
                sv first = line.substr(std::min(mark.content, line.size()));
                std::string marker = mark.marker;
                if (first.size() >= 3 && first[0] == '[' && first[2] == ']' &&
                    (first.size() == 3 || first[3] == ' ') && std::strchr(" xX", first[1])) {
                    marker = first[1] == ' ' ? "[ ]" : "[x]";
                    first.remove_prefix(std::min<size_t>(4, first.size()));
                }
                inner.push_back(first);
                for (++i; i < lines.size(); ++i) {
                    if (blank(lines[i])) {
                        // A blank line stays in the item only when the next text is indented under it.
                        size_t next = i + 1;
                        while (next < lines.size() && blank(lines[next])) ++next;
                        if (next >= lines.size() || indentOf(lines[next]) < mark.content) break;
                        inner.push_back(sv());
                    } else if (indentOf(lines[i]) >= mark.content) {
                        inner.push_back(lines[i].substr(mark.content));
                    } else if (blank(inner.back()) || listMark(lines[i]).content ||
                               headingLevel(lines[i]) || !fenceOf(lines[i]).empty() ||
                               trim(lines[i])[0] == '>' || isRule(lines[i])) {
                        break;
                    } else {
                        inner.push_back(trim(lines[i]));
                    }
                }
                const size_t at = out.size();
                blocks(inner, indent + 1, quote);
                if (at == out.size() || !out[at].marker.empty() || out[at].kind == MdKind::Table ||
                    out[at].kind == MdKind::Code || out[at].indent != indent + 1) {
                    MdBlock b;
                    b.indent = indent + 1;
                    b.quote = quote;
                    out.insert(out.begin() + (std::ptrdiff_t)at, std::move(b));
                }
                out[at].marker = marker;
                continue;
            }
            if (i + 1 < lines.size() && line.find('|') != sv::npos) {
                const std::vector<char> align = tableAlign(lines[i + 1]);
                const std::vector<sv> head = tableCells(line);
                if (!align.empty() && align.size() == head.size()) {
                    flush();
                    MdBlock b;
                    b.kind = MdKind::Table;
                    b.indent = indent;
                    b.quote = quote;
                    b.align = align;
                    const auto add = [&](const std::vector<sv>& cells) {
                        std::vector<MdInline> row(align.size());
                        for (size_t c = 0; c < row.size() && c < cells.size(); ++c) {
                            // "\|" is how a cell spells a bar, also inside code.
                            std::string cell(cells[c]);
                            for (size_t p = cell.find("\\|"); p != std::string::npos; p = cell.find("\\|", p + 1))
                                cell.erase(p, 1);
                            row[c] = inlineOf(cell);
                        }
                        b.rows.push_back(std::move(row));
                    };
                    add(head);
                    for (i += 2; i < lines.size() && lines[i].find('|') != sv::npos; ++i)
                        add(tableCells(lines[i]));
                    out.push_back(std::move(b));
                    continue;
                }
            }
            para.push_back(line);
            ++i;
        }
        flush();
    }
};

}  // namespace

std::vector<MdBlock> parseMarkdown(const std::string& text) {
    // Lines with leading tabs as spaces; comments and link definitions taken out. Code keeps both.
    std::vector<std::string> lines;
    Parser parser;
    std::string fence;
    bool comment = false;
    for (size_t at = startsWith(text, "\xEF\xBB\xBF") ? 3 : 0; at <= text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        sv raw = sv(text).substr(at, end - at);
        at = end + 1;
        if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1);
        std::string line;
        size_t i = 0;
        for (; i < raw.size() && (raw[i] == ' ' || raw[i] == '\t'); ++i)
            line.append(raw[i] == '\t' ? 4 - line.size() % 4 : 1, ' ');
        line += raw.substr(i);

        const sv mark = fenceOf(line);
        if (!fence.empty()) {
            if (!mark.empty() && mark[0] == fence[0] && mark.size() >= fence.size() && trim(line) == mark)
                fence.clear();
            lines.push_back(std::move(line));
            continue;
        }
        if (comment) {
            const size_t close = line.find("-->");
            if (close == std::string::npos) continue;
            comment = false;
            line.erase(0, close + 3);
            if (blank(line)) continue;
        } else if (!mark.empty()) {
            fence = mark;
        } else if (startsWith(trim(line), "<!--") && line.find("-->") == std::string::npos) {
            comment = true;
            continue;
        } else if (const sv t = trim(line); t.size() > 4 && t[0] == '[' && indentOf(line) < 4) {
            const size_t close = t.find("]:");
            if (close != sv::npos && close > 1 && t[1] != '^' && t.find(']') == close) {
                sv target = trim(t.substr(close + 2));
                target = target.substr(0, target.find(' '));
                if (target.size() > 2 && target.front() == '<' && target.back() == '>')
                    target = target.substr(1, target.size() - 2);
                if (!target.empty()) {
                    parser.refs.emplace(lower(trim(t.substr(1, close - 1))), unescape(target));
                    continue;
                }
            }
        }
        lines.push_back(std::move(line));
    }
    parser.blocks(std::vector<sv>(lines.begin(), lines.end()), 0, 0);
    return std::move(parser.out);
}

MdTarget resolveMarkdownLink(const std::string& baseFile, const std::string& href) {
    MdTarget t;
    const std::string low = lower(href);
    if (startsWith(low, "http://") || startsWith(low, "https://")) {
        t.kind = MdTarget::Url;
        t.path = href;
        return t;
    }
    // Any other scheme (mailto:, file:, C:) and "//host" are not files of this repository.
    const size_t colon = href.find(':');
    if (href.empty() || startsWith(href, "//") || href.find('\\') != std::string::npos ||
        (colon != std::string::npos && colon < href.find_first_of("/#?")))
        return t;

    const auto decode = [](sv s) {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) &&
                std::isxdigit((unsigned char)s[i + 2])) {
                out += (char)std::strtol(std::string(s.substr(i + 1, 2)).c_str(), nullptr, 16);
                i += 2;
            } else {
                out += s[i];
            }
        }
        return out;
    };
    const size_t hash = href.find('#');
    if (hash != std::string::npos) t.anchor = lower(decode(sv(href).substr(hash + 1)));
    const std::string rel = decode(sv(href).substr(0, std::min(hash, href.find('?'))));
    if (rel.empty()) {
        t.kind = MdTarget::File;
        t.path = baseFile;
        return t;
    }
    // "/docs/x" counts from the repository's top folder, as on GitHub.
    const size_t slash = baseFile.rfind('/');
    const std::string joined =
        rel[0] == '/' || slash == std::string::npos ? rel : baseFile.substr(0, slash + 1) + rel;
    std::vector<std::string> parts;
    for (size_t at = 0; at <= joined.size();) {
        const size_t end = std::min(joined.find('/', at), joined.size());
        const std::string part = joined.substr(at, end - at);
        at = end + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (parts.empty()) return MdTarget{};
            parts.pop_back();
        } else if (part.find_first_of(sv("\\:\0", 3)) != std::string::npos) {
            return MdTarget{};   // would leave the folder on Windows once decoded
        } else {
            parts.push_back(part);
        }
    }
    t.kind = MdTarget::File;
    for (const auto& p : parts) t.path += (t.path.empty() ? "" : "/") + p;
    return t;
}

}  // namespace ui
