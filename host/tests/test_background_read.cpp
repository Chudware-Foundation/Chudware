// core::BackgroundRead: a value the frame loop needs from the disk is read on another thread,
// and get() never waits for that read. GL-free.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

#include "core/background_read.h"

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

int g_failures = 0;

void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

template <class Condition>
bool eventually(Condition condition, Clock::duration limit = 5s) {
    const auto deadline = Clock::now() + limit;
    while (Clock::now() < deadline) {
        if (condition()) return true;
        std::this_thread::sleep_for(2ms);
    }
    return condition();
}

double msSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// A reader that takes 300 ms, as a file read does on a busy disk: no get() may wait for it.
void slowReaderNeverBlocksTheCaller() {
    std::atomic<int> reads{0};
    std::atomic<bool> onCallerThread{false};
    const auto caller = std::this_thread::get_id();
    core::BackgroundRead<int> value([&] {
        if (std::this_thread::get_id() == caller) onCallerThread = true;
        std::this_thread::sleep_for(300ms);
        return ++reads;
    }, 10ms);

    double worst = 0.0;
    bool sawNull = false;
    const auto start = Clock::now();
    while (msSince(start) < 700.0) {
        const auto before = Clock::now();
        const auto got = value.get();
        worst = std::max(worst, msSince(before));
        if (!got) sawNull = true;
        std::this_thread::sleep_for(1ms);
    }
    std::printf("slow reader: worst get() %.3f ms over 700 ms of 300 ms reads\n", worst);
    check(worst < 50.0, "get() returns without waiting for a 300 ms read");
    check(sawNull, "get() is null until the first read has finished");
    check(!onCallerThread, "the reader never runs on the calling thread");
    check(eventually([&] { return value.get() != nullptr; }), "the first read is delivered");
}

void deliversChangesAndKeepsAnUnchangedValue() {
    std::atomic<int> source{1};
    std::atomic<int> changes{0};
    core::BackgroundRead<int> value([&] { return source.load(); }, 5ms, [&] { ++changes; });

    check(eventually([&] { const auto v = value.get(); return v && *v == 1; }),
          "the first value arrives");
    check(eventually([&] { return changes.load() == 1; }), "the first value is reported as a change");
    const auto first = value.get();
    for (int i = 0; i < 20; ++i) {
        value.get();
        std::this_thread::sleep_for(5ms);
    }
    check(value.get() == first, "an unchanged value keeps the same object");
    check(changes.load() == 1, "an unchanged value is not reported again");

    source = 2;
    check(eventually([&] { const auto v = value.get(); return v && *v == 2; }),
          "a new value arrives at the next period");
    check(eventually([&] { return changes.load() == 2; }), "a new value is reported");
    std::this_thread::sleep_for(50ms);
    check(changes.load() == 2, "a new value is reported once");
}

void refreshReadsWithoutWaitingForThePeriod() {
    std::atomic<int> source{1};
    core::BackgroundRead<int> value([&] { return source.load(); }, 60s);
    check(eventually([&] { return value.get() != nullptr; }), "the first value arrives");
    source = 7;
    value.refresh();
    const auto start = Clock::now();
    check(eventually([&] { const auto v = value.get(); return v && *v == 7; }, 5s),
          "refresh() reads again at once");
    check(msSince(start) < 5000.0, "refresh() does not wait for the 60 s period");
}

void stopsPollingWhenNobodyAsks() {
    std::atomic<int> reads{0};
    core::BackgroundRead<int> value([&] { return ++reads; }, 5ms);
    check(eventually([&] { return value.get() != nullptr; }), "the first value arrives");
    // No get() from here on: after two periods the reader must stop. A loaded machine may run
    // a read that had already started late, so look for a quiet 200 ms, several times over.
    int parkedAt = -1;
    const bool parked = eventually([&] {
        parkedAt = reads.load();
        std::this_thread::sleep_for(200ms);
        return reads.load() == parkedAt;
    });
    check(parked, "no reads while nothing asks for the value");
    value.get();
    check(eventually([&] { return reads.load() > parkedAt; }), "asking again resumes the reads");
}

void failedReadKeepsTheLastValue() {
    std::atomic<bool> fail{false};
    std::atomic<int> attempts{0};
    core::BackgroundRead<std::string> value([&]() -> std::string {
        ++attempts;
        if (fail) throw std::runtime_error("unreadable");
        return "good";
    }, 5ms);
    check(eventually([&] { const auto v = value.get(); return v && *v == "good"; }),
          "the first value arrives");
    fail = true;
    const int before = attempts.load();
    check(eventually([&] { value.get(); return attempts.load() >= before + 3; }),
          "the reader keeps trying after a failed read");
    const auto kept = value.get();
    check(kept && *kept == "good", "a failed read keeps the last value");
}

}  // namespace

int main() {
    slowReaderNeverBlocksTheCaller();
    deliversChangesAndKeepsAnUnchangedValue();
    refreshReadsWithoutWaitingForThePeriod();
    stopsPollingWhenNobodyAsks();
    failedReadKeepsTheLastValue();
    std::printf("%s\n", g_failures ? "test_background_read FAILED" : "test_background_read ok");
    return g_failures ? 1 : 0;
}
