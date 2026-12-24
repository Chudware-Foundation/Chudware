#pragma once

#include "util/hardware_fault.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <mutex>
#include <utility>
#include <vector>

#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility push(hidden)
#endif
namespace chudware::doc::session_detail {

struct BackgroundTaskRegistry {
    std::mutex mutex;
    std::vector<std::shared_future<void>> futures;
};

BackgroundTaskRegistry& background_task_registry();
void drain_tracked_background_tasks();

template <typename Fn>
std::shared_future<void> tracked_background_task(Fn&& fn) {
    auto& registry = background_task_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    for (auto it = registry.futures.begin(); it != registry.futures.end();) {
        if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            it = registry.futures.erase(it);
        else ++it;
    }
    // Reserve before launch: an allocation failure must not discard the only
    // join handle while the caller holds a scheduler or document mutex.
    if (registry.futures.size() == registry.futures.capacity())
        registry.futures.reserve(std::max<std::size_t>(1, registry.futures.capacity() * 2));
    auto future = std::async(std::launch::async,
        [task = std::forward<Fn>(fn)]() mutable {
            // Release captured sessions before making the future ready.
            auto work = std::move(task);
            util::guarded([&] { work(); });
        }).share();
    registry.futures.push_back(future);
    return future;
}

}  // namespace chudware::doc::session_detail
#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility pop
#endif
