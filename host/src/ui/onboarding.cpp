#include "onboarding.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "imgui.h"

#include "../core/app_state.h"
#include "../ui_theme.h"
#include "settings_modal.h"
#include "web_capabilities.h"
#include "metrics.h"
#include "widgets/kit.h"
#include "omp_descriptors.h"
#ifndef __EMSCRIPTEN__
#include "util/managed_tools.h"
#include "util/platform_paths.h"
#endif

namespace ui {
namespace {

struct WizardState {
    bool gateRead = false;
    bool requestOpen = false;
    bool open = false;
    std::array<float, 4> popupBounds{};
    int completedVersion = 0;
    char key[256] = "";
    int keyProvider = 0;
    bool keyBusy = false;
    bool keyError = false;
    std::string keyStatus;
    unsigned long long keyGeneration = 0;
    // The connection check runs by itself after a sign-in or key save; testPending waits out
    // a busy app, testedProvider keeps one sign-in from being checked on every frame.
    bool testPending = false;
    bool testBusy = false;
    bool testError = false;
    std::string testReply;
    std::string testedProvider;
    unsigned long long testGeneration = 0;
    // The copilot runtime is the user's official Oh My Pi: the page asks the worker to
    // install it (or update it below the supported version) and polls while that runs.
    bool runtimeRequested = false;
    bool runtimeBusy = false;
    double runtimeNextPoll = 0.0;
    std::string runtimeState;
    std::string runtimeError;
    std::string runtimeHelp;
    double runtimeReceived = 0.0;
    double runtimeTotal = 0.0;
    unsigned long long runtimeGeneration = 0;
};

WizardState s_wizard;

struct SetupPrompt {
    bool requestOpen = false;
    bool open = false;
    std::string error;
};

SetupPrompt s_setup;

bool runtimeSettingUp() {
    return s_wizard.runtimeState == "installing" || s_wizard.runtimeState == "updating";
}

// The GL thread owns the list; each worker waits for the preceding write before starting
// its own. This preserves request order even if the GUI stops drawing with writes pending.
// The list is initialized only when first needed, after the app's config-warning drain has
// initialized the config lock; its futures are therefore destroyed before that lock.
bool s_completionPending = false;

std::vector<std::shared_future<bool>>& completionWrites() {
    static std::vector<std::shared_future<bool>> writes;
    return writes;
}

void warnCompletionSaveFailed(AppState& st) {
    const char* message =
        "Setup progress could not be saved; the welcome may appear again next time.";
    st.toast(ToastLevel::Warn, message);
    st.addLog(std::string("[warn] ") + message);
}

void queueCompletion(AppState& st) {
    auto& writes = completionWrites();
    const std::shared_future<bool> previous = writes.empty() ? std::shared_future<bool>{}
                                                             : writes.back();
    try {
        // Reserve before launching, so an allocation failure cannot destroy and wait on
        // a just-launched future on the GUI thread.
        if (writes.size() == writes.capacity())
            writes.reserve(std::max(std::size_t{1}, writes.capacity() * 2));
        writes.push_back(std::async(std::launch::async, [previous] {
            if (previous.valid()) previous.wait();
            return persistOnboardingCompletion();
        }).share());
        s_completionPending = true;
    } catch (...) {
        // A thread launch failure must not keep the user out of local CAD.
        warnCompletionSaveFailed(st);
    }
}

void pollCompletion(AppState& st) {
    if (!s_completionPending) return;
    auto& writes = completionWrites();
    std::size_t finished = 0;
    for (const auto& write : writes) {
        if (write.wait_for(std::chrono::seconds(0)) != std::future_status::ready) break;
        bool saved = false;
        try {
            saved = write.get();
        } catch (...) {
            // Treat an unexpected writer exception like any other failed save.
        }
        if (!saved) warnCompletionSaveFailed(st);
        ++finished;
    }
    writes.erase(writes.begin(), writes.begin() + finished);
    s_completionPending = !writes.empty();
}

void finishWizard(AppState& st);

struct KeyProvider {
    const char* label;
    const char* id;
    const char* consoleUrl;
};

constexpr KeyProvider kKeyProviders[] = {
    {"Anthropic", "anthropic", "https://console.anthropic.com/settings/keys"},
    {"OpenAI", "openai", "https://platform.openai.com/api-keys"},
    {"Google Gemini", "google", "https://aistudio.google.com/apikey"},
    {"xAI", "xai", "https://console.x.ai"},
    {"OpenRouter", "openrouter", "https://openrouter.ai/keys"},
    {"Moonshot", "moonshot", "https://platform.moonshot.ai/console/api-keys"},
};

struct OAuthProvider {
    const char* label;
    const char* id;
};

constexpr OAuthProvider kOAuthProviders[] = {
    {"Claude", "anthropic"},
    {"ChatGPT / Codex", "openai-codex"},
    {"xAI", "xai-oauth"},
    {"Cursor", "cursor"},
    {"Kimi Code", "kimi-code"},
};

std::string jsonString(const nlohmann::json& value, const char* key) {
    if (!value.is_object()) return {};
    const auto it = value.find(key);
    return it != value.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::string rpcError(const core::RpcResult& r, const char* absentExplanation) {
    if (!r.ok && !r.err.empty()) return r.err;
    if (r.result.is_object()) {
        for (const char* key : {"detail", "error", "message", "reason"}) {
            std::string text = jsonString(r.result, key);
            if (!text.empty()) return text;
        }
        const auto nested = r.result.find("provider_error");
        if (nested != r.result.end()) {
            if (nested->is_string()) return nested->get<std::string>();
            if (nested->is_object()) {
                for (const char* key : {"detail", "error", "message", "reason"}) {
                    std::string text = jsonString(*nested, key);
                    if (!text.empty()) return text;
                }
            }
        }
    }
    return absentExplanation;
}

int readCompletedVersion() {
    try {
        const nlohmann::json config = readConfigJson();
        if (!config.is_object()) return 0;
        const auto onboarding = config.find("onboarding");
        if (onboarding == config.end() || !onboarding->is_object()) return 0;
        const auto version = onboarding->find("completed_version");
        if (version == onboarding->end()) return 0;
        if (version->is_number_integer()) return version->get<int>();
        if (version->is_string()) return std::stoi(version->get<std::string>());
    } catch (...) {
        // A corrupt or incompatible gate is safely treated as incomplete; the merge writer below
        // remains the only code in this module that mutates config.json.
    }
    return 0;
}

void dimWrapped(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, Palette::toU32(palette.textDim));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

bool beginCard(const char* id) {
    // Content-sized cards share the kit's padding and grow with wrapped copy and asynchronous
    // provider messages. The wizard body owns scrolling; no nested fixed-height clip.
    return kit::cardBegin(id);
}

void endCard() { kit::cardEnd(); }

void finishWizard(AppState& st);

void beginKeySave(AppState& st) {
    const std::string key = s_wizard.key;
    if (key.empty() || s_wizard.keyBusy) return;
    const std::string provider = kKeyProviders[s_wizard.keyProvider].id;
    s_wizard.keyBusy = true;
    s_wizard.keyError = false;
    s_wizard.keyStatus = "Saving key...";
    const auto generation = ++s_wizard.keyGeneration;
    st.rpc.call(kOmpSetKeyMethod,
                nlohmann::json{{"providerId", provider}, {"apiKey", key}},
                [provider, generation](const core::RpcResult& saved) {
        if (generation != s_wizard.keyGeneration) return;
        s_wizard.keyBusy = false;
        if (!saved.ok || !ompKeySaveAccepted(saved.result, provider)) {
            s_wizard.keyError = true;
            s_wizard.keyStatus = rpcError(saved, "The key could not be stored by the authentication service.");
            return;
        }
        s_wizard.keyError = false;
        s_wizard.keyStatus = "Key saved.";
        s_wizard.testPending = true;
        std::memset(s_wizard.key, 0, sizeof(s_wizard.key));
    }, 20000);
}

void drawPowerStep(AppState& st) {
    const ExternalProviderSignInStatus oauth = pollExternalProviderSignIn(st);

    if (oauth.connected && oauth.provider != s_wizard.testedProvider) {
        s_wizard.testedProvider = oauth.provider;
        s_wizard.testPending = true;
    }

    ImGui::TextUnformatted("Start modeling locally");
    dimWrapped("Local CAD needs no account, API key, or internet connection. "
               "Select Start modeling below whenever you are ready.");
    ImGui::Dummy(ImVec2(0, 8.0f * uiScale));
    ImGui::Separator();
    ImGui::TextUnformatted("Optional: set up Copilot");
    dimWrapped("Connect an AI provider now, or later in Settings > AI > Providers.");
    ImGui::Dummy(ImVec2(0, 6.0f * uiScale));

    if (beginCard("##onboarding_oauth")) {
        ImGui::TextUnformatted("Sign in to an AI account you already pay for");
        dimWrapped("One click opens the provider in your system browser.");
        ImGui::Dummy(ImVec2(0, 4.0f * uiScale));
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        bool first = true;
        for (const auto& provider : kOAuthProviders) {
            // Flow the provider buttons left-to-right, wrapping before one would cross the
            // card edge (kit buttons size to label + horizontal frame padding).
            const float w = ImGui::CalcTextSize(provider.label).x +
                             ImGui::GetStyle().FramePadding.x * 2.0f;
            if (!first) {
                ImGui::SameLine();
                if (ImGui::GetCursorScreenPos().x + w > right) ImGui::NewLine();
            }
            first = false;
            ImGui::PushID(provider.id);
            const bool otherActive = oauth.active && oauth.provider != provider.id;
            if (kit::secondaryButton(provider.label, !otherActive,
                                     "Another provider sign-in is in progress."))
                beginExternalProviderSignIn(st, provider.id);
            ImGui::PopID();
        }
        if (!oauth.provider.empty()) {
            if (oauth.connected) {
                ImGui::PushStyleColor(ImGuiCol_Text, Palette::toU32(palette.statusOk));
                ImGui::Text("Connected: %s", oauth.provider.c_str());
                ImGui::PopStyleColor();
            } else if (!oauth.error.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, Palette::toU32(palette.statusErr));
                ImGui::TextWrapped("%s", oauth.error.c_str());
                ImGui::PopStyleColor();
                if (!oauth.url.empty() && kit::secondaryButton("Open sign-in link again"))
                    openExternalHttpUrl(oauth.url);
            } else {
                const char* progress = !oauth.progress.empty() ? oauth.progress.c_str()
                                      : (oauth.browserOpened ? "Browser opened; waiting for approval\xe2\x80\xa6"
                                                             : "Starting sign-in\xe2\x80\xa6");
                dimWrapped(progress);
            }
        }
    }
    endCard();
    ImGui::Dummy(ImVec2(0, 6.0f * uiScale));

    if (beginCard("##onboarding_apikey")) {
        ImGui::TextUnformatted("Paste an API key");
        static const char* const kKeyProviderLabels[] = {
            kKeyProviders[0].label, kKeyProviders[1].label, kKeyProviders[2].label,
            kKeyProviders[3].label, kKeyProviders[4].label, kKeyProviders[5].label,
        };
        static_assert(std::size(kKeyProviderLabels) == std::size(kKeyProviders),
                      "every key provider needs a combo label");
        int providerSel = s_wizard.keyProvider;
        if (kit::fieldEnum("onboarding_key_provider", "Provider", &providerSel, kKeyProviderLabels,
                           static_cast<int>(std::size(kKeyProviderLabels))) &&
            providerSel != s_wizard.keyProvider) {
            s_wizard.keyProvider = providerSel;
            s_wizard.keyStatus.clear();
            s_wizard.keyError = false;
        }
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##onboarding_key", "Paste API key\xe2\x80\xa6", s_wizard.key,
                                 sizeof(s_wizard.key), ImGuiInputTextFlags_Password);
        const bool canSave = s_wizard.key[0] != 0 && !s_wizard.keyBusy && !runtimeSettingUp();
        if (kit::primaryButton(s_wizard.keyBusy ? "Saving\xe2\x80\xa6###save" : "Save key###save",
                               canSave,
                               s_wizard.keyBusy      ? "Saving the key securely."
                               : runtimeSettingUp() ? "Available once the Copilot runtime is set up."
                                                    : "Paste a key first.") &&
            canSave)
            beginKeySave(st);
        ImGui::SameLine();
        if (kit::secondaryButton("Where do I get one?"))
            openExternalHttpUrl(kKeyProviders[s_wizard.keyProvider].consoleUrl);
        if (!s_wizard.keyStatus.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  Palette::toU32(s_wizard.keyError ? palette.statusErr : palette.statusOk));
            ImGui::TextWrapped("%s", s_wizard.keyStatus.c_str());
            ImGui::PopStyleColor();
        }
    }
    endCard();
}

