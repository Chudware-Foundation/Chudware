// First-run setup: optional copilot sign-in with an automatic connection check.
#pragma once

struct AppState;

namespace ui {

inline constexpr int kOnboardingVersion = 2;

// Drawn every frame by drawSettingsModal. The gate is config.json
// onboarding.completed_version; bump kOnboardingVersion when a later flow must run again.
void drawOnboarding(AppState& state, bool appBusy);

// Locked read-merge-write through updateConfigJson. Kept public so the screenshot scenario can
// exercise the exact production persistence path against an isolated config root.
bool persistOnboardingCompletion();

// The question the Microsoft Store version asks once, at its first start: may Chudware download
// the copilot runtime and the helper programs (services/installer/tool_setup.py)? Until the
// user agrees, nothing is downloaded. The status bar and Settings > General open it later.
void openSetupPrompt();

// Whether setup waits for the user: not asked yet, "Not now", or paused. Reads the disk, so
// call it on an event or a timer. False when an administrator turned setup off.
bool setupWaitsForUser();

// The config-corruption warning drain shares the writer's mutex; do not drain it on the
// frame thread while an interactive onboarding completion write is in flight.
bool onboardingCompletionWritePending();

// Screenshot-harness control: explicitly opens the wizard, bypassing ambient config state
// without changing or faking provider state.
void forceOnboardingForScenario();

}  // namespace ui
