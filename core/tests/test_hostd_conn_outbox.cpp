// hostd's per-connection outbox (hostd/conn_outbox.h) over the real local transport: a
// client that does not read its events must not delay whoever sends them, and must still
// see every line in send order once it reads. No engine or daemon process.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "../hostd/conn_outbox.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

using namespace chudware_ipc;
using hostd::ConnOutbox;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

namespace {

// One hostd-side connection and the client end of it, as IpcListener hands them out.
struct Pair {
    IpcListener listener;
    IpcConn server, client;
    Pair() {
        static int serial = 0;
#ifdef _WIN32
        const std::string path = "\\\\.\\pipe\\chudware-outbox-test-" +
            std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++serial);
#else
        const std::string path = "/tmp/chudware-outbox-test-" + std::to_string(getpid()) +
            "-" + std::to_string(++serial) + ".sock";
#endif
        std::string error;
        REQUIRE_MESSAGE(listener.listen(path, error), error);
        client = connectTo(path, error);
        REQUIRE_MESSAGE(client.valid(), error);
        server = listener.accept(2000);
        REQUIRE(server.valid());
    }
};

double msSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Far more than the transport buffers hold (a 64 KB pipe, a few hundred KB of socket
// buffer), so a direct write to a client that is not reading would block.
constexpr int kEvents = 24;
std::string bigEvent(int index) {
    return "{\"event\":\"doc.changed\",\"n\":" + std::to_string(index) + ",\"pad\":\"" +
           std::string(1 << 20, 'x') + "\"}";
}

}  // namespace

TEST_CASE("events for a client that is not reading do not delay their sender") {
    Pair pipe;
    std::atomic<int> failures{0};
    ConnOutbox outbox(pipe.server, 256u << 20, [&](bool) { ++failures; });
    outbox.start();

    // The subscriber reads nothing while a mutation's events are sent to it.
    double worstMs = 0;
    const auto begin = Clock::now();
    for (int i = 0; i < kEvents; ++i) {
        const std::string line = bigEvent(i);
        const auto start = Clock::now();
        REQUIRE(outbox.event(line) == ConnOutbox::Queued::ok);
        worstMs = std::max(worstMs, msSince(start));
    }
    MESSAGE("queued " << kEvents << " x 1 MB events for a non-reading client in "
                      << msSince(begin) << " ms, worst single send " << worstMs << " ms");
    CHECK(worstMs < 1000);
    CHECK_FALSE(outbox.flush(milliseconds(200)));  // still unread: the client is behind

    // A reply sent after them waits for its own write only, on its own thread.
    auto reply = std::async(std::launch::async, [&] { return outbox.reply("{\"id\":7}"); });
    CHECK(reply.wait_for(milliseconds(200)) == std::future_status::timeout);

    // Once the client reads, it gets every line whole and in send order.
    std::string line;
    for (int i = 0; i < kEvents; ++i) {
        REQUIRE(pipe.client.readLine(line, 10000));
        CHECK(line == bigEvent(i));
    }
    REQUIRE(pipe.client.readLine(line, 10000));
    CHECK(line == "{\"id\":7}");
    CHECK(reply.get());
    CHECK(outbox.flush(milliseconds(2000)));
    CHECK(failures == 0);
}

TEST_CASE("a client too far behind is refused further events, not queued without bound") {
    Pair pipe;
    ConnOutbox outbox(pipe.server, 3u << 20, [](bool) {});
    outbox.start();
    int accepted = 0;
    ConnOutbox::Queued last = ConnOutbox::Queued::ok;
    for (int i = 0; i < 8 && last == ConnOutbox::Queued::ok; ++i) {
        last = outbox.event(bigEvent(i));
        if (last == ConnOutbox::Queued::ok) ++accepted;
    }
    // The caller (Server::sendConnectionEvent) disconnects the client on this result.
    CHECK(last == ConnOutbox::Queued::overflow);
    CHECK(accepted >= 1);
    CHECK(accepted <= 3);

    // Stopping ends the write blocked on the unread pipe and fails a waiting reply.
    auto reply = std::async(std::launch::async, [&] { return outbox.reply("{\"id\":1}"); });
    std::this_thread::sleep_for(milliseconds(50));
    const auto start = Clock::now();
    outbox.stop();
    CHECK(msSince(start) < 2000);
    CHECK_FALSE(reply.get());
    CHECK(outbox.event("{}") == ConnOutbox::Queued::closed);
}

TEST_CASE("a failed write reports the lost event once and closes the outbox") {
    Pair pipe;
    std::promise<bool> lost;
    ConnOutbox outbox(pipe.server, 256u << 20, [&](bool eventLost) { lost.set_value(eventLost); });
    outbox.start();
    pipe.client.close();  // the peer is gone
    // Enough to overrun the transport buffer, so the failure surfaces on every platform.
    for (int i = 0; i < 4; ++i) outbox.event(bigEvent(i));
    auto reported = lost.get_future();
    REQUIRE(reported.wait_for(std::chrono::seconds(15)) == std::future_status::ready);
    CHECK(reported.get());
    CHECK(outbox.event("{}") == ConnOutbox::Queued::closed);
    CHECK_FALSE(outbox.reply("{\"id\":2}"));
}

TEST_CASE("a burst of progress events behind a slow reader is coalesced, not a disconnect") {
    // 2026-12-17 demo: an FEA turn's sim.progress burst filled a browser connection's
    // backlog. Progress only reports the solver's current phase, so the stale ones go.
    Pair pipe;
    ConnOutbox outbox(pipe.server, 4u << 20, [](bool) {});
    outbox.start();
    const auto progress = [](int i) {
        return "{\"data\":{\"type\":\"sim.progress\",\"n\":" + std::to_string(i) + ",\"pad\":\"" +
               std::string(512 << 10, 'p') + "\"},\"event\":\"agent.event\"}";
    };
    for (int i = 0; i < 64; ++i) CHECK(outbox.event(progress(i), true) == ConnOutbox::Queued::ok);
    // A tool row (not progress) after the burst still fits: progress made room for it.
    const std::string row = bigEvent(99);
    CHECK(outbox.event(row) == ConnOutbox::Queued::ok);
    CHECK(outbox.droppedProgress() > 0);

    // The client reads whole lines in order; the row arrives after the progress kept.
    std::string line;
    int lastProgress = -1;
    for (;;) {
        REQUIRE(pipe.client.readLine(line, 10000));
        if (line == row) break;
        const auto at = line.find("\"n\":");
        REQUIRE(at != std::string::npos);
        const int n = std::stoi(line.substr(at + 4));
        CHECK(n > lastProgress);
        lastProgress = n;
    }
    CHECK(outbox.flush(milliseconds(2000)));

    // Without progress to discard, a client too far behind still overflows.
    ConnOutbox full(pipe.server, 2u << 20, [](bool) {});
    CHECK(full.event(bigEvent(0)) == ConnOutbox::Queued::ok);
    CHECK(full.event(bigEvent(1)) == ConnOutbox::Queued::overflow);
}
