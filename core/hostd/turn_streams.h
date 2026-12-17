// turn_streams.h: agent turns owned by hostd, not by the connection that started them.
//
// An online turn (agent_admin_turn) runs for minutes to hours on its requester's dispatch
// thread while its events stream back. The GUI's connection can drop meanwhile (a hostd
// write stall, a gateway bridge recycle, an IPC hiccup) and the turn keeps running in its
// worker. This registry keeps each turn's recent events (sequence-numbered, bounded) and its
// final reply, so a new connection can re-attach (agent_turn_attach): it receives the events
// it missed, then the live ones, then the final reply. A turn nobody is attached to for the
// grace period is reported by sweep() so hostd stops it: nothing runs headless.
//
// Lock order: this registry's mutex is always taken BEFORE hostd's client/cell mutexes
// (delivery callbacks run under it), never after.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace hostd {

struct TurnStreamLimits {
    std::size_t maxEvents = 4096;              // buffered events per turn
    std::size_t maxBytes = 8u << 20;           // buffered event bytes per turn
    long long orphanGraceMs = 120000;          // detached this long -> stop the turn
    long long finishedRetentionMs = 600000;    // a finished reply stays attachable
    std::size_t maxFinished = 64;              // finished turns kept at most
};

class TurnStreams {
public:
    using Limits = TurnStreamLimits;
    enum class Attach { ok, unknown, foreign };
    // A turn to stop: nobody has been attached for the grace period.
    struct Orphan {
        std::string run, session;
        nlohmann::json control;  // byok_* fields the worker's cancel matches against
        nlohmann::json ctx;      // cell request context (empty on the desktop)
    };
    using IsAlive = std::function<bool(int clientId)>;

    TurnStreams() : limits_() {}
    explicit TurnStreams(Limits limits) : limits_(limits) {}

    // CHUDWARE_HOSTD_TURN_ORPHAN_GRACE_S overrides the detached-turn grace (tests).
    static Limits limitsFromEnv() {
        Limits limits;
        if (const char* s = std::getenv("CHUDWARE_HOSTD_TURN_ORPHAN_GRACE_S"); s && *s)
            limits.orphanGraceMs = std::max(1LL, std::atoll(s)) * 1000;
        return limits;
    }

    void begin(const std::string& run, const std::string& session, const std::string& actor,
               int requester, nlohmann::json control, nlohmann::json ctx, long long nowMs) {
        std::lock_guard<std::mutex> lock(mtx_);
        auto turn = std::make_shared<Turn>();
        turn->session = session;
        turn->actor = actor;
        turn->control = std::move(control);
        turn->ctx = std::move(ctx);
        turn->subscribers.insert(requester);
        turn->lastAttachedMs = nowMs;
        turns_[run] = std::move(turn);
    }

    // Stamp `turn_seq` on one event, buffer it and hand it to `deliver` (still under the
    // registry lock, so an attach never interleaves its replay with a newer live event)
    // together with the connections attached to the turn. An unknown run is delivered
    // unstamped with no subscribers.
    void publish(const std::string& run, const nlohmann::json& data,
                 const std::function<void(const std::string& encoded,
                                          const std::set<int>& subscribers)>& deliver) {
        std::string encoded = data.dump();
        std::lock_guard<std::mutex> lock(mtx_);
        const auto it = turns_.find(run);
        if (it == turns_.end() || !data.is_object()) {
            deliver(encoded, {});
            return;
        }
        Turn& turn = *it->second;
        // The worker's own fields are kept; turn_seq is hostd's. Stamped textually so a large
        // streamed message is not copied into a second JSON tree per event.
        const std::string seq = "\"turn_seq\":" + std::to_string(++turn.lastSeq);
        encoded.insert(1, data.empty() ? seq : seq + ",");
        turn.bytes += encoded.size();
        turn.events.emplace_back(turn.lastSeq, encoded);
        while (!turn.events.empty() &&
               (turn.events.size() > limits_.maxEvents || turn.bytes > limits_.maxBytes)) {
            turn.bytes -= turn.events.front().second.size();
            turn.events.pop_front();
            turn.truncated = true;
        }
        deliver(turn.events.empty() ? encoded : turn.events.back().second, turn.subscribers);
    }

    void finish(const std::string& run, nlohmann::json reply, bool isError, long long nowMs) {
        std::lock_guard<std::mutex> lock(mtx_);
        const auto it = turns_.find(run);
        if (it == turns_.end()) return;
        Turn& turn = *it->second;
        turn.done = true;
        turn.reply = std::move(reply);
        turn.isError = isError;
        turn.finishedMs = nowMs;
        // The reply carries the outcome; the event history is no longer needed.
        turn.events.clear();
        turn.bytes = 0;
        changed_.notify_all();
    }