void requestRuntimeStatus(AppState& st, bool setup) {
    if (s_wizard.runtimeBusy) return;
    s_wizard.runtimeBusy = true;
    const auto generation = ++s_wizard.runtimeGeneration;
    st.rpc.call("omp_runtime_status",
                setup ? nlohmann::json{{"setup", true}} : nlohmann::json::object(),
                [generation](const core::RpcResult& r) {
        if (generation != s_wizard.runtimeGeneration) return;
        s_wizard.runtimeBusy = false;
        s_wizard.runtimeNextPoll = ImGui::GetTime() + 1.0;
        if (!r.ok || !r.result.is_object() || !r.result.value("ok", false)) {
            s_wizard.runtimeState = "failed";
            s_wizard.runtimeError = rpcError(r, "The copilot runtime status is unavailable.");
            s_wizard.runtimeHelp.clear();
            return;
        }
        s_wizard.runtimeState = jsonString(r.result, "state");
        s_wizard.runtimeError = jsonString(r.result, "error");
        s_wizard.runtimeHelp = jsonString(r.result, "help");
        s_wizard.runtimeReceived = r.result.value("received", 0.0);
        s_wizard.runtimeTotal = r.result.value("total", 0.0);
        if (s_wizard.runtimeState == "outdated" && s_wizard.runtimeError.empty())
            s_wizard.runtimeError = "Oh My Pi " + jsonString(r.result, "version") +
                                    " is older than " + jsonString(r.result, "required") +
                                    ", the oldest version Copilot supports.";
    }, 15000);
}

