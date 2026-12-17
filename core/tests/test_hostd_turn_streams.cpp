// hostd's turn registry (hostd/turn_streams.h): a turn outlives the connection that started
// it. Its events are numbered and buffered so a new connection can re-attach, get what it
// missed and the final reply; a turn nobody attaches to is reported for stopping once.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "../hostd/turn_streams.h"

#include <atomic>
#include <set>
#include <string>
#include <thread>
#include <vector>

using hostd::TurnStreams;
using nlohmann::json;

namespace {

struct Delivery {
    std::vector<std::pair<std::string, std::set<int>>> sent;
    std::function<void(const std::string&, const std::set<int>&)> fn() {
        return [this](const std::string& encoded, const std::set<int>& to) {
            sent.emplace_back(encoded, to);
        };
    }
};

std::uint64_t seqOf(const std::string& encoded) {
    return json::parse(encoded).at("turn_seq").get<std::uint64_t>();
}

}  // namespace

TEST_CASE("a re-attaching connection gets the missed events, then the live ones and the reply") {
    TurnStreams streams;
    std::set<int> alive{1};
    const auto isAlive = [&](int id) { return alive.count(id) > 0; };
    streams.begin("run-1", "chat", "", 1, json::object(), json::object(), 0);
    Delivery live;
    for (int i = 0; i < 3; ++i)
        streams.publish("run-1", json{{"kind", "assistant_delta"}, {"text", std::to_string(i)}},
                        live.fn());
    REQUIRE(live.sent.size() == 3);
    CHECK(seqOf(live.sent[2].first) == 3);
    CHECK(live.sent[0].second == std::set<int>{1});
    CHECK(json::parse(live.sent[1].first).at("text") == "1");  // worker fields kept

    alive.erase(1);  // the requester's connection drops mid-turn
    CHECK_FALSE(streams.attached("run-1", isAlive));
    std::vector<std::string> replay;
    bool truncated = true;
    REQUIRE(streams.attach("run-1", "", 2, 1, [&](const std::string& e) { replay.push_back(e); },
                           truncated, 10) == TurnStreams::Attach::ok);
    alive.insert(2);
    CHECK_FALSE(truncated);
    REQUIRE(replay.size() == 2);  // only what the client had not seen
    CHECK(seqOf(replay[0]) == 2);
    CHECK(seqOf(replay[1]) == 3);

    Delivery after;
    streams.publish("run-1", json{{"kind", "tool_call"}}, after.fn());
    REQUIRE(after.sent.size() == 1);
    CHECK(after.sent[0].second == std::set<int>{2});  // the dead requester was pruned
    CHECK(seqOf(after.sent[0].first) == 4);

    std::thread finisher([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        streams.finish("run-1", json{{"ok", true}, {"turn", {{"success", true}}}}, false, 20);
    });
    json reply;
    bool isError = true;
    REQUIRE(streams.wait("run-1", 2, [] { return false; }, reply, isError));
    finisher.join();
    CHECK_FALSE(isError);
    CHECK(reply.at("turn").at("success") == true);

    // A late re-attach after the turn ended still gets the reply at once.
    replay.clear();
    REQUIRE(streams.attach("run-1", "", 3, 4, [&](const std::string& e) { replay.push_back(e); },
                           truncated, 30) == TurnStreams::Attach::ok);
    CHECK(replay.empty());
    REQUIRE(streams.wait("run-1", 3, [] { return false; }, reply, isError));
    CHECK(reply.at("ok") == true);
}

TEST_CASE("only the owning actor attaches and an unknown run is named") {
    TurnStreams streams;
    streams.begin("run-a", "s", "alice", 1, json::object(), json::object(), 0);
    bool truncated = false;
    const auto none = [](const std::string&) {};
    CHECK(streams.attach("run-a", "bob", 2, 0, none, truncated, 0) == TurnStreams::Attach::foreign);
    CHECK(streams.attach("missing", "alice", 2, 0, none, truncated, 0) ==
          TurnStreams::Attach::unknown);
    CHECK(streams.attach("run-a", "alice", 2, 0, none, truncated, 0) == TurnStreams::Attach::ok);
}

TEST_CASE("a detached turn is reported for stopping once, after the grace period") {
    TurnStreams::Limits limits;
    limits.orphanGraceMs = 1000;
    TurnStreams streams(limits);
    std::set<int> alive{1};
    const auto isAlive = [&](int id) { return alive.count(id) > 0; };
    streams.begin("run-1", "chat", "", 1, json{{"byok_provider", "x"}}, json::object(), 0);
    CHECK(streams.sweep(5000, isAlive).empty());  // attached: never an orphan
    alive.clear();
    CHECK(streams.sweep(5500, isAlive).empty());  // within the grace period
    CHECK(streams.detached("chat", isAlive).size() == 1);
    const auto orphans = streams.sweep(6100, isAlive);
    REQUIRE(orphans.size() == 1);
    CHECK(orphans[0].run == "run-1");
    CHECK(orphans[0].control.at("byok_provider") == "x");
    CHECK(streams.sweep(9000, isAlive).empty());  // stop requested once
}

TEST_CASE("buffers stay bounded and finished turns expire") {
    TurnStreams::Limits limits;
    limits.maxEvents = 4;
    limits.finishedRetentionMs = 1000;
    TurnStreams streams(limits);
    streams.begin("run-1", "chat", "", 1, json::object(), json::object(), 0);
    Delivery sink;
    for (int i = 0; i < 10; ++i) streams.publish("run-1", json{{"i", i}}, sink.fn());
    std::vector<std::string> replay;
    bool truncated = false;
    streams.attach("run-1", "", 2, 0, [&](const std::string& e) { replay.push_back(e); },
                   truncated, 0);
    CHECK(truncated);
    REQUIRE(replay.size() == 4);
    CHECK(seqOf(replay.front()) == 7);
    streams.finish("run-1", json::object(), false, 100);
    streams.sweep(500, [](int) { return false; });
    CHECK(streams.size() == 1);
    streams.sweep(1200, [](int) { return false; });
    CHECK(streams.size() == 0);
}

TEST_CASE("events of a run hostd does not track pass through unstamped") {
    TurnStreams streams;
    Delivery sink;
    streams.publish("other", json{{"kind", "x"}}, sink.fn());
    REQUIRE(sink.sent.size() == 1);
    CHECK_FALSE(json::parse(sink.sent[0].first).contains("turn_seq"));
    CHECK(sink.sent[0].second.empty());
}
