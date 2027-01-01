// build_watch.cpp — see build_watch.h.
#include "doc/build_watch.h"

#include "doc/document.h"
#include "doc/request_cancel.h"
#include "geom/booleans.h"
#include "prof/sampler.h"
#include "util/hardware_fault.h"
#include "util/thread_pool.h"

#include <OSD_Parallel.hxx>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#endif

namespace chudware::doc {

using nlohmann::json;

namespace {

struct BuildAbandoned {};

// Never held together with a BuildWatch::mtx_ taken first.
std::mutex g_builds_mtx;
std::set<std::shared_ptr<BuildWatch>> g_builds;
std::deque<json> g_stopped;  // the last few steps that were given up, for the host's log
std::uint64_t g_stopped_count = 0;
std::atomic<int> g_abandoned{0};

thread_local std::vector<std::string> t_build_owners;

double seconds(std::chrono::steady_clock::duration d) {
    return std::round(std::chrono::duration<double>(d).count() * 10.0) / 10.0;
}

std::chrono::seconds step_limit() {
    if (const char* set = std::getenv("CHUDWARE_BUILD_STEP_S")) {
        char* end = nullptr;
        const long value = std::strtol(set, &end, 10);
        if (end != set && *end == '\0' && value >= 0) return std::chrono::seconds(value);
    }
    return std::chrono::minutes(20);
}

// How long a step may go on once the client that asked for it has gone: an ordinary step still
// completes, a stuck one frees its document.
constexpr auto kUnattendedStep = std::chrono::minutes(5);

bool client_gone() {
    const auto& cancel = request_cancel;
    const int stop = cancel.check ? cancel.check(cancel.user) : 0;
    return stop && stop != kRequestWaitedEnough;
}

std::string spoken(std::chrono::seconds limit) {
    const long long s = limit.count();
    return s >= 120 ? std::to_string(s / 60) + " minutes" : std::to_string(s) + " seconds";
}

constexpr const char* kNotAgain =
    "The part is otherwise unaffected. Change this step or one before it; the same step is not "
    "tried again until Chudware restarts.";

// Tests name a feature to hang or crash on: CHUDWARE_TEST_BUILD_FAULT="hang:<name>", "crash:"
// for the build's own thread, and "crash-helper:" or "crash-beside:" for one of the kernel's
// helper threads, or the build's own while they work with it.
bool fault_wanted(const char* kind, const std::string& name) {
    const char* set = std::getenv("CHUDWARE_TEST_BUILD_FAULT");
    return set && !name.empty() && std::string(kind) + ":" + name == set;
}

void crash() {
    static volatile int* volatile nowhere = nullptr;  // a compiler may drop a write it knows is one
    *nowhere = 1;
}

void crash_among_helpers(bool on_helper) {
    const auto caller = std::this_thread::get_id();
    std::atomic<bool> joined{false};
    OSD_Parallel::For(0, 1000, [&](int) {
        const bool helper = std::this_thread::get_id() != caller;
        if (helper) joined = true;
        if (helper == on_helper && joined) crash();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    });
}

}  // namespace

bool abandoned_build_running() { return g_abandoned > 0; }

BuildWatch::BuildWatch(std::string doc_name, std::size_t feature_count)
    : doc_name_(std::move(doc_name)), count_(feature_count), doc_ids_(build_owners()) {}

void BuildWatch::next_step() {
    if (abandoned_) throw BuildAbandoned{};
    step_started_ = Clock::now();
    asleep_ = {};
}

void BuildWatch::feature(std::size_t index, const std::string& id, const std::string& type,
                         const std::string& name) {
    std::lock_guard<std::mutex> lock(mtx_);
    next_step();
    index_ = index;
    id_ = id;
    type_ = type;
    name_ = name;
    blame_ = id;
}

void BuildWatch::fault_for_testing() {
    if (fault_wanted("crash", name_)) crash();
    if (fault_wanted("crash-helper", name_)) crash_among_helpers(true);
    if (fault_wanted("crash-beside", name_)) crash_among_helpers(false);
    if (fault_wanted("hang", name_))
        for (int after = 0; after < 10;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            std::lock_guard<std::mutex> lock(mtx_);
            if (abandoned_) ++after;
        }
}

void BuildWatch::meshing(std::size_t body, const std::string& body_id) {
    std::lock_guard<std::mutex> lock(mtx_);
    next_step();
    body_ = body;
    body_id_ = body_id;
    // A split piece "<fid>#k" belongs to its feature. Outside the bodies none is at work.
    blame_ = body ? body_id.substr(0, body_id.find('#')) : std::string();
}

void BuildWatch::publishing() {
    std::lock_guard<std::mutex> lock(mtx_);
    next_step();
    publishing_ = true;
}

json BuildWatch::describe() const {
    const auto now = Clock::now();
    json row{{"doc_name", doc_name_},     {"feature_index", index_},
             {"feature_count", count_},   {"feature_id", id_},
             {"feature_type", type_},     {"feature_name", name_},
             {"feature_elapsed_s", seconds(now - step_started_ - asleep_)},
             {"compile_elapsed_s", seconds(now - started_)}};
    if (body_) {
        row["phase"] = "tessellation";
        row["body_index"] = body_;
        row["body_key"] = body_id_;
    }
    return row;
}

struct BuildThread {
    std::shared_ptr<BuildWatch> watch;
    std::function<void()> build;
    bool sampled = false;
    unsigned fault = 0;
    void* fault_at = nullptr;

