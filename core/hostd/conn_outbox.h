// conn_outbox.h: one client connection's outbound lines, in send order.
//
// Replies and pushed events share a connection, and a client that reads slowly (a GUI
// that drains events once per frame) or not at all must cost only itself. Event senders
// run on other clients' dispatch threads, often before that client's own reply is
// written, so they queue here and return; one writer thread per connection performs the
// transport writes. A reply queues behind the events already accepted and waits for its
// own write, so the order a client observes is unchanged and lines never interleave.
#pragma once

#include <condition_variable>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "../../services/ipc/ipc_transport.h"

namespace hostd {

class ConnOutbox {
public:
    enum class Queued { ok, closed, overflow };

    // `conn` must outlive this object. `onWriteFailed` runs once on the writer thread,
    // after a transport write fails; `eventLost` tells whether a pushed event was lost.
    ConnOutbox(chudware_ipc::IpcConn& conn, std::size_t maxEventBytes,
               std::function<void(bool eventLost)> onWriteFailed)
        : conn_(conn), maxEventBytes_(maxEventBytes), onWriteFailed_(std::move(onWriteFailed)) {}
    ~ConnOutbox() { stop(); }
    ConnOutbox(const ConnOutbox&) = delete;
    ConnOutbox& operator=(const ConnOutbox&) = delete;

    void start() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!writer_.joinable() && !closed_) writer_ = std::thread([this] { writeLoop(); });
    }

    // Queue a pushed event without waiting on the peer. `overflow` means the unwritten
    // events would exceed the bound: nothing was queued and the caller must disconnect
    // the client, which then reconnects and re-syncs.
    Queued event(std::string line) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (closed_) return Queued::closed;
        if (eventBytes_ + line.size() > maxEventBytes_) return Queued::overflow;
        eventBytes_ += line.size();
        lines_.push_back({std::move(line), true});
        ++queued_;
        wake_.notify_one();
        return Queued::ok;
    }

    // Queue a reply behind every line already accepted and wait until it is written.
    // False if the connection failed or closed first.
    bool reply(std::string line) {
        std::unique_lock<std::mutex> lock(mtx_);
        if (closed_) return false;
        lines_.push_back({std::move(line), false});
        const std::uint64_t mine = ++queued_;
        wake_.notify_one();
        written_cv_.wait(lock, [&] { return written_ >= mine || closed_; });
        return written_ >= mine;
    }

    // Wait up to `timeout` for the lines queued so far. False if some remain unwritten.
    bool flush(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mtx_);
        const std::uint64_t upTo = queued_;
        written_cv_.wait_for(lock, timeout, [&] { return written_ >= upTo || closed_; });
        return written_ >= upTo;
    }

    // Discard unwritten lines and join the writer. Shutting the connection down ends a
    // write blocked on a peer that is not reading.
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            closed_ = true;
            wake_.notify_all();
            written_cv_.notify_all();
        }
        if (!writer_.joinable()) return;
        conn_.shutdown();
        writer_.join();
    }

private:
    struct Line {
        std::string text;
        bool event;
    };

    void writeLoop() {
        std::unique_lock<std::mutex> lock(mtx_);
        for (;;) {
            wake_.wait(lock, [&] { return closed_ || !lines_.empty(); });
            if (closed_) return;
            Line line = std::move(lines_.front());
            lines_.pop_front();
            lock.unlock();
            const bool ok = conn_.writeLine(line.text);
            lock.lock();
            if (line.event) eventBytes_ -= line.text.size();
            if (ok) {
                ++written_;
                written_cv_.notify_all();
                continue;
            }
            // A failed or partial write leaves the stream unusable: nothing more may follow.
            bool eventLost = line.event;
            for (const Line& rest : lines_) eventLost = eventLost || rest.event;
            const bool stopping = closed_;
            closed_ = true;
            lines_.clear();
            eventBytes_ = 0;
            written_cv_.notify_all();
            lock.unlock();
            if (!stopping && onWriteFailed_) onWriteFailed_(eventLost);
            return;
        }
    }

    chudware_ipc::IpcConn& conn_;
    const std::size_t maxEventBytes_;
    const std::function<void(bool)> onWriteFailed_;
    std::mutex mtx_;
    std::condition_variable wake_;        // writer: a line arrived, or closing
    std::condition_variable written_cv_;  // waiters: progress, or closed
    std::deque<Line> lines_;
    std::size_t eventBytes_ = 0;  // unwritten event bytes, including the one being written
    std::uint64_t queued_ = 0;
    std::uint64_t written_ = 0;
    bool closed_ = false;
    std::thread writer_;
};

}  // namespace hostd