// Copilot runs on Oh My Pi, installed from omp.sh at its official location and kept
// current by omp's own updater. Chudware never ships it and downloads it only when the user
// presses Install here or connects a provider.
void drawRuntimeStatus(AppState& st, bool appBusy) {
    const bool serviceReady = st.workerStarted && !st.workerBootPending && st.startupPhase.empty();
    if (!s_wizard.runtimeRequested && serviceReady && !appBusy) {
        s_wizard.runtimeRequested = true;
        requestRuntimeStatus(st, /*setup=*/false);
    }
    // Connecting a provider can start the install too, so keep polling while it is missing.
    if ((runtimeSettingUp() || s_wizard.runtimeState == "missing") &&
        ImGui::GetTime() >= s_wizard.runtimeNextPoll)
        requestRuntimeStatus(st, /*setup=*/false);
    if (s_wizard.runtimeState.empty() || s_wizard.runtimeState == "ready") return;

    ImGui::Dummy(ImVec2(0, 6.0f * uiScale));
    if (beginCard("##onboarding_runtime")) {
        if (s_wizard.runtimeState == "installing") {
            ImGui::TextUnformatted("Installing the Copilot runtime");
            dimWrapped("Downloading Oh My Pi from omp.sh. It keeps itself up to date from now on; "
                       "local CAD works meanwhile.");
            const double total = s_wizard.runtimeTotal;
            const float fraction = total > 0.0 ? static_cast<float>(s_wizard.runtimeReceived / total) : 0.0f;
            char overlay[64];
            if (total > 0.0)
                std::snprintf(overlay, sizeof(overlay), "%.0f of %.0f MB",
                              s_wizard.runtimeReceived / 1048576.0, total / 1048576.0);
            else
                std::snprintf(overlay, sizeof(overlay), "Starting\xe2\x80\xa6");
            ImGui::ProgressBar(fraction, ImVec2(-1.0f, 0.0f), overlay);
        } else if (s_wizard.runtimeState == "updating") {
            ImGui::TextUnformatted("Updating the Copilot runtime");
            dimWrapped("Oh My Pi is updating itself to a version Copilot supports\xe2\x80\xa6");
        } else if (s_wizard.runtimeState == "missing") {
            ImGui::TextUnformatted("Copilot needs Oh My Pi");
            dimWrapped("This separate open-source program is downloaded from its publisher, omp.sh, "
                       "and then keeps itself up to date. Connecting a provider above also installs "
                       "it. Modeling does not need it.");
            if (kit::secondaryButton("Install Oh My Pi", !s_wizard.runtimeBusy))
                requestRuntimeStatus(st, /*setup=*/true);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, Palette::toU32(palette.statusErr));
            ImGui::TextUnformatted("The Copilot runtime is not available");
            ImGui::PopStyleColor();
            if (!s_wizard.runtimeError.empty()) ImGui::TextWrapped("%s", s_wizard.runtimeError.c_str());
            if (!s_wizard.runtimeHelp.empty()) dimWrapped(s_wizard.runtimeHelp.c_str());
            if (kit::secondaryButton("Try again", !s_wizard.runtimeBusy))
                requestRuntimeStatus(st, /*setup=*/true);
            ImGui::SameLine();
            if (kit::secondaryButton("Open omp.sh")) openExternalHttpUrl("https://omp.sh");
        }
    }
    endCard();
}

