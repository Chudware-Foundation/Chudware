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
    // Shows a stored unit in the person's unit system: sets the unit text and the factor from the
    // stored to the displayed value. Null keeps stored units.
    std::function<void(std::string& unit, double& scale)> units;
};

// Draws `settings` under their group titles. Returns true when an edit was saved; `record` is
// out of date from then on, so read it again before the next frame.
bool draw(const char* id, const json& record, const std::vector<Setting>& settings, Drafts& drafts,
          const Save& save, const FormOptions& options = FormOptions());

}  // namespace form
}  // namespace ui
