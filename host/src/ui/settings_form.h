#pragma once
// settings_form.h — draws the settings of settings_model.h as kit fields.
//
// Use it wherever a panel would otherwise have to show a stored record: describe the settings the
// panel knows, add otherSettings() for the rest, and draw them all in one call. Every edit is
// checked and saved by itself; a refused one stays in its field with the reason under it.
//
// GL/GUI thread only.

#include <functional>
#include <string>
#include <vector>

#include "settings_model.h"

namespace ui {
namespace form {

struct FormOptions {
    bool enabled = true;
    const char* disabledReason = nullptr;
    // Shows a stored unit in the person's unit system: sets the unit text and how the displayed
    // value follows from the stored one (stored * scale + offset). Null keeps stored units.
    std::function<void(std::string& unit, double& scale, double& offset)> units;
};

// Draws `settings` under their group titles. Returns true when an edit was saved; `record` is
// out of date from then on, so read it again before the next frame.
bool draw(const char* id, const json& record, const std::vector<Setting>& settings, Drafts& drafts,
          const Save& save, const FormOptions& options = FormOptions());

// The same settings in a card that starts closed, for the ones most setups leave alone. Draws
// nothing when there are none. `icon` may be null.
bool drawCard(const char* id, const char* title, const char* icon, const json& record,
              const std::vector<Setting>& settings, Drafts& drafts, const Save& save,
              const FormOptions& options = FormOptions());

// Values the person names themselves (tool arguments, circuit parameters): one field per value,
// buttons that add a number, a text or, with `toggles`, a yes/no or a list, and one that removes each.
// `newName` keeps the name being typed. Returns true when `values` changed.
bool drawNamedValues(const char* id, json& values, Drafts& drafts, std::string& newName,
                     const char* nameLabel, const char* nameHint, bool toggles,
                     const FormOptions& options = FormOptions());

// A list of numbers outside a form: one field for each, with add and remove. It keeps at least
// one number. Returns true when `list` changed.
bool drawNumbers(const char* label, json& list);

}  // namespace form
}  // namespace ui