void beginConnectionTest(AppState& st) {
    if (s_wizard.testBusy) return;
    s_wizard.testPending = false;
    s_wizard.testBusy = true;
    s_wizard.testError = false;
    s_wizard.testReply.clear();
    const auto generation = ++s_wizard.testGeneration;
    // One short tool-free completion through the same runtime, credentials and default model
    // as a chat turn, so a failure carries the provider's own reason.
    st.rpc.call("omp_test_connection", nlohmann::json::object(),
                [generation](const core::RpcResult& r) {
        if (generation != s_wizard.testGeneration) return;
        s_wizard.testBusy = false;
        const bool ok = r.ok && r.result.is_object() && r.result.value("ok", false);
        s_wizard.testReply = ok ? jsonString(r.result, "reply")
                                : rpcError(r, "The connection check did not complete.");
        s_wizard.testError = !ok || s_wizard.testReply.empty();
        if (s_wizard.testReply.empty()) s_wizard.testReply = "The model returned an empty reply.";
    }, 120000);
}

void drawConnectionCheck(AppState& st, bool appBusy) {
    if (s_wizard.testPending && !appBusy && !runtimeSettingUp()) beginConnectionTest(st);
    if (!s_wizard.testBusy && !s_wizard.testPending && s_wizard.testReply.empty()) return;
    ImGui::Dummy(ImVec2(0, 6.0f * uiScale));
    if (beginCard("##onboarding_test_reply")) {
        if (s_wizard.testBusy || s_wizard.testPending) {
            ImGui::TextUnformatted("Checking the connection");
            dimWrapped(runtimeSettingUp() ? "Waiting for the Copilot runtime\xe2\x80\xa6"
                                          : "Sending a short message to your default model\xe2\x80\xa6");
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, Palette::toU32(s_wizard.testError ? palette.statusErr
                                                                                 : palette.statusOk));
            ImGui::TextUnformatted(s_wizard.testError ? "Copilot could not reach the model"
                                                      : "Copilot is ready");
            ImGui::PopStyleColor();
            ImGui::Separator();
            ImGui::TextWrapped("%s", s_wizard.testReply.c_str());
            if (s_wizard.testError && kit::secondaryButton("Check again"))
                s_wizard.testPending = true;
        }
    }
    endCard();
}

