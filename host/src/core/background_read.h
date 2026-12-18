// A value the frame loop needs from the disk, read off the GUI thread.
//
// Code that draws every frame must not open or stat files, even once a second. A read that
// normally takes a fraction of a millisecond blocks for as long as the disk, a file-system
// filter (antivirus) or another process makes it: on a busy machine a 1.4 KB settings read
// was measured at 220 ms and a file-attributes query at 1.1 s, each one a frozen window.
// BackgroundRead runs the reader on its own thread and hands the frame loop the last result.
//
//     static core::BackgroundRead<Status> status(readStatus, std::chrono::seconds(1),
//                                                ui::anim::wakeLoop);
//     if (const auto s = status.get()) draw(*s);
//
// get() never waits for the reader. The reader runs again every `period` while get() is still
// being called (a panel that stops drawing stops the polling after two periods) and at once
// after refresh(). `changed` is called on the reader thread when a result differs from the
// previous one, so the new value is drawn without waiting for the idle timeout. The pointer
// get() returns stays the same object until the value changes.
//
// The browser build keeps its files in memory and its file system on the main thread, so
// there the reader runs inside get(), once a period.
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <utility>
#ifndef __EMSCRIPTEN__
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#endif

namespace core {

#ifdef __EMSCRIPTEN__
template <class T>
class BackgroundRead {
public:
    using Clock = std::chrono::steady_clock;

    BackgroundRead(std::function<T()> read, Clock::duration period, std::function<void()> = {})
        : read_(std::move(read)), period_(period) {}

    std::shared_ptr<const T> get() {
        const auto now = Clock::now();
        if (value_ && !refresh_ && now - readAt_ < period_) return value_;
        refresh_ = false;
        readAt_ = now;
        try {
            auto next = std::make_shared<const T>(read_());
            if (!value_ || !(*value_ == *next)) value_ = std::move(next);
        } catch (...) {
        }
        return value_;
    }

    void refresh() { refresh_ = true; }

private:
    const std::function<T()> read_;
    const Clock::duration period_;
    std::shared_ptr<const T> value_;
    Clock::time_point readAt_{};
    bool refresh_ = false;
};
#else
template <class T>
class BackgroundRead {
public:
    using Clock = std::chrono::steady_clock;

    BackgroundRead(std::function<T()> read, Clock::duration period,
                   std::function<void()> changed = {})
        : read_(std::move(read)), period_(period), changed_(std::move(changed)) {}

    ~BackgroundRead() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    BackgroundRead(const BackgroundRead&) = delete;
    BackgroundRead& operator=(const BackgroundRead&) = delete;

    // The last result, or null until the first read has finished.
    std::shared_ptr<const T> get() {
        std::lock_guard<std::mutex> lock(mutex_);
        lastGet_ = Clock::now();
        if (!thread_.joinable()) {
            // A refused thread launch is tried again at the next call.
            try {
                thread_ = std::thread([this] { run(); });
            } catch (const std::system_error&) {
            }
        } else if (parked_) {
            wake_.notify_one();
        }
        return value_;
    }

    // Read again now, not at the next period: this process has just changed the file.
    void refresh() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            refresh_ = true;
        }
        wake_.notify_one();
    }

private:
    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stop_) {
            refresh_ = false;
            lock.unlock();
            std::shared_ptr<const T> next;
            try {
                next = std::make_shared<const T>(read_());
            } catch (...) {
                // Keep the last good value; the next period reads again.
            }
            lock.lock();
            if (next && (!value_ || !(*value_ == *next))) {
                value_ = std::move(next);
                if (changed_) {
                    lock.unlock();
                    changed_();
                    lock.lock();
                }
            }
            wake_.wait_until(lock, Clock::now() + period_, [this] { return stop_ || refresh_; });
            // Nobody has asked for two periods: stop touching the disk until someone does.
            while (!stop_ && !refresh_ && Clock::now() - lastGet_ > period_ * 2) {
                parked_ = true;
                wake_.wait(lock);
                parked_ = false;
            }
        }
    }

    const std::function<T()> read_;
    const Clock::duration period_;
    const std::function<void()> changed_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::shared_ptr<const T> value_;
    Clock::time_point lastGet_{};
    bool refresh_ = false, parked_ = false, stop_ = false;
    std::thread thread_;  // declared last: it starts only once every other member exists
};
#endif

}  // namespace core
