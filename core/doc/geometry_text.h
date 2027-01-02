// The geometry text of imports (`embedded_brep`), which can be most of a document: 1.7 KB for each
// triangle of an imported mesh. Replies and events can leave it out, and the document can be hashed
// and compared without copying it. Header only: the engine, chudware-hostd and the app share it.
#pragma once

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::doc {

inline constexpr const char* kGeometryText = "embedded_brep";
// Member of a reply's `tree` that stands for the text left out of its features.
inline constexpr const char* kOmittedGeometry = "omitted_geometry";
// Request parameter that asks for it.
inline constexpr const char* kOmitGeometryText = "omit_geometry_text";

// Methods that take kOmitGeometryText: those that answer with the document for display.
inline bool omits_geometry_text(std::string_view method) {
    for (const std::string_view name :
         {"doc_tree", "doc_activate", "doc_apply_ops", "doc_undo", "doc_redo", "doc_revert", "doc_rebuild",
          "doc_open", "doc_reload", "doc_push_pull", "doc_set_display_quality", "doc_refresh_derived",
          "doc_mesh_ref_add", "doc_mesh_ref_update", "doc_mesh_ref_remove", "import_file",
          "vendor_part_insert", "sketch_drag_commit", "sketch_exit", "config_add", "config_delete",
          "config_activate", "config_set_override", "config_set_suppression"})
        if (method == name) return true;
    return false;
}

// The object that holds a feature's geometry text, `params` or the feature itself; null without one.
inline const nlohmann::json* geometry_text_holder(const nlohmann::json& feature) {
    const auto holds = [](const nlohmann::json& fields) {
        const auto text = fields.find(kGeometryText);
        return text != fields.end() && text->is_string() &&
               !text->get_ref<const std::string&>().empty();
    };
    if (!feature.is_object()) return nullptr;
    const auto params = feature.find("params");
    if (params != feature.end() && params->is_object() && holds(*params)) return &*params;
    return holds(feature) ? &feature : nullptr;
}

// Whether a string stands in JSON as it is, without escapes. Base64 does.
inline bool is_plain_text(std::string_view text) {
    unsigned odd = 0;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        odd |= static_cast<unsigned>((byte < 0x20) | (byte > 0x7e) | (byte == '"') | (byte == '\\'));
    }
    return !odd;
}

// What the members of a native file may hold that hold documents (contracts/stepplus.md §50): the most
// of any entry but a stored geometry cache, and beside it the geometry text of all of them together.
inline constexpr std::size_t kMaxEditableEntryBytes = 64u * 1024u * 1024u;
inline constexpr std::size_t kMaxGeometryTextBytes = 960u * 1024u * 1024u;

// Whether a document of `bytes` fits, of which `geometry` are geometry text.
inline bool document_fits(std::uint64_t bytes, std::uint64_t geometry) {
    return bytes <= kMaxEditableEntryBytes || (bytes - geometry <= kMaxEditableEntryBytes &&
                                               bytes - kMaxEditableEntryBytes <= kMaxGeometryTextBytes);
}

// How many times its compressed size a document may be. Geometry text deflates to about a third.
inline constexpr std::uint64_t document_compression_limit(std::uint64_t bytes) {
    return bytes > kMaxEditableEntryBytes ? 20 : 200;
}

// Calls found(begin, size) for each geometry text in the JSON of a document that stands there without
// escapes.
template <class Found>
void each_geometry_text(std::string_view text, Found found) {
    // A string can contain the key with its quotes, or end in it. The first quote is escaped there,
    // and before one that begins a string JSON has no backslash.
    static constexpr std::string_view kKey = "\"embedded_brep\"";
    for (std::size_t at = 0; (at = text.find(kKey, at)) != std::string_view::npos;) {
        const bool inside = at > 0 && text[at - 1] == '\\';
        at += kKey.size();
        if (inside) continue;
        at = text.find_first_not_of(" \t\r\n:", at);
        if (at == std::string_view::npos) return;
        if (text[at] != '"') continue;
        const std::size_t end = text.find('"', ++at);
        if (end == std::string_view::npos) return;
        if (is_plain_text(text.substr(at, end - at))) found(at, end - at);
        at = end;
    }
}

inline std::size_t geometry_text_bytes_in(std::string_view text) {
    std::size_t bytes = 0;
    each_geometry_text(text, [&bytes](std::size_t, std::size_t size) { bytes += size; });
    return bytes;
}