bool queueOnboardingCompletion() {
    return updateConfigJson([](nlohmann::json& config) {
        nlohmann::json onboarding = nlohmann::json::object();
        const auto existing = config.find("onboarding");
        if (existing != config.end() && existing->is_object()) onboarding = *existing;
        onboarding["completed_version"] = kOnboardingVersion;
        config["onboarding"] = std::move(onboarding);
    });
}

void finishWizard(AppState& st) {
    queueCompletion(st);
    st.activeWorkspace = AppState::Workspace::Model;
    s_wizard.completedVersion = kOnboardingVersion;  // Session only until the write succeeds.
    s_wizard.open = false;
    s_wizard.requestOpen = false;
    std::memset(s_wizard.key, 0, sizeof(s_wizard.key));
    ImGui::CloseCurrentPopup();
}

void drawFooter(AppState& st) {
    ImGui::Separator();
    const float buttonWidth = 170.0f * uiScale;
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),
                                  ImGui::GetWindowContentRegionMax().x - buttonWidth));
    if (kit::primaryButton("Start modeling", true, nullptr, ImVec2(buttonWidth, 0)))
        finishWizard(st);
}

#ifndef __EMSCRIPTEN__
// exposeManagedTools sets the variable in the Microsoft Store package; the worker reads it too.
bool storePackage() {
    return !chudware::platform::environmentUtf8("CHUDWARE_STORE_PACKAGE").empty();
}

