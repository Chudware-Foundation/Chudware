// build_watch.h — runs one document build on a thread of its own.
//
// A geometry-kernel call cannot be interrupted, and some never return or fault. The thread that
// asked for the build only waits here, so it keeps its document locks, can still answer its
// client and unwinds normally: compile_document turns the step that hung or crashed into a
// failed feature, as it does for one that throws. An abandoned thread works on its own copy of
// the inputs and is turned away before it could publish anything.
#pragma once

#include <nlohmann/json_fwd.hpp>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace chudware::doc {

struct BuildStop;

class BuildWatch {
public:
    BuildWatch(std::string doc_name, std::size_t feature_count);

    // Called by the build as it goes. Each throws once nobody waits for the build any more.
    void feature(std::size_t index, const std::string& id, const std::string& type,
                 const std::string& name);
    void fault_for_testing();
    void meshing(std::size_t body, const std::string& body_id);  // body 0: meshing is done
    // From here the build publishes into the caller's cache and is always waited for.
    void publishing();

private:
    friend std::optional<BuildStop> run_watched(const std::shared_ptr<BuildWatch>&,
                                                std::function<void()>);
    friend nlohmann::json compile_progress();
    friend nlohmann::json stop_builds(const std::string&);
    friend struct BuildThread;
    using Clock = std::chrono::steady_clock;
    void next_step();  // mtx_ held

    nlohmann::json describe() const;  // mtx_ held
    std::mutex mtx_;
    std::condition_variable changed_;
    const std::string doc_name_;
    const std::size_t count_;
    const std::vector<std::string> doc_ids_;
    const Clock::time_point started_ = Clock::now();
    Clock::time_point step_started_ = started_;
    Clock::duration asleep_{0};  // part of the current step the computer slept through
    std::size_t index_ = 0, body_ = 0;
    std::string id_, type_, name_, body_id_;
    std::string blame_;  // the feature a hang or crash right now belongs to; empty: none
    std::exception_ptr error_;
    bool publishing_ = false, done_ = false, crashed_ = false, abandoned_ = false;
    bool stop_requested_ = false;
};

// Why the caller stopped waiting for a build, and the step it was in.
struct BuildStop {
    enum class Reason { TimedOut, Crashed, Requested };
    Reason reason = Reason::TimedOut;
    std::string feature_id;  // empty: not inside one feature
    bool publishing = false;  // crashed while writing the caller's cache
    std::string message;     // for the feature's status
};

// Runs `build` on its own thread and waits. Returns nothing once it finished; what it threw is
// thrown here. Returns why when one step ran past the limit (CHUDWARE_BUILD_STEP_S seconds,
// default 1200, 0 = none), crashed, or was stopped, by stop_builds or because the client that
// asked is gone and the step still runs after 5 minutes. `build` may then still be running, so
// it must own everything it uses.
std::optional<BuildStop> run_watched(const std::shared_ptr<BuildWatch>& watch,
                                     std::function<void()> build);

// Stops the builds running for this document. {ok, stopped:[{doc_name, feature_id, ...}]}.
nlohmann::json stop_builds(const std::string& doc_id);

// Whether a build that was given up still runs, on shapes it shares with its document.
bool abandoned_build_running();

// The documents this thread holds locked (session.cpp).
std::vector<std::string> held_doc_ids();
// The documents this thread builds for: those it holds locked, and on a helper thread those
// named by a BuildOwnerScope.
std::vector<std::string> build_owners();

class BuildOwnerScope {
public:
    explicit BuildOwnerScope(std::vector<std::string> doc_ids);
    ~BuildOwnerScope();
    BuildOwnerScope(const BuildOwnerScope&) = delete;
    BuildOwnerScope& operator=(const BuildOwnerScope&) = delete;

private:
    std::vector<std::string> previous_;
};

}  // namespace chudware::doc
