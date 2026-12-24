// agent_text — see agent_text.h for why this is its own GL-free translation unit.
#include "agent_text.h"

#include "ui/glyph_ranges.h"

#include <cctype>

namespace ui {

// ===========================================================================================
// 1. opaque engine doc ids
// ===========================================================================================

namespace {

inline bool isHexDigit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// What may NOT sit against a doc id if it is to count as a whole token: "mydoc-camera-eye" and
// "doc-cpp39x" are left alone, while '"', '(', ' ', ',', '{' and ':' are boundaries.
inline bool isTokenChar(char c) {
    return std::isalnum((unsigned char)c) != 0 || c == '_' || c == '-';
}

struct DocIdToken {
    size_t begin = 0, end = 0;
    bool numbered = false;  // "doc-cpp00000039", from a version that numbered its documents
};

// The next whole-token doc id at or after `from`.
bool nextDocId(const std::string& s, size_t from, DocIdToken& found) {
    for (size_t i = s.find("doc", from); i != std::string::npos; i = s.find("doc", i + 3)) {
        if ((i > 0 && isTokenChar(s[i - 1])) || i + 4 >= s.size()) continue;
        if (s[i + 3] != '-' && s[i + 3] != '_') continue;
        size_t end = i + 4;
        while (end < s.size() && isTokenChar(s[end])) ++end;
        while (end > i + 4 && s[end - 1] == '-') --end;
        size_t hex = i + 7;
        if (s.compare(i + 4, 3, "cpp") == 0)
            while (hex < end && isHexDigit(s[hex])) ++hex;
        const bool numbered = hex == end && end > i + 7;
        bool named = s[i + 3] == '-' && end > i + 4;
        for (size_t k = i + 4; k < end && named; ++k)
            named = (s[k] >= 'a' && s[k] <= 'z') || (s[k] >= '0' && s[k] <= '9') || s[k] == '-';
        if (!numbered && !named) continue;
        found = {i, end, numbered};
        return true;
    }
    return false;
}

bool endsWith(const std::string& s, const std::string& tail) {
    return tail.size() <= s.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// Whether the token fills a field that holds an id: all of a tool card's target, or the value of
// a "doc_id" argument. In a sentence "doc-string" may be an ordinary word.
bool isIdField(const std::string& s, const DocIdToken& id) {
    if (id.begin == 0 && id.end == s.size()) return true;
    if (id.begin == 0 || s[id.begin - 1] != '"' || id.end >= s.size() || s[id.end] != '"')
        return false;
    size_t key = id.begin - 1;
    while (key > 0 && (s[key - 1] == ' ' || s[key - 1] == ':')) --key;
    return key >= 7 && s.compare(key - 7, 7, "doc_id\"") == 0;
}

}  // namespace

std::string substituteDocIds(const std::string& text,
                             const std::function<std::string(const std::string&)>& resolve) {
    DocIdToken id;
    if (!resolve || !nextDocId(text, 0, id)) return text;

    std::string out;
    size_t copied = 0;
    do {
        std::string label = resolve(text.substr(id.begin, id.end - id.begin));
        if (label.empty() && !id.numbered) {
            if (!isIdField(text, id)) continue;
            label = text.substr(id.begin + 4, id.end - id.begin - 4);  // the part's own name
        }

        size_t begin = id.begin, end = id.end;
        const bool ticks = begin > 0 && text[begin - 1] == '`' && end < text.size() && text[end] == '`';
        if (ticks) { --begin; ++end; }
        // "Mouthpiece (doc-mouthpiece)": the name is there already, so drop the parenthesis.
        if (begin > copied + 2 && text[begin - 1] == '(' && text[begin - 2] == ' ' &&
            end < text.size() && text[end] == ')') {
            const std::string before = out + text.substr(copied, begin - 2 - copied);
            const std::string plain = label.rfind("AI: ", 0) == 0 ? label.substr(4) : label;
            if (id.numbered || endsWith(before, plain)) {
                out.append(text, copied, begin - 2 - copied);
                copied = end + 1;
                continue;
            }
        }
        // Nothing open answers to a number from an earlier version; it tells the reader nothing.
        if (label.empty()) label = "a closed part";
        out.append(text, copied, begin - copied);
        out += label;
        copied = end;
    } while (nextDocId(text, id.end, id));

    if (copied == 0) return text;
    out.append(text, copied, std::string::npos);
    return out;
}

// ===========================================================================================
// 2. codepoints the font atlas has no glyph for
// ===========================================================================================

namespace {

// Uncovered codepoints worth spelling out rather than dropping to '?'. Kept ASCII on purpose:
// an ASCII replacement is covered by definition and cannot itself need folding.
struct GlyphFold { unsigned cp; const char* repl; };
const GlyphFold kFolds[] = {
    {0x2190, "<-"},  {0x2191, "^"},   {0x2192, "->"},  {0x2193, "v"},   {0x2194, "<->"},
    {0x21A6, "|->"}, {0x21D0, "<="},  {0x21D2, "=>"},  {0x21D4, "<=>"},
    {0x2208, "in"},  {0x2209, "!in"}, {0x2211, "sum"}, {0x2212, "-"},   {0x2213, "-+"},
    {0x221A, "sqrt"},{0x221E, "inf"}, {0x2248, "~"},   {0x2260, "!="},  {0x2264, "<="},
    {0x2265, ">="},
    // Box drawing: the light forms the harness uses for rules and trees.
    {0x2500, "-"},   {0x2501, "-"},   {0x2502, "|"},   {0x2503, "|"},
    {0x2504, "-"},   {0x2505, "-"},   {0x2506, "|"},   {0x2507, "|"},
    {0x2508, "-"},   {0x2509, "-"},   {0x250A, "|"},   {0x250B, "|"},
    {0x254C, "-"},   {0x254D, "-"},   {0x254E, "|"},   {0x254F, "|"},
    // Marks the harness uses for pass/fail.
    {0x2713, "ok"},  {0x2714, "ok"},  {0x2717, "x"},   {0x2718, "x"},
    {0x2705, "ok"},  {0x274C, "x"},   {0x26A0, "!"},
    {0x2126, "ohm"},
};

// Greek letters. The shipped context packs under services/agent/advisor/context_packs/ are
// MODEL-facing engineering prose and legitimately use them — eps strain (snap_fit.md), delta
// deflection, theta bend angle (sheet_bend.md), rho density, alpha CTE (material_props.md), pi.
// None are in the atlas, and dropping one silently turns "eps < 0.002" into " < 0.002", so each
// folds to its spelled-out name instead.
//
// Indexed off the block base, so the tables must stay 25 wide and in codepoint order.
const char* kGreekLower[25] = {   // U+03B1 alpha .. U+03C9 omega
    "alpha", "beta", "gamma", "delta", "eps", "zeta", "eta", "theta", "iota", "kappa",
    "lambda", "mu", "nu", "xi", "omicron", "pi", "rho", "sigma", "sigma", "tau",
    "upsilon", "phi", "chi", "psi", "omega",
};
const char* kGreekUpper[25] = {   // U+0391 Alpha .. U+03A9 Omega; U+03A2 is unassigned
    "Alpha", "Beta", "Gamma", "Delta", "Eps", "Zeta", "Eta", "Theta", "Iota", "Kappa",
    "Lambda", "Mu", "Nu", "Xi", "Omicron", "Pi", "Rho", nullptr, "Sigma", "Tau",
    "Upsilon", "Phi", "Chi", "Psi", "Omega",
};

const char* greekFold(unsigned cp) {
    if (cp >= 0x03B1 && cp <= 0x03C9) return kGreekLower[cp - 0x03B1];
    if (cp >= 0x0391 && cp <= 0x03A9) return kGreekUpper[cp - 0x0391];
    return nullptr;
}

// Ranges folded wholesale after the table above misses. Order matters only in that these are
// checked last.
const char* rangeFold(unsigned cp) {
    if (cp >= 0x2500 && cp <= 0x257F) return "+";   // remaining box-drawing joints/corners
    if (cp >= 0x2580 && cp <= 0x259F) return "#";   // block elements (progress bars)
    if (cp >= 0x25A0 && cp <= 0x25FF) return "*";   // geometric shapes (bullets, arrowheads)
    if (cp >= 0x2190 && cp <= 0x21FF) return "->";  // remaining arrows: direction is the meaning
    return nullptr;
}

// Decode one UTF-8 scalar at *i*. On success advances *i* and returns true. On any malformed or
// truncated sequence, advances *i* by exactly one byte and returns false (the caller emits '?').
bool decodeUtf8(const std::string& s, size_t& i, unsigned& cp) {
    const unsigned char b0 = (unsigned char)s[i];
    size_t need;
    unsigned acc;
    if (b0 < 0x80)                       { cp = b0; ++i; return true; }
    else if ((b0 & 0xE0) == 0xC0)        { need = 1; acc = b0 & 0x1Fu; }
    else if ((b0 & 0xF0) == 0xE0)        { need = 2; acc = b0 & 0x0Fu; }
    else if ((b0 & 0xF8) == 0xF0)        { need = 3; acc = b0 & 0x07u; }
    else                                 { ++i; return false; }   // stray continuation / 0xF8+
    if (i + need >= s.size()) { ++i; return false; }               // truncated
    for (size_t k = 1; k <= need; ++k) {
        const unsigned char bk = (unsigned char)s[i + k];
        if ((bk & 0xC0) != 0x80) { ++i; return false; }
        acc = (acc << 6) | (bk & 0x3Fu);
    }
    // Overlong, surrogate and out-of-range encodings are malformed too.
    static const unsigned kMin[4] = {0, 0x80, 0x800, 0x10000};
    if (acc < kMin[need] || acc > 0x10FFFFu || (acc >= 0xD800u && acc <= 0xDFFFu)) {
        ++i;
        return false;
    }
    cp = acc;
    i += need + 1;
    return true;
}

}  // namespace

bool atlasCovers(unsigned cp) {
    if (glyphs::inAtlas(cp)) return true;
    // Tab / newline are not in any range but are layout, not glyphs — ImGui handles them.
    return cp == '\n' || cp == '\t' || cp == '\r' || cp == 0x1E;
}

std::string foldToAtlasGlyphs(const std::string& text) {
    // Fast path: pure ASCII (below 0x80) is entirely inside 0x0020-0x00FF plus the control
    // characters atlasCovers() waves through, so there is nothing to rewrite.
    bool hasHighByte = false;
    for (unsigned char c : text)
        if (c >= 0x80) { hasHighByte = true; break; }
    if (!hasHighByte) return text;

    std::string out;
    out.reserve(text.size() + 16);
    size_t i = 0;
    while (i < text.size()) {
        const size_t start = i;
        unsigned cp = 0;
        if (!decodeUtf8(text, i, cp)) { out += '?'; continue; }   // malformed byte
        if (cp < 0x80 || atlasCovers(cp)) {
            out.append(text, start, i - start);                   // keep the original bytes
            continue;
        }
        const char* repl = nullptr;
        for (const GlyphFold& f : kFolds)
            if (f.cp == cp) { repl = f.repl; break; }
        if (!repl) repl = greekFold(cp);
        if (!repl) repl = rangeFold(cp);
        if (repl) { out += repl; continue; }
        // Circled latin capitals (U+24B6..U+24CF) — drawing_standards.md marks projection and
        // datum callouts with them. Spelling the letter out beats dropping it to notdef.
        if (cp >= 0x24B6 && cp <= 0x24CF) {
            out += '(';
            out += (char)('A' + (int)(cp - 0x24B6));
            out += ')';
            continue;
        }
        out += '?';                                               // no mapping -> notdef stand-in
    }
    return out;
}

bool agentTextMayChange(const std::string& text) {
    DocIdToken id;
    if (nextDocId(text, 0, id)) return true;
    for (size_t i = 0; i < text.size();) {
        if ((unsigned char)text[i] < 0x80) { ++i; continue; }
        unsigned cp = 0;
        if (!decodeUtf8(text, i, cp) || !atlasCovers(cp)) return true;
    }
    return false;
}

}  // namespace ui