chudware::platform::SetupChoice currentSetupChoice() {
    if (!chudware::platform::environmentUtf8("CHUDWARE_NO_AUTO_SETUP").empty())
        return chudware::platform::SetupChoice::Running;
    return chudware::platform::setupChoice(chudware::platform::managedToolsRoot(), storePackage());
}

void drawSetupPrompt() {
    if (s_setup.requestOpen) {
        ImGui::OpenPopup("Set up Chudware");
        s_setup = {false, true, {}};
    }
    if (!s_setup.open) return;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float width = std::min(560.0f * uiScale, viewport->WorkSize.x - 40.0f * uiScale);
    ImGui::SetNextWindowSize(ImVec2(width, 0), ImGuiCond_Always);
    ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Set up Chudware", nullptr,
                                ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse)) {
        s_setup.open = ImGui::IsPopupOpen("Set up Chudware");  // another dialog can replace it
        return;
    }
    ImGui::TextWrapped("Some features use separate free programs. Chudware can download them from "
                       "their official sites and set them up for you:");
    ImGui::Bullet();
    ImGui::TextWrapped("Oh My Pi, which runs the AI copilot");
    ImGui::Bullet();
    ImGui::TextWrapped("Helper programs such as KiCad for circuit boards, OpenFOAM and CalculiX for "
                       "simulation, LibreOffice for documents and PrusaSlicer for 3D printing");
    ImGui::Dummy(ImVec2(0, 4.0f * uiScale));
    ImGui::TextWrapped("This downloads about 3 GB and uses about 11.4 GB of disk space. It runs in "
                       "the background while you work.");
    dimWrapped("Nothing is downloaded if you choose Not now. You can start it later from the "
               "status bar or Settings > General.");
    if (!s_setup.error.empty()) ImGui::TextWrapped("%s", s_setup.error.c_str());
    ImGui::Dummy(ImVec2(0, 8.0f * uiScale));
    const bool later = kit::secondaryButton("Not now");
    ImGui::SameLine();
    const bool run = kit::primaryButton("Set up everything");
    if (later || run) {
        if (chudware::platform::chooseSetup(chudware::platform::managedToolsRoot(), storePackage(), run)) {
            s_setup.open = false;
            ImGui::CloseCurrentPopup();
        } else {
            s_setup.error = "Your choice could not be saved. Check that there is free disk space, "
                            "then try again.";
        }
    }
    ImGui::EndPopup();
}
#endif

}  // namespace

