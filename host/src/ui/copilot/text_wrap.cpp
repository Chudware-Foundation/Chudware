#include "ui/copilot/text_wrap.h"

#include <algorithm>
#include <iterator>
#include <limits>

namespace ui::copilot {

void seedHardBreaks(WrapState& ws, const char* buf, int len) {
    ws.hard.clear();
    for (int i = 0; i < len; ++i)
        if (buf[i] == '\n') ws.hard.push_back(i);
    ws.lastLen = len;
}

void noteEdit(WrapState& ws, const char* buf, int len, int cursor) {
    if (ws.lastLen < 0 || cursor < 0 || cursor > len) {
        seedHardBreaks(ws, buf, len);
        return;
    }
    const int delta = len - ws.lastLen;
    ws.lastLen = len;
    // A same-length change is either the wrapper's own space<->newline swap or a one-for-one
    // replacement; either way no offset moved, and the wrapper never creates a hard break.
    if (delta == 0) return;

    // An insertion of `delta` chars ends at the caret, so it began `delta` back. A deletion
    // leaves the caret at the start of the hole it made.
    const int editStart = delta > 0 ? cursor - delta : cursor;
    std::vector<int> next;
    next.reserve(ws.hard.size() + 1);
    for (int h : ws.hard) {
        if (h < editStart) { next.push_back(h); continue; }
        if (delta < 0 && h < editStart - delta) continue;   // sat inside the deleted region
        next.push_back(h + delta);
    }
    for (int i = editStart; delta > 0 && i < cursor && i < len; ++i)
        if (buf[i] == '\n') next.push_back(i);

    std::sort(next.begin(), next.end());
    next.erase(std::unique(next.begin(), next.end()), next.end());
    ws.hard.swap(next);
}

bool isHardBreak(const std::vector<int>& hard, int off) {
    return std::binary_search(hard.begin(), hard.end(), off);
}

int logicalLineStart(const std::vector<int>& hard, int pos) {
    const auto it = std::lower_bound(hard.begin(), hard.end(), pos);
    return it == hard.begin() ? 0 : *std::prev(it) + 1;
}

bool wrapAtSpaces(char* buf, int len, float wrapW, const std::vector<int>* hard,
                  float (*byteWidth)(const char* byte)) {
    if (len <= 0 || wrapW <= 1.0f) return false;
    bool changed = false;
    // 1) flatten our own newlines back to spaces; leave the user's breaks standing.
    for (int i = 0; i < len; ++i)
        if (buf[i] == '\n' && !(hard && isHardBreak(*hard, i))) { buf[i] = ' '; changed = true; }
    // 2) break at the last space that fits. A hard break ends its visual line, so measuring
    //    restarts after it.
    int lineStart = 0, lastSpace = -1;
    float lineW = 0.0f;
    for (int i = 0; i < len; ++i) {
        if (buf[i] == '\n') { lineStart = i + 1; lastSpace = -1; lineW = 0.0f; continue; }
        const float cw = byteWidth(buf + i);
        if (lineW + cw > wrapW && lastSpace >= lineStart) {
            buf[lastSpace] = '\n';
            changed = true;
            lineStart = lastSpace + 1;
            lineW = 0.0f;
            for (int j = lineStart; j < i; ++j) lineW += byteWidth(buf + j);
            lastSpace = -1;
        }
        lineW += cw;
        if (buf[i] == ' ') lastSpace = i;
    }
    return changed;
}

std::string normalizeComposerSelection(std::string_view wrapped,
                                       const std::vector<int>& hardBreaks,
                                       int selectionStart, int selectionEnd) {
    const std::size_t intMax = static_cast<std::size_t>(std::numeric_limits<int>::max());
    const int limit = static_cast<int>(std::min(wrapped.size(), intMax));
    int a = std::clamp(selectionStart, 0, limit);
    int b = std::clamp(selectionEnd, 0, limit);
    if (a > b) std::swap(a, b);

    std::string selected(wrapped.substr(static_cast<std::size_t>(a),
                                        static_cast<std::size_t>(b - a)));
    for (std::size_t i = 0; i < selected.size(); ++i) {
        const int sourceOffset = a + static_cast<int>(i);
        if (selected[i] == '\n' && !isHardBreak(hardBreaks, sourceOffset))
            selected[i] = ' ';
    }
    return selected;
}

}  // namespace ui::copilot
