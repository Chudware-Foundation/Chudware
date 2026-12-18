// When a provider's model list may be asked for again.
//
// The picker's lists come from agent_list_models, which runs on the worker's call lane and, for
// a cloud provider, is a request to that provider's API. The app used to repeat every probe 5 s
// after it succeeded, for as long as it was open: an idle window with a working cloud provider
// sent 12 requests a minute to it, each one holding the lane a worker call from the GUI thread
// may be waiting on. A cloud provider's list changes when the provider ships a model, so it is
// now asked for every 10 minutes. A server on this machine loads and unloads models: its
// first answer is checked again after 5 s, which catches a server that has just started and
// is still loading, and from then on it is asked once a minute. A failure, or an edited
// endpoint, starts that over. GUI thread only.
#pragma once

#include <algorithm>
#include <cstring>
#include <string>

namespace ui {

struct ModelProbeSchedule {
    enum class Outcome {
        Listed,    // the endpoint answered with its models
        Failed,    // unreachable, refused, or no credential
        LaneBusy,  // an agent turn held the worker's lane: no answer either way
    };

    bool inFlight = false;
    bool failed = false;  // the last answer: drives the picker's "unreachable" state
    std::string wire, baseUrl, apiKey;  // the request last sent

    // `listedBefore`: the answer before this one, to the same request, was Listed too.
    static double waitSeconds(Outcome outcome, bool loopbackEndpoint, bool listedBefore) {
        switch (outcome) {
        case Outcome::LaneBusy: return 5.0;
        case Outcome::Failed: return 60.0;
        case Outcome::Listed: break;
        }
        if (!loopbackEndpoint) return 600.0;
        return listedBefore ? 60.0 : 5.0;
    }

    bool sameRequest(const char* w, const char* base, const char* key) const {
        return wire == w && baseUrl == base && apiKey == key;
    }

    // Whether this request may be sent at `now`. Called every frame: allocates nothing.
    // An edited endpoint or key is a new question,
    // not a repeat, so it waits only the 5 s that keep a field being typed into from sending
    // a request per keystroke.
    bool due(double now, const char* w, const char* base, const char* key) const {
        if (inFlight) return false;
        return now >= (sameRequest(w, base, key) ? next_ : std::min(next_, settledAt_ + 5.0));
    }

    // An answer that is still current: one another slot with the same request can reuse.
    bool current(double now) const { return !inFlight && now < next_; }
    double answeredAt() const { return settledAt_; }

    void sent(double now, const char* w, const char* base, const char* key) {
        inFlight = true;
        if (!sameRequest(w, base, key)) listed_ = false;  // a new endpoint starts fast again
        wire = w;
        baseUrl = base;
        apiKey = key;
        settledAt_ = now;
    }

    void answered(double now, Outcome outcome, bool loopbackEndpoint) {
        inFlight = false;
        if (outcome != Outcome::LaneBusy) failed = outcome == Outcome::Failed;
        settledAt_ = now;
        next_ = now + waitSeconds(outcome, loopbackEndpoint, listed_);
        if (outcome != Outcome::LaneBusy) listed_ = outcome == Outcome::Listed;
    }

    // Takes over another slot's current answer to the same request.
    void adopt(const ModelProbeSchedule& other) {
        failed = other.failed;
        listed_ = other.listed_;
        wire = other.wire;
        baseUrl = other.baseUrl;
        apiKey = other.apiKey;
        settledAt_ = other.settledAt_;
        next_ = other.next_;
    }

    // The next call to due() answers yes: the user asked for a refresh.
    void forget() {
        failed = false;
        listed_ = false;
        next_ = -1e9;
    }

private:
    bool listed_ = false;      // the last answer to this request listed models
    double next_ = -1e9;       // earliest time the same request may be sent again
    double settledAt_ = -1e9;  // when the last request was sent or answered
};

}  // namespace ui
