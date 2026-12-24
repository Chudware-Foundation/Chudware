// The sub-agent chat the AI page shows is read from OMP's own journal files. These checks pin the
// parts that would show a user the wrong thing: who wrote a message, a half-written last line, a
// file that was replaced, and a sub-agent name that tries to leave the session's folder.
#include "ui/ai/omp_transcript.h"

#include <iostream>

namespace fs = std::filesystem;
using namespace ui::omp_transcript;

static int s_failures = 0;
static void check(bool ok, const char* what) {
    if (ok) return;
    ++s_failures;
    std::cerr << "FAIL: " << what << "\n";
}

static void write(const fs::path& path, const std::string& text, bool append = false) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc)) << text;
}

int main() {
    const std::string lines =
        R"({"type":"session_init","systemPrompt":"SECRET PROMPT","task":"Check the bracket"})" "\n"
        R"({"type":"message","message":{"role":"user","attribution":"agent","timestamp":2000,"content":[{"type":"text","text":"Check the bracket"}]}})" "\n"
        R"({"type":"message","message":{"role":"assistant","model":"sonnet","timestamp":3000,"content":[)"
        R"({"type":"thinking","thinking":"Look first"},{"type":"text","text":"On it."},)"
        R"({"type":"toolCall","id":"c1","name":"describe_part","intent":"Reading the part","arguments":{"doc":"bracket"}}]}})" "\n"
        R"({"type":"custom","customType":"tool_execution"})" "\n"
        R"({"type":"message","message":{"role":"toolResult","toolCallId":"c1","toolName":"describe_part","isError":true,"content":[{"type":"text","text":"no such part"}]}})" "\n"
        R"({"type":"custom_message","customType":"irc:incoming","display":true,"content":"wrapped","details":{"from":"Main","id":"m1","message":"Use bracket-2"}})" "\n"
        R"({"type":"custom_message","customType":"nudge","display":false,"content":"hidden"})" "\n"
        R"({"type":"message","message":{"role":"user","attribution":"user","steering":true,"content":"Also check the holes"}})" "\n";

    const fs::path dir = fs::temp_directory_path() / "chudware_test_omp_transcript";
    fs::remove_all(dir);
    const fs::path session = dir / "s1.jsonl";
    const fs::path reviewer = dir / "s1" / "Reviewer.jsonl";
    write(session, "");
    write(reviewer, lines + R"({"type":"message","mess)");

    Chunk c = readFrom(reviewer, 0);
    using K = Item::Kind;
    const K kinds[] = {K::AgentText, K::Thinking, K::Text, K::ToolCall, K::ToolResult, K::Message,
                       K::UserText};
    check(c.readable && c.items.size() == 7, "every chat entry is read, bookkeeping is not");
    if (c.items.size() == 7) {
        for (int i = 0; i < 7; ++i) check(c.items[(size_t)i].kind == kinds[i], "entry kind");
        check(c.items[0].ts == 2.0, "times are seconds");
        check(c.items[2].model == "sonnet", "an answer names its model");
        check(c.items[3].tool == "describe_part" && c.items[3].callId == "c1" &&
                  c.items[3].intent == "Reading the part" &&
                  c.items[3].args.find("bracket") != std::string::npos, "tool call");
        check(c.items[4].callId == "c1" && c.items[4].error &&
                  c.items[4].text == "no such part", "tool result");
        check(c.items[5].from == "Main" && c.items[5].text == "Use bracket-2",
              "another agent's message keeps its sender");
        check(c.items[6].text == "Also check the holes", "a plain-string message is read");
    }
    for (const Item& item : c.items)
        check(item.text.find("SECRET") == std::string::npos, "the system prompt never shows");

    // The half-written line is read once it is complete, and nothing is read twice.
    check(c.next == lines.size(), "reading stops before a line still being written");
    write(reviewer, R"(age":{"role":"assistant","content":[{"type":"text","text":"Done"}]}})" "\n", true);
    Chunk more = readFrom(reviewer, c.next);
    check(more.items.size() == 1 && more.items[0].text == "Done" && !more.restarted,
          "the next read continues where the last one stopped");
    write(reviewer, "{}\n");
    check(readFrom(reviewer, more.next).restarted, "a shorter file starts over");
    check(!readFrom(dir / "missing.jsonl", 0).readable, "a missing file says so");

    // Paths: beside the session, nested under the parent, never outside.
    write(dir / "s1" / "Reviewer" / "Reviewer.Math.jsonl", "");
    write(dir / "outside.jsonl", "");
    check(journalPath(session, "Reviewer") == reviewer, "a sub-agent's journal");
    check(journalPath(session, "Reviewer.Math") ==
              dir / "s1" / "Reviewer" / "Reviewer.Math.jsonl", "a nested sub-agent's journal");
    check(journalPath(session, "../outside").empty() && journalPath(session, "..").empty() &&
              journalPath(session, "a/b").empty() && journalPath(session, "a\\b").empty() &&
              journalPath(session, "C:x").empty() && journalPath(session, "").empty(),
          "a name cannot leave the session's folder");
    check(journalPath(session, "Nobody").empty(), "no journal, no path");
    check(journalPath({}, "Reviewer").empty(), "no session, no path");

    fs::remove_all(dir);
    if (!s_failures) std::cout << "omp_transcript: ok\n";
    return s_failures ? 1 : 0;
}