    // Subscribe `clientId` and replay, through `replay` and under the lock, the buffered
    // events after `afterSeq`. `actor` must match the turn's owner (empty on the desktop).
    Attach attach(const std::string& run, const std::string& actor, int clientId,
                  std::uint64_t afterSeq, const std::function<void(const std::string&)>& replay,
                  bool& truncated, long long nowMs) {
        std::lock_guard<std::mutex> lock(mtx_);
        const auto it = turns_.find(run);
        if (it == turns_.end()) return Attach::unknown;
        Turn& turn = *it->second;
        if (turn.actor != actor) return Attach::foreign;
        truncated = turn.truncated && (turn.events.empty()
                                           ? afterSeq < turn.lastSeq
                                           : afterSeq + 1 < turn.events.front().first);
        for (const auto& [seq, encoded] : turn.events)
            if (seq > afterSeq) replay(encoded);
        if (!turn.done) turn.subscribers.insert(clientId);
        turn.lastAttachedMs = nowMs;
        return Attach::ok;
    }

    // Wait for the turn's reply while `gone` stays false (polled). False when the waiter
    // gave up first; it is then no longer attached.
    bool wait(const std::string& run, int clientId, const std::function<bool()>& gone,
              nlohmann::json& reply, bool& isError) {
        std::unique_lock<std::mutex> lock(mtx_);
        const auto it = turns_.find(run);
        if (it == turns_.end()) return false;
        const std::shared_ptr<Turn> turn = it->second;
        while (!turn->done) {
            if (gone()) {
                turn->subscribers.erase(clientId);
                return false;
            }
            changed_.wait_for(lock, std::chrono::milliseconds(200));
        }
        turn->subscribers.erase(clientId);
        reply = turn->reply;
        isError = turn->isError;
        return true;
    }

    // The turn still has a live attached connection.
    bool attached(const std::string& run, const IsAlive& alive) {
        std::lock_guard<std::mutex> lock(mtx_);
        const auto it = turns_.find(run);
        return it != turns_.end() && anyAlive(*it->second, alive);
    }

    // Running turns of `session` that nobody is attached to.
    std::vector<Orphan> detached(const std::string& session, const IsAlive& alive) {
        std::lock_guard<std::mutex> lock(mtx_);
        std::vector<Orphan> out;
        for (auto& [run, turn] : turns_)
            if (!turn->done && turn->session == session && !anyAlive(*turn, alive))
                out.push_back({run, turn->session, turn->control, turn->ctx});
        return out;
    }

    // Housekeeping: forget expired finished turns and report each running turn that has
    // had no live attachment for the grace period (once per turn).
    std::vector<Orphan> sweep(long long nowMs, const IsAlive& alive) {
        std::lock_guard<std::mutex> lock(mtx_);
        std::vector<Orphan> out;
        std::vector<std::pair<long long, std::string>> finished;
        for (auto it = turns_.begin(); it != turns_.end();) {
            Turn& turn = *it->second;
            if (turn.done) {
                if (nowMs - turn.finishedMs >= limits_.finishedRetentionMs) {
                    it = turns_.erase(it);
                    continue;
                }
                finished.emplace_back(turn.finishedMs, it->first);
            } else if (anyAlive(turn, alive)) {
                turn.lastAttachedMs = nowMs;
            } else if (!turn.stopRequested && nowMs - turn.lastAttachedMs >= limits_.orphanGraceMs) {
                turn.stopRequested = true;
                out.push_back({it->first, turn.session, turn.control, turn.ctx});
            }
            ++it;
        }
        if (finished.size() > limits_.maxFinished) {
            std::sort(finished.begin(), finished.end());
            for (std::size_t i = 0; i + limits_.maxFinished < finished.size(); ++i)
                turns_.erase(finished[i].second);
        }
        return out;
    }

    std::size_t size() {
        std::lock_guard<std::mutex> lock(mtx_);
        return turns_.size();
    }

private:
    struct Turn {
        std::string session, actor;
        nlohmann::json control, ctx;
        std::set<int> subscribers;
        std::deque<std::pair<std::uint64_t, std::string>> events;
        std::size_t bytes = 0;
        std::uint64_t lastSeq = 0;
        bool truncated = false;
        bool done = false, isError = false, stopRequested = false;
        nlohmann::json reply;
        long long lastAttachedMs = 0, finishedMs = 0;
    };

    // Caller holds mtx_. Prunes connections that are gone.
    static bool anyAlive(Turn& turn, const IsAlive& alive) {
        for (auto it = turn.subscribers.begin(); it != turn.subscribers.end();) {
            if (alive(*it)) return true;
            it = turn.subscribers.erase(it);
        }
        return false;
    }

    const Limits limits_;
    std::mutex mtx_;
    std::condition_variable changed_;
    std::map<std::string, std::shared_ptr<Turn>> turns_;
};

}  // namespace hostd
