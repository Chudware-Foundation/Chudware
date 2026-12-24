#pragma once
// Reads the chat of one OMP `task` sub-agent from the journal OMP keeps for it, a JSONL file next
// to the session's own journal:
//
//   <session>.jsonl                      the conversation
//   <session>/Reviewer.jsonl             a sub-agent it started
//   <session>/Reviewer/Reviewer.Math.jsonl   a sub-agent that one started
//
// Pure parsing and path rules, no GUI and no app state, so a test can run it. OMP writes the file;
// Chudware only reads it, from the byte where the last read stopped.

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

namespace ui::omp_transcript {

struct Item {
    enum class Kind {
        UserText,     // written by the user (a follow-up sent to this sub-agent)
        AgentText,    // the task, or a later instruction, from the agent that started it
        Message,      // a message from another agent or a finished background job
        Thinking,
        Text,         // the sub-agent's own words
        ToolCall,
        ToolResult,
    };
    Kind kind = Kind::Text;
    std::string text;     // the words; a tool result's output
    std::string from;     // Message: who sent it
    std::string callId;   // ToolCall / ToolResult; Message: its id
    std::string tool;
    std::string args;     // ToolCall: its arguments as JSON text
    std::string intent;   // ToolCall: what the sub-agent said the call is for
    std::string model;    // Thinking / Text / ToolCall: the model that answered
    bool   error = false; // ToolResult
    double ts = 0.0;      // epoch seconds, 0 = not recorded
};

// A name OMP could have given a sub-agent. It becomes a file name, so nothing that could leave the
// session's folder passes.
inline bool validId(std::string_view id) {
    if (id.empty() || id.size() > 200 || id.front() == '.' || id.back() == '.') return false;
    if (id.find("..") != id.npos) return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return c >= 0x80 || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
               (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.' || c == ' ';
    });
}

// The journal of sub-agent `id`, or an empty path when there is none (yet).
inline std::filesystem::path journalPath(const std::filesystem::path& session,
                                         const std::string& id) {
    if (session.empty() || session.extension() != ".jsonl" || !validId(id)) return {};
    std::filesystem::path root = session;
    root.replace_extension();
    const auto file = std::filesystem::u8path(id + ".jsonl");
    std::filesystem::path nested = root;
    for (size_t dot = id.find('.'); dot != id.npos; dot = id.find('.', dot + 1))
        nested /= std::filesystem::u8path(id.substr(0, dot));
    std::error_code ec;
    for (const auto& path : {nested / file, root / file})
        if (std::filesystem::is_regular_file(path, ec)) return path;
    return {};
}

namespace detail {
inline std::string str(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}
inline bool flag(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_boolean() && it->get<bool>();
}
// Message content is a string or a list of typed parts; only the text parts are words.
inline std::string words(const nlohmann::json& content) {
    if (content.is_string()) return content.get<std::string>();
    std::string out;
    if (content.is_array())
        for (const auto& part : content) {
            if (!part.is_object() || str(part, "type") != "text") continue;
            const std::string text = str(part, "text");
            if (text.empty()) continue;
            if (!out.empty()) out += '\n';
            out += text;
        }
    return out;
}
inline bool blank(const std::string& s) { return s.find_first_not_of(" \t\r\n") == s.npos; }
}  // namespace detail

// Append what one journal line says to `out`. Lines that are not part of the chat (the system
// prompt, model changes, OMP's own bookkeeping) add nothing.
inline void parseLine(std::string_view line, std::vector<Item>& out) {
    using detail::str;
    const auto entry = nlohmann::json::parse(line.begin(), line.end(), nullptr, false);
    if (!entry.is_object()) return;
    const std::string type = str(entry, "type");
    Item item;
    if (type == "custom_message") {
        if (!detail::flag(entry, "display")) return;
        const auto content = entry.find("content");
        const auto info = entry.find("details");
        item.kind = Item::Kind::Message;
        if (info != entry.end() && info->is_object()) {
            item.text = str(*info, "message");
            item.from = str(*info, "from");
            item.callId = str(*info, "id");
        }
        if (item.text.empty() && content != entry.end()) item.text = detail::words(*content);
        if (item.from.empty()) item.from = "Background job";
        if (item.callId.empty()) item.callId = str(entry, "id");
        if (!detail::blank(item.text)) out.push_back(std::move(item));
        return;
    }
    if (type != "message") return;
    const auto found = entry.find("message");
    if (found == entry.end() || !found->is_object()) return;
    const nlohmann::json& m = *found;
    const std::string role = str(m, "role");
    if (const auto at = m.find("timestamp"); at != m.end() && at->is_number())
        item.ts = at->get<double>() / 1000.0;
    const auto content = m.find("content");
    if (content == m.end()) return;
    if (role == "user") {
        item.kind = str(m, "attribution") == "agent" ? Item::Kind::AgentText : Item::Kind::UserText;
        item.text = detail::words(*content);
        if (!detail::blank(item.text)) out.push_back(std::move(item));
    } else if (role == "toolResult") {
        item.kind = Item::Kind::ToolResult;
        item.callId = str(m, "toolCallId");
        item.tool = str(m, "toolName");
        item.text = detail::words(*content);
        item.error = detail::flag(m, "isError");
        out.push_back(std::move(item));
    } else if (role == "assistant") {
        item.model = str(m, "model");
        if (content->is_string()) {
            item.text = content->get<std::string>();
            if (!detail::blank(item.text)) out.push_back(std::move(item));
            return;
        }
        if (!content->is_array()) return;
        for (const auto& part : *content) {
            if (!part.is_object()) continue;
            const std::string kind = str(part, "type");
            Item piece = item;
            if (kind == "thinking" || kind == "text") {
                piece.kind = kind == "text" ? Item::Kind::Text : Item::Kind::Thinking;
                piece.text = str(part, kind.c_str());
                if (!detail::blank(piece.text)) out.push_back(std::move(piece));
            } else if (kind == "toolCall") {
                piece.kind = Item::Kind::ToolCall;
                piece.callId = str(part, "id");
                piece.tool = str(part, "name");
                piece.intent = str(part, "intent");
                if (const auto args = part.find("arguments"); args != part.end())
                    piece.args = args->is_string()
                        ? args->get<std::string>()
                        : args->dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
                out.push_back(std::move(piece));
            }
        }
    }
}

struct Chunk {
    std::vector<Item> items;
    uint64_t next = 0;        // pass back as `from` to read on
    bool restarted = false;   // the file is shorter than before: drop what was read earlier
    bool readable = false;
};

// Read the complete lines after byte `from`. A line still being written stays for the next read.
inline Chunk readFrom(const std::filesystem::path& path, uint64_t from) {
    Chunk chunk;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return chunk;
    chunk.restarted = size < from;
    chunk.next = chunk.restarted ? 0 : from;
    std::ifstream in(path, std::ios::binary);
    if (!in) return chunk;
    chunk.readable = true;
    if (size <= chunk.next) return chunk;
    std::string data((size_t)(size - chunk.next), '\0');
    in.seekg((std::streamoff)chunk.next);
    in.read(data.data(), (std::streamsize)data.size());
    data.resize((size_t)std::max<std::streamsize>(in.gcount(), 0));
    size_t begin = 0;
    for (size_t end; (end = data.find('\n', begin)) != data.npos; begin = end + 1)
        parseLine(std::string_view(data).substr(begin, end - begin), chunk.items);
    chunk.next += begin;
    return chunk;
}

}  // namespace ui::omp_transcript
