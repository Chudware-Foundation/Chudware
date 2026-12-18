// The newest contents of one file, written off the GUI thread.
//
// Code on the frame loop must not write files. A write that normally takes a fraction of a
// millisecond blocks for as long as the disk, a file-system filter (antivirus) or another
// process makes it: Dear ImGui saved the window layout from inside NewFrame, and on a busy
// machine one such save was measured at 450 ms, blocked opening the file, with the window
// frozen for all of it.
//
//     core::LatestFileWrite layout(path);
//     layout.save(text);  // returns at once; text that is still waiting is replaced
//     layout.flush();     // at exit: returns once the last text is in the file
//
// Saving the text that was saved last writes nothing: ImGui asks for a save every five seconds
// while the pointer moves, with a layout that has not changed.
#pragma once

#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace core {

class LatestFileWrite {
public:
    explicit LatestFileWrite(std::filesystem::path path) : path_(std::move(path)) {}

    ~LatestFileWrite() {
        flush();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    LatestFileWrite(const LatestFileWrite&) = delete;
    LatestFileWrite& operator=(const LatestFileWrite&) = delete;

    // Never waits for the disk. Only the newest text is kept: one that has not reached the
    // file yet is dropped in favour of this one.
    void save(std::string text) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (last_ && *last_ == text) return;
            last_ = text;
            pending_ = std::move(text);
            if (!thread_.joinable()) {
                // A refused thread launch leaves the text for the next save() or for flush().
                try {
                    thread_ = std::thread([this] { run(); });
                } catch (const std::system_error&) {
                }
            }
        }
        wake_.notify_all();
    }

    // Returns once every text handed to save() has been written or replaced.
    void flush() {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!thread_.joinable()) {
            if (pending_) write(*std::exchange(pending_, std::nullopt));
            return;
        }
        idle_.wait(lock, [this] { return !pending_ && !writing_; });
    }

private:
    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            wake_.wait(lock, [this] { return stop_ || pending_; });
            if (!pending_) return;
            const std::string text = *std::exchange(pending_, std::nullopt);
            writing_ = true;
            lock.unlock();
            write(text);
            lock.lock();
            writing_ = false;
            idle_.notify_all();
        }
    }

    void write(const std::string& text) const {
        std::ofstream out(path_, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }

    const std::filesystem::path path_;
    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::optional<std::string> pending_;
    std::optional<std::string> last_;  // the text of the last save(), written or still pending
    bool writing_ = false, stop_ = false;
    std::thread thread_;  // declared last: it starts only once every other member exists
};

}  // namespace core
