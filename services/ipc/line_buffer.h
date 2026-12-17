// Newline-delimited IPC. Keep small buffers warm, but a large import or
// solver response must not set the idle memory cost of a connection.
#pragma once

#include <cstddef>
#include <string>

namespace chudware_ipc {

inline constexpr std::size_t kRetainedLineBytes = 64 * 1024;

inline void clearLineBuffer(std::string& buffer) {
    if (buffer.capacity() > kRetainedLineBytes)
        std::string{}.swap(buffer);
    else
        buffer.clear();
}

// newline is the index of the first '\n'. For a large frame transfer the
// allocation to its consumer and only copy the rest of the last read.
inline void takeLine(std::string& buffer, std::size_t newline, std::string& line) {
    if (buffer.capacity() > kRetainedLineBytes) {
        std::string rest = buffer.substr(newline + 1);
        buffer.resize(newline);
        line.swap(buffer);
        buffer.swap(rest);
    } else {
        line.assign(buffer.data(), newline);
        buffer.erase(0, newline + 1);
    }
}

}  // namespace chudware_ipc
