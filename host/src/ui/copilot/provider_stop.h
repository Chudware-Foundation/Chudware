// provider_stop — recognise a turn that ended on a provider's refusal (a spent allowance, a
// rate limit, an overloaded model, a rejected sign-in, an account out of credits) from the raw
// error text the harness reports, so the chat says it in one sentence instead of painting it as
// an app failure. GL/ImGui/AppState-free so host/tests/test_provider_stop.cpp links the REAL
// implementation.
//
// Live defect (public demo, 2026-12-17): the Claude allowance ran out and the chat showed a red
// card reading "stopped: unknown / 429 {"type":"error","error":{"type":"demo_quota_exhausted",
// "message":"This demo session's Claude allowance is used up; pick a free model to keep
// going."}} / fail", with the status bar flagging the app itself.
#pragma once

#include <string>

namespace ui {

enum class ProviderStopKind { None, Quota, Credits, RateLimit, Overloaded, Auth };

struct ProviderStop {
    ProviderStopKind kind = ProviderStopKind::None;
    std::string sentence;      // the card headline: one readable sentence
    const char* status = "";   // short status-bar text
    bool pickModel = false;    // another model is the way forward (the card offers the picker)
    explicit operator bool() const { return kind != ProviderStopKind::None; }
};

// Classify *text* (a turn's error detail). Recognised, in order:
//   - a JSON error body ("429 {"type":"error","error":{"type":<code>,"message":...}}" or
//     {"error":{"code":<code>,"message":...}}), anywhere in the text;
//   - OMP's worded form "<status> <message> (type=<code>)";
//   - the HTTP status leading the text or a line ("429 ...", "HTTP 529", "status 401");
//   - the providers' own credit-exhaustion wording.
// The front door's own messages (codes starting "demo_") are written for users and become the
// sentence; other providers' messages are replaced by a plain sentence per kind.
ProviderStop classifyProviderStop(const std::string& text);

}  // namespace ui
