// test_agent_text.cpp — ctest for the copilot's agent-authored-text sanitizers
// (ui::substituteDocIds / ui::foldToAtlasGlyphs). Links the REAL implementation
// (src/ui/copilot/agent_text.cpp), not a copy of it — no GL context, no ImGui, no AppState.
//
// Regressions under test, both from one live session (2026-07-28):
//
//  1. The user opened a part off disk and asked the agent to pocket it. The copilot tool-call
//     card rendered the raw call arguments —
//         {"doc_id": "doc-cpp00000039", "ops": [...]}
//     — so the part's NAME was replaced, on screen, by an opaque engine id.
//  2. The same card's header read "DevicePocket ? MouthpieceSlot ?+2 more". Those '?' are
//     U+2192 RIGHTWARDS ARROW drawn as notdef: the atlas table (ui/glyph_ranges.h) does not request
//     the arrows block, and services/agent/agent_events.py joins tool-card targets with " -> ".
//
// Acceptance:
//   ✓ an id becomes the part's name, in prose and inside a JSON string value
//   ✓ `Name (id)` becomes `Name`
//   ✓ a readable id of a part that is not open stays; a numbered one from an old chat does not
//   ✓ part of a longer word is left alone
//   ✓ a second pass changes nothing
//   ✓ the live header string folds to something with no '?'
//   ✓ covered glyphs (· — … ⌀) survive untouched; emoji/CJK degrade to '?'
//   ✓ pure ASCII is byte-identical
//   ✓ malformed UTF-8 does not crash and yields valid UTF-8
//   ✓ every codepoint the atlas loads survives the fold; its neighbours outside the table do not

#include "ui/copilot/agent_text.h"

