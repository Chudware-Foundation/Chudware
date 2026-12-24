// agent_text — sanitizers for text the copilot did NOT author in C++: tool-call argument
// previews, target lines and summaries that arrive from the Python harness or straight from the
// model. Deliberately GL/ImGui/AppState-free so host/tests/test_agent_text.cpp can link the REAL
// implementation rather than a copy of it (same shape as conv_ids.{h,cpp} next door).
//
// Two live defects from one session, same boundary:
//
//  1. Engine doc ids. The user opened a part off disk and asked the agent to pocket it; the
//     tool-call card rendered the raw arguments —
//         {"doc_id": "doc-mouthpiece", "ops": [...]}
//     — so the part's NAME was replaced, on screen, by an engine id. The doc-tab strip already
//     solved this (AppState::DocTab::displayTitle()); chat never did.  -> substituteDocIds
//
//  2. Missing glyphs. The card header read "DevicePocket ? MouthpieceSlot ?+2 more": those are
//     U+2192 RIGHTWARDS ARROW, which the UI font atlas does not cover, drawn as notdef.
//     services/agent/agent_events.py joins tool-card targets with " -> " (a real arrow) and the
//     model writes arrows into prose constantly. C++-authored strings were purged of these long
//     ago (host/src/ui/copilot/cards.cpp:188, :418); nothing sanitized text from outside.
//     -> foldToAtlasGlyphs
//
// ORDER: substituteDocIds FIRST, then foldToAtlasGlyphs. Doc ids are pure ASCII so the fold can
// never create or destroy one, while a resolved document name (a filename) may well contain
// uncovered codepoints — running the fold last catches those too. Both are idempotent, so the
// ingest side (feed.cpp) and the render side (activity_timeline.cpp) may each apply them.
#pragma once

#include <functional>
#include <string>

namespace ui {

// ---- 1. opaque engine doc ids -------------------------------------------------------------

// Replace every engine doc id in *text* with what the user calls the part, using *resolve*, which
// returns the label of an open document or an empty string.
//
// An id is "doc-" and the part's name in lower-case words ("doc-camera-eye"), matched as a WHOLE
// token. An id with no open document loses its "doc-" where the field can only hold an id (a tool
// card's target, a "doc_id" argument) and stays in a sentence. Transcripts of earlier versions
// hold numbered ids ("doc-cpp00000039"); one that nothing answers to any more becomes
// "a closed part". `Mouthpiece (doc-mouthpiece)` becomes `Mouthpiece`.
//
// The ids never reach the user, in prose or in the arguments shown on a tool card (display only,
// nothing parses them). Settings can turn this off to see what the model sent. Idempotent.
std::string substituteDocIds(const std::string& text,
                             const std::function<std::string(const std::string&)>& resolve);

// ---- 2. codepoints the font atlas has no glyph for ----------------------------------------

// Replace codepoints the UI atlas has no glyph for with covered equivalents ("→" -> "->",
// "✓" -> "ok", "ε" -> "eps", …). Anything uncovered with no sensible mapping becomes a plain '?'
// — the same thing the user sees today, so never a regression and never a mangled byte.
//
// Second consumer besides the chat: Settings → AI → Rules (settings_modal.cpp) renders rule
// metadata and context-pack BODIES that come from services/agent/advisor. Those packs are
// model-facing engineering prose and legitimately contain ε δ θ ρ α π — the source must not be
// degraded, so the fold happens at the display boundary only, before any CalcTextSize().
//
// Valid UTF-8 in, valid UTF-8 out; multi-byte sequences are never split. Malformed input does not
// crash — each bad byte becomes '?'.
//
// No-op fast path: pure-ASCII text is returned unchanged with no scratch buffer. This runs on
// every rendered row.
std::string foldToAtlasGlyphs(const std::string& text);

// True when the font atlas has a glyph for *cp*: the ui/glyph_ranges.h table ui_theme.cpp loads,
// plus the layout controls ('\n', '\t', '\r', 0x1E) ImGui handles without a glyph.
bool atlasCovers(unsigned cp);

// ---- 3. skip-work predicate ---------------------------------------------------------------

// True for malformed UTF-8, a codepoint missing from the atlas, or a possible engine doc id.
// Allocation-free; other text is left alone rather than copied through both sanitizers on every
// draw.
bool agentTextMayChange(const std::string& text);

}  // namespace ui