// json::parse(text), which it frees. The parser would hold the geometry text three times over, so that
// is taken out before. It is put back after, or with `keep_geometry` false left empty.
inline nlohmann::json parse_document(std::string& text, bool keep_geometry = true) {
    std::vector<std::pair<std::size_t, std::size_t>> found;
    std::string rest;  // the document with a number for each text
    std::size_t from = 0;
    each_geometry_text(text, [&](std::size_t at, std::size_t size) {
        rest.append(text, from, at - from);
        if (keep_geometry) rest += std::to_string(found.size());
        found.emplace_back(at, size);
        from = at + size;
    });
    if (found.empty()) return nlohmann::json::parse(text);
    rest.append(text, from, std::string::npos);
    if (!keep_geometry) {
        std::string().swap(text);
        return nlohmann::json::parse(rest);
    }
    // Below, a string of digits under the key has to be one of these numbers. JSON can also spell a digit
    // or a letter of the key as an escape (u0030 to u007a), which the search does not see. No writer of
    // ours does, so such a document is parsed as it is.
    for (std::size_t at = 0; (at = rest.find("\\u00", at)) != std::string::npos; at += 4)
        if (at + 4 < rest.size() && rest[at + 4] >= '3' && rest[at + 4] <= '7')
            return nlohmann::json::parse(text);
    std::vector<std::string> texts;
    texts.reserve(found.size());
    for (const auto& [at, size] : found) texts.emplace_back(text, at, size);
    std::string().swap(text);
    nlohmann::json doc = nlohmann::json::parse(rest);
    // Not by recursion: a damaged file can nest deeper than the stack.
    for (std::vector<nlohmann::json*> open{&doc}; !open.empty();) {
        nlohmann::json& value = *open.back();
        open.pop_back();
        for (auto it = value.begin(); value.is_structured() && it != value.end(); ++it) {
            if (it->is_structured()) open.push_back(&*it);
            if (!value.is_object() || !it->is_string() || it.key() != kGeometryText) continue;
            auto& number = it->get_ref<std::string&>();
            const char* const last = number.data() + number.size();
            std::size_t i = texts.size();
            // All of it: a text with an escape is still in its place and may begin with digits.
            if (std::from_chars(number.data(), last, i).ptr == last && i < texts.size())
                number = std::move(texts[i]);
        }
    }
    return doc;
}

// Bytes of all geometry text in a document; 0 for most.
inline std::size_t geometry_text_bytes(const nlohmann::json& doc) {
    std::size_t bytes = 0;
    if (!doc.is_object()) return bytes;
    const auto features = doc.find("features");
    if (features == doc.end() || !features->is_array()) return bytes;
    for (const auto& feature : *features)
        if (const auto* holder = geometry_text_holder(feature))
            bytes += holder->find(kGeometryText)->get_ref<const std::string&>().size();
    return bytes;
}

// Writes the JSON of a document, its features or one of them as value.dump(indent) does, in pieces to
// write(const char*, size). Geometry text is passed from where it is stored: base64 needs no escapes.
template <class Write>
class DocumentJsonWriter {
public:
    explicit DocumentJsonWriter(Write write, int indent = -1, const char* skip = nullptr)
        : write_(std::move(write)), indent_(indent), skip_(skip) {}

    // `skip` is a member of the document to leave out.
    void document(const nlohmann::json& doc) {
        if (!doc.is_object()) return plain(doc, 0);
        members(doc, 0, [this](const std::string& key, const nlohmann::json& value) {
            if (key == "features" && value.is_array() && !value.empty()) features(value, 1);
            else plain(value, 1);
        }, skip_);
    }

    void features(const nlohmann::json& rows, int level) {
        write_("[", 1);
        bool first = true;
        for (const auto& row : rows) {
            separate(first, level + 1);
            feature(row, level + 1);
        }
        line(level);
        write_("]", 1);
    }

    void feature(const nlohmann::json& row, int level) {
        const auto* holder = geometry_text_holder(row);
        if (!holder) return plain(row, level);
        members(row, level, [&](const std::string& key, const nlohmann::json& value) {
            if (&value != holder) return field(key, value, level + 1);
            members(value, level + 1, [&](const std::string& name, const nlohmann::json& parameter) {
                field(name, parameter, level + 2);
            });
        });
    }

private:
    void put(const std::string& text) { write_(text.data(), text.size()); }

    void line(int level) {
        if (indent_ >= 0) put("\n" + std::string(static_cast<std::size_t>(indent_ * level), ' '));
    }

    void separate(bool& first, int level) {
        if (!first) write_(",", 1);
        first = false;
        line(level);
    }

