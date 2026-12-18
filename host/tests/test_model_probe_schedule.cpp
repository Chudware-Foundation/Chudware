// ui::ModelProbeSchedule: how often a provider's model list is asked for again. GL-free.
#include <cstdio>

#include "ui/copilot/model_probe_schedule.h"

namespace {

using ui::ModelProbeSchedule;
using Outcome = ui::ModelProbeSchedule::Outcome;

int g_failures = 0;

void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

const char* kWire = "openai";
const char* kCloud = "https://api.example.com/v1";
const char* kLocal = "http://localhost:1234/v1";

// How many requests a schedule sends in `seconds` when every one is answered with `outcome`
// `latency` seconds later and the frame loop asks once a second.
int requestsIn(double seconds, Outcome outcome, bool loopback, double latency = 0.2) {
    ModelProbeSchedule schedule;
    const char* base = loopback ? kLocal : kCloud;
    int sent = 0;
    double answerAt = -1.0;
    for (double now = 0.0; now < seconds; now += 1.0) {
        if (schedule.inFlight && now >= answerAt) schedule.answered(answerAt, outcome, loopback);
        if (schedule.due(now, kWire, base, "key")) {
            schedule.sent(now, kWire, base, "key");
            answerAt = now + latency;
            ++sent;
        }
    }
    return sent;
}

void testCadence() {
    // One hour of an idle window.
    check(requestsIn(3600, Outcome::Listed, false) == 6, "a cloud provider is asked six times an hour");
    const int local = requestsIn(3600, Outcome::Listed, true);
    check(local >= 550 && local <= 720, "a server on this machine is asked about every 5 s");
    check(requestsIn(3600, Outcome::Failed, false) == 60, "a failing provider is asked once a minute");
    check(requestsIn(3600, Outcome::Failed, true) == 60, "a missing local server is asked once a minute");
}

void testFirstRequest() {
    ModelProbeSchedule schedule;
    check(schedule.due(0.0, kWire, kCloud, "key"), "the first request is due at once");
    schedule.sent(0.0, kWire, kCloud, "key");
    check(schedule.inFlight, "a sent request is in flight");
    check(!schedule.due(100.0, kWire, kCloud, "key"), "nothing is due while a request is in flight");
    check(!schedule.current(1.0), "an unanswered request has no answer to reuse");
    schedule.answered(0.3, Outcome::Listed, false);
    check(!schedule.inFlight && !schedule.failed, "an answer ends the request");
    check(schedule.current(1.0), "a fresh answer can be reused");
    check(!schedule.due(599.0, kWire, kCloud, "key"), "the same request waits out the interval");
    check(schedule.due(601.0, kWire, kCloud, "key"), "the same request is due after the interval");
    check(!schedule.current(601.0), "an answer past its interval is not reused");
}

void testEditedRequest() {
    ModelProbeSchedule schedule;
    schedule.sent(0.0, kWire, kCloud, "key");
    schedule.answered(0.3, Outcome::Listed, false);
    check(!schedule.due(2.0, kWire, kCloud, "new-key"), "an edited key waits 5 s after the last answer");
    check(schedule.due(5.5, kWire, kCloud, "new-key"), "an edited key is asked after 5 s, not 10 minutes");
    check(schedule.due(5.5, kWire, "https://other.example.com/v1", "key"),
          "an edited endpoint is asked after 5 s");
    check(!schedule.due(5.5, kWire, kCloud, "key"), "the unchanged request still waits");

    // A key typed one character a second sends a request every 5 s, not one per character.
    ModelProbeSchedule typing;
    int sent = 0;
    char key[2] = {'a', 0};
    for (double now = 0.0; now < 20.0; now += 1.0) {
        key[0] = static_cast<char>('a' + static_cast<int>(now));
        if (typing.inFlight) typing.answered(now - 0.5, Outcome::Failed, false);
        if (typing.due(now, kWire, kCloud, key)) {
            typing.sent(now, kWire, kCloud, key);
            ++sent;
        }
    }
    check(sent == 4, "20 s of typing a key sends four requests");
}

void testFailureAndBusyLane() {
    ModelProbeSchedule schedule;
    schedule.sent(0.0, kWire, kCloud, "key");
    schedule.answered(0.3, Outcome::Failed, false);
    check(schedule.failed, "a failed answer is remembered");
    check(!schedule.due(59.0, kWire, kCloud, "key") && schedule.due(61.0, kWire, kCloud, "key"),
          "a failed request is repeated after a minute");

    schedule.sent(61.0, kWire, kCloud, "key");
    schedule.answered(61.1, Outcome::LaneBusy, false);
    check(schedule.failed, "a busy lane says nothing about the provider");
    check(!schedule.due(65.0, kWire, kCloud, "key") && schedule.due(66.2, kWire, kCloud, "key"),
          "a request the busy lane refused is repeated after 5 s");

    schedule.sent(66.2, kWire, kCloud, "key");
    schedule.answered(66.5, Outcome::Listed, false);
    check(!schedule.failed, "a listed answer clears the failure");
}

void testForgetAndAdopt() {
    ModelProbeSchedule schedule;
    schedule.sent(0.0, kWire, kCloud, "key");
    schedule.answered(0.3, Outcome::Failed, false);
    schedule.forget();
    check(!schedule.failed && schedule.due(0.4, kWire, kCloud, "key"),
          "a refresh the user asked for is due at once");

    ModelProbeSchedule answered, other;
    answered.sent(10.0, kWire, kLocal, "");
    answered.answered(10.2, Outcome::Listed, true);
    check(other.answeredAt() != answered.answeredAt(), "an unused slot has no answer time");
    other.adopt(answered);
    check(other.answeredAt() == answered.answeredAt(), "an adopted answer keeps its time");
    check(other.sameRequest(kWire, kLocal, ""), "an adopted answer keeps its request");
    check(!other.due(12.0, kWire, kLocal, "") && other.due(15.3, kWire, kLocal, ""),
          "an adopted answer keeps its interval");
}

}  // namespace

int main() {
    testCadence();
    testFirstRequest();
    testEditedRequest();
    testFailureAndBusyLane();
    testForgetAndAdopt();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("model probe schedule: all checks passed\n");
    return 0;
}