    static void finish(BuildWatch& watch, std::exception_ptr error, bool crashed) {
        std::lock_guard<std::mutex> lock(watch.mtx_);
        watch.error_ = std::move(error);
        (crashed ? watch.crashed_ : watch.done_) = true;
        if (watch.abandoned_) --g_abandoned;
        watch.changed_.notify_all();
    }

    static void run(BuildThread* self) {
        std::exception_ptr error;
        try {
            prof::TargetScope target(self->sampled);
            self->build();
        } catch (...) {
            error = std::current_exception();
        }
        // The build's copies go before the caller, or an exit, can overtake them.
        const auto watch = std::move(self->watch);
        delete self;
        finish(*watch, std::move(error), false);
    }

    static void crashed(BuildThread* self, const std::string& fault) {
        // `self` is left allocated: the interrupted build's state is not safe to destroy.
        finish(*self->watch, std::make_exception_ptr(std::runtime_error(fault)), true);
    }

#ifdef _WIN32
    static int note_fault(BuildThread* self, EXCEPTION_POINTERS* info) {
        self->fault = info->ExceptionRecord->ExceptionCode;
        self->fault_at = info->ExceptionRecord->ExceptionAddress;
        return util::crash_filter(info);
    }

    static void crashed(BuildThread* self) {
        crashed(self, util::describe_fault(self->fault, self->fault_at));
    }

    static unsigned __stdcall entry(void* raw) {
        ULONG keep = 64u << 10;  // for looking at a stack overflow
        SetThreadStackGuarantee(&keep);
        __try {
            geom::install_kernel_signal_handlers();
            run(static_cast<BuildThread*>(raw));
        } __except (note_fault(static_cast<BuildThread*>(raw), GetExceptionInformation())) {
            crashed(static_cast<BuildThread*>(raw));
        }
        return 0;
    }
#endif
};

std::optional<BuildStop> run_watched(const std::shared_ptr<BuildWatch>& watch,
                                     std::function<void()> build) {
    const auto limit = step_limit();
    const bool sampled = prof::is_target();
    // A pool worker must not wait for a thread that would queue work on its own pool.
    const bool inline_only = pool::in_forked_child() || pool::shared().in_worker();
    struct Listed {
        const std::shared_ptr<BuildWatch>& watch;
        explicit Listed(const std::shared_ptr<BuildWatch>& w) : watch(w) {
            std::lock_guard<std::mutex> lock(g_builds_mtx);
            g_builds.insert(watch);
        }
        ~Listed() {
            std::lock_guard<std::mutex> lock(g_builds_mtx);
            g_builds.erase(watch);
        }
    } listed(watch);

    std::thread thread;
#ifdef _WIN32
    HANDLE handle = nullptr;
#endif
    bool started = false;
    if (!inline_only) {
        auto* work = new BuildThread{watch, build, sampled};
#ifdef _WIN32
        // Kernel algorithms recurse deeply; the 1 MB a thread gets by default is not enough
        // for every model, and running out of it is a crash.
        handle = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 64u << 20, &BuildThread::entry,
                                                         work, STACK_SIZE_PARAM_IS_A_RESERVATION,
                                                         nullptr));
        started = handle != nullptr;
#else
        try {
            thread = std::thread([work] {
                geom::install_kernel_signal_handlers();
                std::string fault;
                if (!util::ran_to_end([work] { BuildThread::run(work); }, fault))
                    BuildThread::crashed(work, fault);
            });
            started = true;
        } catch (const std::system_error&) {
        }
#endif
        if (!started) delete work;
    }
    if (!started) {
        build();
        return std::nullopt;
    }
    build = nullptr;

    std::optional<BuildStop> stop;
    json row;
    std::exception_ptr error;
    {
        std::unique_lock<std::mutex> lock(watch->mtx_);
        auto last = BuildWatch::Clock::now();
        while (!watch->done_ && !watch->crashed_) {
            const auto ran = last - watch->step_started_ - watch->asleep_;
            const bool overdue = limit.count() > 0 && ran >= limit;
            const bool requested = watch->stop_requested_ ||
                                   (ran >= kUnattendedStep && client_gone());
            if (!watch->publishing_ && (requested || overdue)) {
                watch->abandoned_ = true;
                ++g_abandoned;
                stop.emplace();
                stop->reason = requested ? BuildStop::Reason::Requested
                                         : BuildStop::Reason::TimedOut;
                break;
            }
            BuildWatch::Clock::duration wait = std::chrono::seconds(1);
            if (limit.count() > 0 && !watch->publishing_)
                wait = std::clamp<BuildWatch::Clock::duration>(
                    limit - ran, std::chrono::milliseconds(1), wait);
            watch->changed_.wait_for(lock, wait);
            const auto now = BuildWatch::Clock::now();
            if (now - last > std::chrono::seconds(10)) watch->asleep_ += now - last;
            last = now;
        }
        if (watch->crashed_) {
            stop.emplace();
            stop->reason = BuildStop::Reason::Crashed;
        }
        error = watch->error_;
        if (stop) {
            stop->feature_id = watch->blame_;
            stop->publishing = watch->publishing_;
            row = watch->describe();
        }
    }