    void plain(const nlohmann::json& value, int level) {
        const std::string text = value.dump(indent_);
        // A line break in a dump is never part of a string.
        std::size_t from = 0;
        for (std::size_t at; indent_ >= 0 && (at = text.find('\n', from)) != std::string::npos; from = at + 1) {
            write_(text.data() + from, at - from);
            line(level);
        }
        write_(text.data() + from, text.size() - from);
    }

    void field(const std::string& key, const nlohmann::json& value, int level) {
        if (key != kGeometryText || !value.is_string()) return plain(value, level);
        const auto& text = value.get_ref<const std::string&>();
        if (!is_plain_text(text)) return plain(value, level);  // not base64
        write_("\"", 1);
        put(text);
        write_("\"", 1);
    }

    template <class Value>
    void members(const nlohmann::json& object, int level, Value&& value, const char* skip = nullptr) {
        write_("{", 1);
        bool first = true;
        for (auto it = object.begin(); it != object.end(); ++it) {
            if (skip && it.key() == skip) continue;
            separate(first, level + 1);
            put(nlohmann::json(it.key()).dump());
            write_(": ", indent_ >= 0 ? 2 : 1);
            value(it.key(), it.value());
        }
        if (!first) line(level);
        write_("}", 1);
    }

    Write write_;
    int indent_;
    const char* skip_;
};

template <class Write>
void write_document_json(const nlohmann::json& doc, Write write, int indent = -1, const char* skip = nullptr) {
    DocumentJsonWriter<Write>(std::move(write), indent, skip).document(doc);
}

// doc.dump(indent) without the spare memory of a string that grows, when the document is large.
inline std::string document_json(const nlohmann::json& doc, int indent = -1) {
    const std::size_t bytes = geometry_text_bytes(doc);
    if (!bytes) return doc.dump(indent);
    std::string out;
    out.reserve(bytes + bytes / 16 + 65536);
    write_document_json(doc, [&out](const char* text, std::size_t size) { out.append(text, size); }, indent);
    return out;
}

// Identity of a document's design: FNV-1a of every member but its id, name and studies. Saved
// topology runs hold this key, so it must never change.
inline std::string geometry_key(const nlohmann::json& tree) {
    if (!tree.is_object()) return {};
    const auto omitted = tree.find(kOmittedGeometry);
    if (omitted != tree.end() && omitted->is_object()) return omitted->value("key", std::string());
    std::uint64_t h = 14695981039346656037ull;
    const auto hash = [&h](const char* text, std::size_t size) {
        std::uint64_t at = h;
        for (std::size_t i = 0; i < size; ++i) {
            at ^= static_cast<unsigned char>(text[i]);
            at *= 1099511628211ull;
        }
        h = at;
    };
    for (auto it = tree.begin(); it != tree.end(); ++it) {
        if (it.key() == "id" || it.key() == "name" || it.key() == "studies") continue;
        hash(it.key().data(), it.key().size());
        h *= 1099511628211ull;  // a NUL ends the name and the value
        if (it.key() == "features" && it.value().is_array() && !it.value().empty()) {
            DocumentJsonWriter(hash).features(it.value(), 1);
        } else {
            const std::string text = it.value().dump();
            hash(text.data(), text.size());
        }
        h *= 1099511628211ull;
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(h));
    return text;
}

// A copy of a document for someone who shows or compares it, without the geometry text (see
// contracts/worker_rpc.md). One without such text is copied whole.
inline nlohmann::json without_geometry_text(const nlohmann::json& doc) {
    if (!geometry_text_bytes(doc)) return doc;
    nlohmann::json out = nlohmann::json::object();
    nlohmann::json left_out = nlohmann::json::object();
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        if (it.key() != "features") {
            out[it.key()] = it.value();
            continue;
        }
        nlohmann::json& features = out["features"] = nlohmann::json::array();
        for (const auto& feature : it.value()) {
            const auto* holder = geometry_text_holder(feature);
            if (!holder) {
                features.push_back(feature);
                continue;
            }
            const auto copy = [](const nlohmann::json& from, const nlohmann::json* skip) {
                nlohmann::json to = nlohmann::json::object();
                for (auto field = from.begin(); field != from.end(); ++field)
                    if (field.key() != kGeometryText && &field.value() != skip)
                        to[field.key()] = field.value();
                return to;
            };
            nlohmann::json slim = copy(feature, holder);
            if (holder != &feature) slim["params"] = copy(*holder, nullptr);
            features.push_back(std::move(slim));
            left_out[feature.value("id", std::string())] =
                holder->find(kGeometryText)->get_ref<const std::string&>().size();
        }
    }
    out[kOmittedGeometry] = {{"key", geometry_key(doc)}, {"features", std::move(left_out)}};
    return out;
}

}  // namespace chudware::doc
