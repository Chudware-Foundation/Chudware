// test_provider_stop.cpp — ctest for ui::classifyProviderStop (src/ui/copilot/provider_stop.cpp),
// linked as the REAL implementation: no GL, no ImGui, no AppState.
//
// Regression under test (public demo, 2026-12-17): a spent Claude allowance reached the chat as
// "stopped: unknown / 429 {...demo_quota_exhausted...} / fail" with the app flagged as failing.

#include "ui/copilot/provider_stop.h"

#include <cstdio>
#include <string>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

using ui::ProviderStopKind;

static void test_live_demo_quota_body() {
    const auto s = ui::classifyProviderStop(
        "429 {\"type\":\"error\",\"error\":{\"type\":\"demo_quota_exhausted\",\"message\":"
        "\"This demo session's Claude allowance is used up; pick a free model to keep going.\"}}");
    CHECK(s.kind == ProviderStopKind::Quota);
    CHECK(s.sentence ==
          "This demo session's Claude allowance is used up. Pick a free model to keep going.");
    CHECK(s.pickModel);
    CHECK(std::string(s.status) == "AI allowance used up");
}

static void test_chat_route_shape_and_worded_form() {
    const auto a = ui::classifyProviderStop(
        "provider retry exhausted: 429 {\"error\":{\"code\":\"demo_ai_daily_limit\","
        "\"message\":\"Today's AI budget is spent\"}}");
    CHECK(a.kind == ProviderStopKind::Quota);
    CHECK(a.sentence == "Today's AI budget is spent.");
    const auto b = ui::classifyProviderStop(
        "This demo session has used up its AI allowance. (type=demo_quota_exhausted)");
    CHECK(b.kind == ProviderStopKind::Quota);
    CHECK(b.sentence == "This demo session has used up its AI allowance.");
    const auto c = ui::classifyProviderStop(
        "429 This demo session has used all of its AI requests. (type=demo_quota_exhausted)");
    CHECK(c.sentence == "This demo session has used all of its AI requests.");
}

static void test_other_providers() {
    const auto rate = ui::classifyProviderStop(
        "429 {\"type\":\"error\",\"error\":{\"type\":\"rate_limit_error\",\"message\":\"x\"}}");
    CHECK(rate.kind == ProviderStopKind::RateLimit);
    CHECK(rate.sentence.find("limiting requests") != std::string::npos);  // not the raw "x"
    CHECK(ui::classifyProviderStop("529 {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\"}}")
              .kind == ProviderStopKind::Overloaded);
    CHECK(ui::classifyProviderStop("HTTP 529 upstream").kind == ProviderStopKind::Overloaded);
    const auto auth = ui::classifyProviderStop(
        "401 {\"type\":\"error\",\"error\":{\"type\":\"authentication_error\","
        "\"message\":\"invalid x-api-key\"}}");
    CHECK(auth.kind == ProviderStopKind::Auth);
    CHECK(!auth.pickModel);
    CHECK(ui::classifyProviderStop(
              "400 {\"type\":\"error\",\"error\":{\"type\":\"invalid_request_error\",\"message\":"
              "\"Your credit balance is too low to access the Anthropic API.\"}}")
              .kind == ProviderStopKind::Credits);
    CHECK(ui::classifyProviderStop("402 This request requires more credits").kind ==
          ProviderStopKind::Credits);
}

static void test_not_provider_stops() {
    CHECK(!ui::classifyProviderStop(""));
    CHECK(!ui::classifyProviderStop("Cell did not issue agent handles"));
    CHECK(!ui::classifyProviderStop("Traceback: KeyError at line 429 of model.py"));
    CHECK(!ui::classifyProviderStop("500 {\"error\":{\"code\":\"internal\",\"message\":\"boom\"}}"));
    CHECK(!ui::classifyProviderStop("{\"error\": {broken"));
}

int main() {
    test_live_demo_quota_body();
    test_chat_route_shape_and_worded_form();
    test_other_providers();
    test_not_provider_stops();
    if (g_failures) {
        std::printf("test_provider_stop: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("test_provider_stop: all checks passed\n");
    return 0;
}
