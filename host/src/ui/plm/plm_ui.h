// PLM Project Hub — the vocabulary its pages share: what a file is called, what kind of
// thing it is, what it looks like, who changed it and when.
//
// File names and type codes are not what a newcomer reads a project by, so every page
// names an item the same way here: "Gripper", "Part", its picture, "Maya Chen, 2 d ago".
#pragma once

#include <string>

#include "imgui.h"

#include "plm_hub.h"
#include "ui/widgets/kit.h"

namespace ui {

// "parts/Upper arm.chud" -> "Upper arm". A document keeps nothing but its name; the full
// path belongs in a tooltip.
std::string plmItemName(const std::string& path);

// Plain-language type ("Part", "Assembly", "Spreadsheet") and its icon. `docType` wins over
// `kind` when both are set, as in PlmItemRow.
const char* plmKindName(const std::string& docType, const std::string& kind);
const char* plmKindIcon(const std::string& docType, const std::string& kind);
// True for the kinds the engine can draw a picture of.
bool plmKindHasPicture(const std::string& kind);

// Project-relative path -> absolute, forward slashes.
std::string plmAbsPath(AppState& st, const std::string& relPath);
// Open a project file: designs in the app, everything else in the system's own program.
void plmOpenItem(AppState& st, const std::string& relPath, const std::string& kind);

// An atlas icon in `ink`. Icons drawn in several colors keep their own instead of being
// multiplied into a dark smudge.
void plmDrawIcon(ImDrawList* dl, const char* name, ImVec2 center, float size, ImU32 ink);

// The picture of an item inside [mn, mx]: its rendered design when there is one, otherwise
// the icon of its kind on a quiet tile. Never blocks; the picture appears when it is ready.
void plmDrawThumb(AppState& st, ImDrawList* dl, const std::string& relPath,
                  const std::string& docType, const std::string& kind, ImVec2 mn, ImVec2 mx);

// Initials in a colored disc, the same color for the same name everywhere.
void plmDrawAvatar(ImDrawList* dl, const std::string& name, ImVec2 center, float radius);

// Where an item stands, in words: "Rev A released", "Working on rev B", "Not released yet".
std::string plmStatusText(const PlmItemRow& it);
kit::Tone   plmStatusTone(const PlmItemRow& it);

// A titled box, the hub's one container. `link` puts a quiet text button at the right end of
// the title; Begin returns true when it was clicked. Always call plmBoxEnd().
bool plmBoxBegin(const char* id, const char* title, const char* link = nullptr);
void plmBoxEnd();

// "12 min ago", "Yesterday, 14:02", "Dec 27", "Dec 27, 2025" in local time.
std::string plmWhen(const std::string& iso);

// A calendar date without a time ("2027-01-15" -> "Jan 15, 2027").
std::string plmDay(const std::string& isoDate);

// "3 files" / "1 file".
std::string plmCount(int n, const char* one, const char* many);

// Single-line text at a screen position, elided to maxW. Returns true when it was cut.
bool plmTextAt(ImDrawList* dl, ImFont* font, ImVec2 pos, ImU32 col, const std::string& text,
               float maxW);

// Whether `text` has `want` in it, upper or lower case.
bool plmContains(const std::string& text, const std::string& want);

// A unified diff without its file header: added lines green, removed lines red. Scrolls past maxH.
void plmDrawTextDiff(AppState& st, const std::string& text, float maxH);

}  // namespace ui
