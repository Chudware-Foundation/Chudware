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

// The config-corruption warning drain shares the writer's mutex; do not drain it on the
// frame thread while an interactive onboarding completion write is in flight.
bool onboardingCompletionWritePending();

// Screenshot-harness control: explicitly opens the wizard, bypassing ambient config state
// without changing or faking provider state.
void forceOnboardingForScenario();

}  // namespace ui