#include <cstdio>
#include <map>
#include <string>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        std::string _a = (a);                                                    \
        std::string _b = (b);                                                    \
        if (_a != _b) {                                                          \
            std::printf("FAIL %s:%d: %s == %s\n  got: [%s]\n  want:[%s]\n",      \
                        __FILE__, __LINE__, #a, #b, _a.c_str(), _b.c_str());     \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

// ---- 1. doc-id substitution ----------------------------------------------------------------

// The tab table the GUI resolver reads: an id with no tab yields "".
static std::map<std::string, std::string> g_tabs;
static std::string resolve(const std::string& id) {
    auto it = g_tabs.find(id);
    return it == g_tabs.end() ? std::string() : it->second;
}

static void test_single_id_in_prose() {
    g_tabs = {{"doc-mouthpiece", "Mouthpiece"}};
    CHECK_EQ(ui::substituteDocIds("Adding a pocket to doc-mouthpiece now.", resolve),
             "Adding a pocket to Mouthpiece now.");
    CHECK_EQ(ui::substituteDocIds("target: doc-mouthpiece", resolve), "target: Mouthpiece");
    CHECK_EQ(ui::substituteDocIds("doc-mouthpiece rebuilt", resolve), "Mouthpiece rebuilt");
}

static void test_json_string_value_stays_quoted() {
    g_tabs = {{"doc-mouthpiece", "Mouthpiece"}};
    CHECK_EQ(ui::substituteDocIds(
                 "{\"doc_id\": \"doc-mouthpiece\", \"ops\": [{\"op\": \"pocket\"}]}", resolve),
             "{\"doc_id\": \"Mouthpiece\", \"ops\": [{\"op\": \"pocket\"}]}");
}

static void test_two_ids_resolve_independently() {
    g_tabs = {{"doc-mouthpiece", "Mouthpiece"}, {"doc-mouthpiece-2", "Housing"}};
    CHECK_EQ(ui::substituteDocIds("copy doc-mouthpiece into doc-mouthpiece-2", resolve),
             "copy Mouthpiece into Housing");
}

static void test_name_already_given_is_not_repeated() {
    g_tabs = {{"doc-mouthpiece", "AI: Mouthpiece"}};
    CHECK_EQ(ui::substituteDocIds("Saved Mouthpiece (doc-mouthpiece).", resolve), "Saved Mouthpiece.");
    CHECK_EQ(ui::substituteDocIds("Saved Mouthpiece (`doc-mouthpiece`).", resolve), "Saved Mouthpiece.");
    CHECK_EQ(ui::substituteDocIds("Saved it (doc-mouthpiece).", resolve), "Saved it (AI: Mouthpiece).");
    CHECK_EQ(ui::substituteDocIds("Saved Mouthpiece (doc-cpp00000039).", resolve), "Saved Mouthpiece.");
}

static void test_id_without_an_open_part() {
    g_tabs.clear();
    // The name is in the id, and it can be an ordinary word: leave it.
    CHECK_EQ(ui::substituteDocIds("see doc-camera-eye and the doc-string", resolve),
             "see doc-camera-eye and the doc-string");
    // Chats kept from earlier versions.
    // A field that can only hold an id shows the name inside it.
    CHECK_EQ(ui::substituteDocIds("doc-camera-eye", resolve), "camera-eye");
    CHECK_EQ(ui::substituteDocIds("{\"doc_id\":\"doc-camera-eye\",\"note\":\"doc-string\"}", resolve),
             "{\"doc_id\":\"camera-eye\",\"note\":\"doc-string\"}");
    CHECK_EQ(ui::substituteDocIds("{\"doc_id\": \"doc-cpp0000003a\"}", resolve),
             "{\"doc_id\": \"a closed part\"}");
    CHECK_EQ(ui::substituteDocIds("doc-cpp00000039 vs doc_cpp0000003a", resolve),
             "a closed part vs a closed part");
}

static void test_no_match_returned_unchanged() {
    g_tabs = {{"doc-mouthpiece", "Mouthpiece"}};
    const std::string in = "{\"name\": \"DevicePocket\", \"doc_id\": 72, \"doc\": \"doc-\"}";
    CHECK_EQ(ui::substituteDocIds(in, resolve), in);
    CHECK(!ui::agentTextMayChange(in));
}

static void test_whole_token_only() {
    g_tabs = {{"doc-widget", "Widget"}};
    for (const char* text : {"mydoc-widget", "part-doc-widget", "doc-widget_old", "doc-Widget",
                             "the doc-widgets"})
        CHECK_EQ(ui::substituteDocIds(text, resolve), text);
    CHECK_EQ(ui::substituteDocIds("[doc-widget]", resolve), "[Widget]");
    CHECK_EQ(ui::substituteDocIds("doc-widget - done", resolve), "Widget - done");
}

static void test_empty_input() {
    g_tabs = {{"doc-mouthpiece", "Mouthpiece"}};
    CHECK_EQ(ui::substituteDocIds("", resolve), "");
    CHECK_EQ(ui::substituteDocIds("doc", resolve), "doc");
    CHECK_EQ(ui::substituteDocIds("doc-mouthpiece",
                                  std::function<std::string(const std::string&)>()),
             "doc-mouthpiece");
    CHECK_EQ(ui::foldToAtlasGlyphs(""), "");
}

static void test_second_pass_changes_nothing() {
    g_tabs = {{"doc-mouthpiece", "Mouthpiece"}};
    const std::string once = ui::substituteDocIds("act on doc-mouthpiece (doc-cpp12)", resolve);
    CHECK_EQ(ui::substituteDocIds(once, resolve), once);
}

// ---- 2. atlas glyph folding ------------------------------------------------------------------

static void test_live_arrow_header_has_no_notdef() {
    // The exact string from the user's screenshot (agent_events.py joins targets with " → "
    // and appends " → +N more"). It rendered as "DevicePocket ? MouthpieceSlot ?+2 more".
    const std::string live = "DevicePocket \xE2\x86\x92 MouthpieceSlot \xE2\x86\x92 +2 more";
    const std::string out  = ui::foldToAtlasGlyphs(live);
    CHECK_EQ(out, "DevicePocket -> MouthpieceSlot -> +2 more");
    CHECK(out.find('?') == std::string::npos);
    // Every byte is now ASCII, so every byte has a glyph.
    for (unsigned char c : out) CHECK(ui::atlasCovers(c));
}

static void test_covered_glyphs_survive() {
    // · U+00B7, — U+2014, … U+2026, ⌀ U+2300 (CADSymbols), ° U+00B0, Ø U+00D8, ∅ U+2205.
    const std::string in = "a \xC2\xB7 b \xE2\x80\x94 c \xE2\x80\xA6 \xE2\x8C\x80 90\xC2\xB0 "
                           "\xC3\x98 \xE2\x88\x85";
    CHECK_EQ(ui::foldToAtlasGlyphs(in), in);
}

static void test_uncovered_degrades_to_question_mark() {
    // Emoji (U+1F600, 4-byte) and CJK (U+4E2D, 3-byte) have no glyph and no sensible mapping.
    CHECK_EQ(ui::foldToAtlasGlyphs("ok \xF0\x9F\x98\x80 done"), "ok ? done");
    CHECK_EQ(ui::foldToAtlasGlyphs("\xE4\xB8\xAD\xE6\x96\x87"), "??");
    // …but the string around them is intact and the mapped symbols still map.
    CHECK_EQ(ui::foldToAtlasGlyphs("w \xE2\x89\xA5 5 \xE2\x89\xA4 9 \xE2\x89\xA0 0 "
                                   "\xE2\x89\x88 4 \xE2\x9C\x93 \xE2\x9C\x97 "
                                   "x \xE2\x88\x88 S \xE2\x87\x92 y \xE2\x86\x94 z "
                                   "\xE2\x88\x92 1 \xE2\x94\x80 \xE2\x94\x82"),
             "w >= 5 <= 9 != 0 ~ 4 ok x x in S => y <-> z - 1 - |");
}

// The Settings → AI → Rules tab shows context-pack bodies straight off disk
// (services/agent/advisor/context_packs/*.md). Those are MODEL-facing engineering prose and use
// Greek notation on purpose, so the fold — not the source — is what makes them legible.
static void test_greek_engineering_notation() {
    // eps U+03B5 (snap_fit.md strain limit) — the case that must not silently vanish.
    CHECK_EQ(ui::foldToAtlasGlyphs("\xCE\xB5 < 0.002"), "eps < 0.002");
    // delta U+03B4 deflection, theta U+03B8 bend angle, rho U+03C1 density, alpha U+03B1 CTE,
    // pi U+03C0, sigma U+03C3, mu U+03BC, lambda U+03BB, omega U+03C9.
    CHECK_EQ(ui::foldToAtlasGlyphs("\xCE\xB4 \xCE\xB8 \xCF\x81 \xCE\xB1 \xCF\x80 "
                                   "\xCF\x83 \xCE\xBC \xCE\xBB \xCF\x89"),
             "delta theta rho alpha pi sigma mu lambda omega");
    // Final sigma U+03C2 reads as sigma too.
    CHECK_EQ(ui::foldToAtlasGlyphs("\xCF\x82"), "sigma");
    // Capitals: Delta U+0394 (dfm_pre_op.md / press_fit.md), Sigma U+03A3, Omega U+03A9.
    CHECK_EQ(ui::foldToAtlasGlyphs("\xCE\x94T \xCE\xA3 \xCE\xA9"), "DeltaT Sigma Omega");
    // U+2126 OHM SIGN is the electrical unit, not a letter.
    CHECK_EQ(ui::foldToAtlasGlyphs("470 \xE2\x84\xA6"), "470 ohm");
    // A real pack line: every byte ASCII afterwards, and no character was dropped to nothing.
    const std::string line = "strain \xCE\xB5 \xE2\x89\xA4 0.02, \xCE\xB4 = 1.5 \xC3\x97 t";
    const std::string out  = ui::foldToAtlasGlyphs(line);
    CHECK_EQ(out, "strain eps <= 0.02, delta = 1.5 \xC3\x97 t");   // x U+00D7 IS covered
    CHECK(out.find('?') == std::string::npos);
}

static void test_circled_capitals_spell_their_letter() {
    // drawing_standards.md: (P) U+24C5, (F) U+24BB, (C) U+24B8.
    CHECK_EQ(ui::foldToAtlasGlyphs("\xE2\x93\x85 \xE2\x92\xBB \xE2\x92\xB8"), "(P) (F) (C)");
    CHECK_EQ(ui::foldToAtlasGlyphs("\xE2\x92\xB6"), "(A)");   // U+24B6, range start
    CHECK_EQ(ui::foldToAtlasGlyphs("\xE2\x93\x8F"), "(Z)");   // U+24CF, range end
}

static void test_pure_ascii_is_byte_identical() {
    const std::string in = "{\"doc_id\": \"doc-cpp00000039\"}\n\tplain ASCII ~!@#$%^&*()";
    CHECK_EQ(ui::foldToAtlasGlyphs(in), in);
}

static void test_malformed_utf8_survives() {
    // Lone continuation byte, truncated 3-byte sequence, stray 0xFF — none may crash, and the
    // output must be valid UTF-8 (here: pure ASCII).
    const std::string bad = std::string("a\x80"
                                        "b\xE2\x86"
                                        "c\xFF"
                                        "d");
    const std::string out = ui::foldToAtlasGlyphs(bad);
    for (unsigned char c : out) CHECK(c < 0x80);
    CHECK(out.find('a') != std::string::npos && out.find('d') != std::string::npos);
    // A valid sequence immediately after a bad byte still decodes.
    CHECK_EQ(ui::foldToAtlasGlyphs("\x80\xE2\x86\x92"), "?->");
}

static void test_pipeline_order() {
    // Documented order: substituteDocIds first (ids are ASCII), then foldToAtlasGlyphs, so a
    // resolved document NAME containing an uncovered codepoint is folded too.
    g_tabs = {{"doc-bracket", "Bracket \xE2\x86\x92 v2"}};
    const std::string subbed = ui::substituteDocIds("edit doc-bracket", resolve);
    CHECK_EQ(ui::foldToAtlasGlyphs(subbed), "edit Bracket -> v2");
}

// ---- 3. the atlas edges, observed through the fold ----------------------------------------------

// ui/glyph_ranges.h is the table ui_theme.cpp loads. What the user sees is the fold's output, so
// pin that: every edge of the table passes through byte-for-byte, one past each edge does not.
static void test_atlas_edges_survive_or_fold() {
    // CADSymbols merged over the body face: ∥ ≡ ⊕ ⊙ ⊥ ◆ ◇ (∅ and ⌀ are covered above).
    const std::string cad = "\xE2\x88\xA5 \xE2\x89\xA1 \xE2\x8A\x95 \xE2\x8A\x99 \xE2\x8A\xA5 "
                            "\xE2\x97\x86 \xE2\x97\x87";
    CHECK_EQ(ui::foldToAtlasGlyphs(cad), cad);
    // Body-face range edges: U+00FF, U+2010, U+2027, U+2070, U+209F.
    const std::string body = "\xC3\xBF \xE2\x80\x90 \xE2\x80\xA7 \xE2\x81\xB0 \xE2\x82\x9F";
    CHECK_EQ(ui::foldToAtlasGlyphs(body), body);
    // One past an edge with no spelled-out fold: U+0100, U+200F, U+2028, U+20A0, U+2204,
    // U+2206, U+2301 — each would paint as notdef, so each becomes the '?' stand-in.
    CHECK_EQ(ui::foldToAtlasGlyphs("\xC4\x80 \xE2\x80\x8F \xE2\x80\xA8 \xE2\x82\xA0 "
                                   "\xE2\x88\x84 \xE2\x88\x86 \xE2\x8C\x81"),
             "? ? ? ? ? ? ?");
    // The geometric shapes either side of the merged diamonds fold to the bullet stand-in.
    CHECK_EQ(ui::foldToAtlasGlyphs("\xE2\x97\x85\xE2\x97\x88"), "**");
}

int main() {
    test_single_id_in_prose();
    test_json_string_value_stays_quoted();
    test_two_ids_resolve_independently();
    test_name_already_given_is_not_repeated();
    test_id_without_an_open_part();
    test_no_match_returned_unchanged();
    test_whole_token_only();
    test_empty_input();
    test_second_pass_changes_nothing();
    test_live_arrow_header_has_no_notdef();
    test_covered_glyphs_survive();
    test_uncovered_degrades_to_question_mark();
    test_greek_engineering_notation();
    test_circled_capitals_spell_their_letter();
    test_pure_ascii_is_byte_identical();
    test_malformed_utf8_survives();
    test_pipeline_order();
    test_atlas_edges_survive_or_fold();
    if (g_failures) {
        std::printf("test_agent_text: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("test_agent_text: all checks passed\n");
    return 0;
}
