// Windows only: the pipe a parent captures a child's output through.
//
// A CreatePipe handle cannot be waited on, so a parent that also has to notice the child's
// exit and a deadline can only poll it, and each poll moves at most one pipe-full. This
// read end is overlapped: readable() is signalled when a read completes, so it can be
// passed to WaitForMultipleObjects beside the process handle. The child's end is an
// ordinary synchronous handle.
#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace chudware::util {

class CapturePipe {
public:
    CapturePipe() = default;
    CapturePipe(const CapturePipe&) = delete;
    CapturePipe& operator=(const CapturePipe&) = delete;
    ~CapturePipe() {
        cancel();  // the kernel must not write to buffer_ or ov_ after they are gone
        close_writer();
        if (reader_ != INVALID_HANDLE_VALUE) CloseHandle(reader_);
        if (ov_.hEvent) CloseHandle(ov_.hEvent);
    }

    // False on failure, with the reason in GetLastError().
    bool create() {
        // Only named pipes support overlapped reads. The counter's address tells apart
        // modules of one process that each carry their own copy of it.
        static std::atomic<unsigned long> next{0};
        const std::wstring name = L"\\\\.\\pipe\\chudware-capture-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(reinterpret_cast<std::uintptr_t>(&next)) + L"-" +
            std::to_wstring(next++);
        ov_.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ov_.hEvent) return false;
        reader_ = CreateNamedPipeW(name.c_str(),
            PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, kSize, kSize, 0, nullptr);
        if (reader_ == INVALID_HANDLE_VALUE) return false;
        SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
        writer_ = CreateFileW(name.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0,
                              &inheritable, OPEN_EXISTING, 0, nullptr);
        if (writer_ == INVALID_HANDLE_VALUE) return false;
        buffer_.resize(kSize);
        return true;
    }

    HANDLE writer() const { return writer_; }
    void close_writer() {
        if (writer_ != INVALID_HANDLE_VALUE) CloseHandle(writer_);
        writer_ = INVALID_HANDLE_VALUE;
    }

    HANDLE readable() const { return ov_.hEvent; }
    const char* data() const { return buffer_.data(); }

    // Keeps one read in flight. False once every write handle is closed and the pipe is empty.
    bool begin() {
        if (pending_) return true;
        pending_ = ReadFile(reader_, buffer_.data(), kSize, nullptr, &ov_) ||
                   GetLastError() == ERROR_IO_PENDING;
        return pending_;
    }
    // Byte count now in data(), or 0 if the read is still in flight or has ended.
    DWORD take(bool wait = false) {
        DWORD count = 0;
        if (!pending_) return 0;
        if (GetOverlappedResult(reader_, &ov_, &count, wait)) {
            pending_ = false;
            return count;
        }
        if (GetLastError() != ERROR_IO_INCOMPLETE) pending_ = false;
        return 0;
    }
    // Ends the read in flight; returns what it had already received.
    DWORD cancel() {
        if (!pending_) return 0;
        CancelIoEx(reader_, &ov_);
        return take(true);
    }
    // Bytes waiting in the pipe. Meaningful only with no read in flight.
    DWORD buffered() const {
        DWORD count = 0;
        return PeekNamedPipe(reader_, nullptr, 0, nullptr, &count, nullptr) ? count : 0;
    }

private:
    static constexpr DWORD kSize = 64 * 1024;
    HANDLE reader_ = INVALID_HANDLE_VALUE;
    HANDLE writer_ = INVALID_HANDLE_VALUE;
    OVERLAPPED ov_{};
    std::vector<char> buffer_;
    bool pending_ = false;
};

}  // namespace chudware::util
#endif