void openSetupPrompt() { s_setup.requestOpen = true; }

bool setupWaitsForUser() {
#ifdef __EMSCRIPTEN__
    return false;
#else
    return currentSetupChoice() != chudware::platform::SetupChoice::Running;
#endif
}

bool persistOnboardingCompletion() {
    return queueOnboardingCompletion() && flushConfigWrites();
}

bool onboardingCompletionWritePending() {
    return s_completionPending;
}

void forceOnboardingForScenario() {
    s_wizard.requestOpen = true;
    s_wizard.open = true;
}

void drawOnboarding(AppState& st, bool appBusy) {
    // Keep draining after the wizard closes. This must run even if the modal is not open.
    pollCompletion(st);
    // The gateway already authenticates web users. This wizard provisions desktop
    // provider access; it must never open while browser state is loading.
    if (webBuild()) return;

    if (!s_wizard.gateRead) {
        s_wizard.gateRead = true;
        s_wizard.completedVersion = readCompletedVersion();
        // A headless capture must show the surface under test. The wizard opens whenever the
        // config's completed version is stale, which covered two thirds of every PLM/graph
        // shot with a setup step nobody was verifying. Scenarios that DO want it call
        // forceOnboardingForScenario, which sets requestOpen directly and is unaffected.
        // The setup_prompt scenario walks the real first launch, so it opens as for a user.
        const char* shot = std::getenv("CHUDWARE_SHOT");
        const bool headlessShot = shot && *shot && std::strcmp(shot, "setup_prompt") != 0;
        if (s_wizard.completedVersion < kOnboardingVersion && !headlessShot)
            s_wizard.requestOpen = true;
#ifndef __EMSCRIPTEN__
        if (!headlessShot && currentSetupChoice() == chudware::platform::SetupChoice::NotAsked)
            openSetupPrompt();
#endif
    }
#ifndef __EMSCRIPTEN__
    drawSetupPrompt();
#endif
    if (s_wizard.requestOpen && !s_setup.open) {
        ImGui::OpenPopup("Welcome to Chudware");
        s_wizard.requestOpen = false;
        s_wizard.open = true;
    }
    if (!s_wizard.open) return;

    const float sc = uiScale;
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float width = std::clamp(viewport->WorkSize.x - 40.0f * sc, 1.0f, 760.0f * sc);
    const float height = std::clamp(viewport->WorkSize.y - 40.0f * sc, 1.0f, 690.0f * sc);
    const ImVec2 center = viewport->GetWorkCenter();
    // A tiling compositor can resize the window after the first frame. Keep
    // the footer reachable, but allow dragging while the layout is unchanged.
    const std::array<float, 4> bounds{center.x, center.y, width, height};
    const auto when = bounds == s_wizard.popupBounds ? ImGuiCond_Appearing : ImGuiCond_Always;
    s_wizard.popupBounds = bounds;
    ImGui::SetNextWindowSize(ImVec2(width, height), when);
    ImGui::SetNextWindowPos(center, when, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Welcome to Chudware", nullptr,
                                ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse)) {
        return;
    }


    const float footerReserve = 64.0f * sc;
    ImGui::BeginChild("##onboarding_body", ImVec2(0, -footerReserve),
                      ImGuiChildFlags_AlwaysUseWindowPadding);
    drawPowerStep(st);
    if (s_wizard.open) drawRuntimeStatus(st, appBusy);
    if (s_wizard.open) drawConnectionCheck(st, appBusy);
    ImGui::EndChild();
    if (s_wizard.open) drawFooter(st);
    ImGui::EndPopup();
}

}  // namespace ui