#ifdef _WIN32
    // An abandoned step keeps its priority: starved on a busy computer, it would hold the
    // locks it shares with every other build, such as the heap's, for seconds at a time.
    if (!stop || stop->reason == BuildStop::Reason::Crashed)
        WaitForSingleObject(handle, INFINITE);
    CloseHandle(handle);
#else
    if (stop) thread.detach();
    else thread.join();
#endif
    if (sampled) prof::set_target();
    if (!stop) {
        if (error) std::rethrow_exception(error);
        return std::nullopt;
    }

    const char* reason = "requested";
    if (stop->reason == BuildStop::Reason::TimedOut) {
        reason = "timed_out";
        stop->message = (row.contains("body_index")
                             ? "meshing the body this step made did not finish within "
                             : "this step did not finish within ") +
                        spoken(limit) + " and was stopped. " + kNotAgain;
    } else if (stop->reason == BuildStop::Reason::Crashed) {
        reason = "crashed";
        stop->message = std::string("the geometry kernel crashed on this step. ") + kNotAgain;
        try { std::rethrow_exception(error); }
        catch (const std::exception& e) { row["fault"] = e.what(); }
    } else {
        stop->message = "the build was stopped on request before this step was built";
    }
    row["reason"] = reason;
    std::lock_guard<std::mutex> lock(g_builds_mtx);
    row["serial"] = ++g_stopped_count;
    g_stopped.push_back(std::move(row));
    if (g_stopped.size() > 16) g_stopped.pop_front();
    return stop;
}

json compile_progress() {
    json rows = json::array(), stopped = json::array();
    std::lock_guard<std::mutex> lock(g_builds_mtx);
    for (const auto& watch : g_builds) {
        std::lock_guard<std::mutex> state(watch->mtx_);
        rows.push_back(watch->describe());
    }
    for (const json& row : g_stopped) stopped.push_back(row);
    return {{"ok", true}, {"compiles", std::move(rows)}, {"stopped", std::move(stopped)},
            {"abandoned", g_abandoned.load()}};
}

json stop_builds(const std::string& doc_id) {
    json stopped = json::array();
    std::lock_guard<std::mutex> lock(g_builds_mtx);
    for (const auto& watch : g_builds) {
        const auto& ids = watch->doc_ids_;
        if (std::find(ids.begin(), ids.end(), doc_id) == ids.end()) continue;
        std::lock_guard<std::mutex> state(watch->mtx_);
        watch->stop_requested_ = true;
        watch->changed_.notify_all();
        stopped.push_back(watch->describe());
    }
    return {{"ok", true}, {"stopped", std::move(stopped)}};
}

BuildOwnerScope::BuildOwnerScope(std::vector<std::string> doc_ids)
    : previous_(std::exchange(t_build_owners, std::move(doc_ids))) {}
BuildOwnerScope::~BuildOwnerScope() { t_build_owners = std::move(previous_); }

std::vector<std::string> build_owners() {
    std::vector<std::string> ids = held_doc_ids();
    ids.insert(ids.end(), t_build_owners.begin(), t_build_owners.end());
    return ids;
}

}  // namespace chudware::doc
