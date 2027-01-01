// Cheap size estimates and undo-stack trimming shared by the document sessions.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::doc {

// Approximate resident bytes of a JSON value.
inline std::size_t json_bytes(const nlohmann::json& value) {
    constexpr std::size_t kMapNode = 32;
    std::size_t total = sizeof(nlohmann::json);
    if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        total += sizeof(text) + text.size();
    } else if (value.is_array()) {
        for (const auto& item : value) total += json_bytes(item);
    } else if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it)
            total += kMapNode + sizeof(std::string) + it.key().size() + json_bytes(it.value());
    }
    return total;
}

// Undo snapshots are whole documents, so a count alone does not bound memory.
constexpr std::size_t kUndoStackBytes = 256u * 1024u * 1024u;  // per stack
constexpr std::size_t kUndoMinSteps = 10;  // kept however large the document is

// Display meshes of bodies a document no longer shows (PastMeshes): half for whole meshes, half
// for the triangles of older ones.
constexpr std::size_t kPastMeshBytes = 64u * 1024u * 1024u;

// A local edit often changes just a few bytes of a large document. Share
// unchanged ends of the serialized snapshot with one immutable full copy.
// Never chain edits. Any snapshot can be dropped or spilled independently.
class JsonSnapshot {
public:
    JsonSnapshot() = default;
    JsonSnapshot(std::string text, const JsonSnapshot* previous) {
        constexpr std::size_t block = 4096;
        if (text.size() >= block && previous && previous->base_) {
            const auto& base = *previous->base_;
            const auto n = std::min(base.size(), text.size());
            const auto larger = std::max(base.size(), text.size());
            std::size_t head = 0, tail = 0;
            while (n - head >= block &&
                   !std::memcmp(base.data() + head, text.data() + head, block))
                head += block;
            while (head < n && base[head] == text[head]) ++head;
            while (n - head - tail >= block &&
                   !std::memcmp(base.data() + base.size() - tail - block,
                                text.data() + text.size() - tail - block, block))
                tail += block;
            while (tail < n - head &&
                   base[base.size() - tail - 1] == text[text.size() - tail - 1]) ++tail;
            // Avoid pinning a much larger old document after a deletion.
            if (head + tail >= larger - larger / 2) {
                base_ = previous->base_;
                head_ = head;
                tail_ = tail;
                middle_.assign(text, head, text.size() - head - tail);
                return;
            }
        }
        head_ = text.size();
        base_ = std::make_shared<const std::string>(std::move(text));
    }

    std::size_t size() const { return head_ + middle_.size() + tail_; }
    // Adjacent entries share a base. Charge it once, to the newest entry
    // that would still keep it alive after trimming the front of a stack.
    std::size_t resident_bytes(const JsonSnapshot* newer) const {
        if (!base_) return 0;
        return middle_.capacity() + (newer && newer->base_ == base_ ? 0 : base_->capacity());
    }
    std::string text() const {
        if (!base_) return {};
        if (head_ == base_->size() && middle_.empty()) return *base_;
        std::string out;
        out.reserve(size());
        out.append(*base_, 0, head_);
        out.append(middle_);
        out.append(*base_, base_->size() - tail_, tail_);
        return out;
    }
    void write(std::ostream& out) const {
        if (!base_) return;
        out.write(base_->data(), static_cast<std::streamsize>(head_));
        out.write(middle_.data(), static_cast<std::streamsize>(middle_.size()));
        out.write(base_->data() + base_->size() - tail_, static_cast<std::streamsize>(tail_));
    }

private:
    std::shared_ptr<const std::string> base_;
    std::string middle_;
    std::size_t head_ = 0, tail_ = 0;
};

// Count the oldest snapshots to spill or drop. Scanning backwards counts
// a shared base even when its original entry is no longer on the stack.
template <typename Entry, typename SnapshotOf>
std::size_t snapshot_overflow(const std::vector<Entry>& stack, std::size_t budget,
                              SnapshotOf snapshot_of) {
    const JsonSnapshot* newer = nullptr;
    for (std::size_t i = stack.size(); i-- > 0;) {
        const auto* snapshot = &snapshot_of(stack[i]);
        const auto bytes = snapshot->resident_bytes(newer);
        if (bytes > budget) return i + 1;
        budget -= bytes;
        newer = snapshot;
    }
    return 0;
}

// Drop the oldest entries (front) past `max_count`, or past `max_bytes` while more than
// `min_count` remain. `bytes_of(entry)` gives one entry's size.
template <typename Entry, typename BytesOf>
void trim_undo_stack(std::vector<Entry>& stack, std::size_t max_count, std::size_t max_bytes,
                     std::size_t min_count, BytesOf bytes_of) {
    std::size_t total = 0;
    for (const Entry& entry : stack) total += bytes_of(entry);
    std::size_t drop = 0;
    while (stack.size() - drop > max_count ||
           (stack.size() - drop > min_count && total > max_bytes))
        total -= bytes_of(stack[drop++]);
    stack.erase(stack.begin(), stack.begin() + static_cast<std::ptrdiff_t>(drop));
}

}  // namespace chudware::doc
