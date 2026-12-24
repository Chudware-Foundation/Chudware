// thread_pool.cpp — see thread_pool.h.
#include "util/thread_pool.h"

#include "util/hardware_fault.h"
#include "util/resource_governor.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <memory>
#include <system_error>
#include <utility>

namespace chudware::pool {

namespace {

// Depth of pool-worker execution on this thread. >0 means nested submit must
// run inline (the workers are already counted against max_workers_).
thread_local int tls_worker_depth = 0;

// Which pool (if any) this thread belongs to — nested check is per-pool.
thread_local ThreadPool* tls_pool = nullptr;

bool g_forked_child = false;

}  // namespace

bool in_forked_child() { return g_forked_child; }
void mark_forked_child() { g_forked_child = true; }

ThreadPool::ThreadPool(int max_workers) {
    if (max_workers <= 0) max_workers = chudware::governor::solver_threads();
    max_workers_ = std::max(1, max_workers);
}

ThreadPool::~ThreadPool() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stopping_ = true;
    }
    cv_job_.notify_all();
    for (auto& t : workers_) t.join();
}

int ThreadPool::max_workers() const {
    if (g_forked_child) return 1;
    std::lock_guard<std::mutex> lk(mu_);
    return max_workers_;
}

bool ThreadPool::in_worker() const { return tls_pool == this && tls_worker_depth > 0; }

// Inspecting the budget (e.g. to cap an external solver) costs no threads.
// If the OS cannot start another worker, use the ones we have, or run inline.
int ThreadPool::ensure_workers(int tasks) {
    if (max_workers_ <= 1) return 0;
    const auto demand = jobs_.size() + active_ + tasks;
    const auto target = std::min<std::size_t>(max_workers_, demand);
    while (workers_.size() < target) {
        const int id = static_cast<int>(workers_.size());
        try {
            workers_.emplace_back([this, id] { worker_loop(id); });
        } catch (const std::system_error&) {
            break;
        } catch (const std::bad_alloc&) {
            break;
        }
    }
    return std::min(max_workers_, static_cast<int>(workers_.size()));
}

void ThreadPool::set_max_workers(int n) {
    if (g_forked_child || in_worker()) return;
    n = std::max(1, n);
    // Do not reuse a worker id until its previous thread has exited. Keep
    // submissions live during joins and never clear another caller's queue.
    std::lock_guard<std::mutex> resize(resize_mu_);
    std::unique_lock<std::mutex> lk(mu_);
    if (n == max_workers_) return;
    const std::size_t keep = n == 1 ? 0 : n;
    if (workers_.size() > keep) {
        cv_idle_.wait(lk, [this] { return jobs_.empty() && active_ == 0; });
    }
    max_workers_ = n;
    if (workers_.size() <= keep) return;
    cv_job_.notify_all();
    while (workers_.size() > keep) {
        std::thread excess = std::move(workers_.back());
        workers_.pop_back();
        lk.unlock();
        excess.join();
        lk.lock();
    }
}

void ThreadPool::worker_loop(int id) {
    tls_pool = this;
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lk(mu_);
            const auto retired = [&] { return max_workers_ == 1 || id >= max_workers_; };
            cv_job_.wait(lk, [&] { return retired() || stopping_ || !jobs_.empty(); });
            if (retired()) return;
            if (stopping_ && jobs_.empty()) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
            ++active_;
        }
        tls_worker_depth++;
        try {
            job();
        } catch (...) {
            // Swallow: parallel_for captures exceptions separately.
            // A bare submit's future will observe the exception if wrapped.
        }
        tls_worker_depth--;
        {
            std::lock_guard<std::mutex> lk(mu_);
            --active_;
            if (jobs_.empty() && active_ == 0) cv_idle_.notify_all();
        }
    }
}

void ThreadPool::parallel_for(int n, const std::function<void(int)>& body, int limit) {
    if (n <= 0) return;
    const int requested = limit > 0 ? std::min(n, limit) : n;
    // Do not touch an inherited mutex in a forked child.
    std::unique_lock<std::mutex> lk(mu_, std::defer_lock);
    if (requested > 1 && !g_forked_child && !in_worker()) lk.lock();
    const int tasks = lk ? std::min(requested, ensure_workers(requested)) : 0;
    if (!tasks) {
        if (lk) lk.unlock();
        for (int i = 0; i < n; ++i) body(i);
        return;
    }
    std::atomic<unsigned> next{0};
    std::atomic<int> remaining{tasks};
    bool finished = false;
    std::condition_variable done;
    std::exception_ptr exc;

    auto worker_body = [&]() {
        try {
            util::guarded([&] {
                for (;;) {
                    const unsigned i = next.fetch_add(1, std::memory_order_relaxed);
                    if (i >= static_cast<unsigned>(n)) break;
                    body(static_cast<int>(i));
                }
            });
        } catch (...) {
            std::lock_guard<std::mutex> guard(mu_);
            if (!exc) exc = std::current_exception();
        }
        if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard<std::mutex> guard(mu_);
            finished = true;
            done.notify_one();
        }
    };

    // A partial enqueue would leave references to this stack after an
    // allocation failure. Publish the complete batch or roll it back.
    const auto previous = jobs_.size();
    try {
        for (int t = 0; t < tasks; ++t) jobs_.emplace_back(std::ref(worker_body));
    } catch (...) {
        while (jobs_.size() > previous) jobs_.pop_back();
        throw;
    }
    lk.unlock();
    cv_job_.notify_all();
    lk.lock();
    done.wait(lk, [&] { return finished; });
    if (exc) std::rethrow_exception(exc);
}

std::future<void> ThreadPool::submit(std::function<void()> task) {
    // Nested: run inline so we never enqueue work that only this same worker
    // could drain (deadlock) and never exceed max_workers concurrent bodies.
    if (g_forked_child || in_worker() || max_workers() <= 1) {
        std::promise<void> p;
        try {
            task();
            p.set_value();
        } catch (...) {
            p.set_exception(std::current_exception());
        }
        return p.get_future();
    }

    auto shared_task = std::make_shared<std::packaged_task<void()>>(
        [task = std::move(task)] { util::guarded(task); });
    std::future<void> fut = shared_task->get_future();
    {
        std::unique_lock<std::mutex> lk(mu_);
        if (!ensure_workers(1)) {
            lk.unlock();
            (*shared_task)();
            return fut;
        }
        jobs_.emplace_back([shared_task]() { (*shared_task)(); });
    }
    cv_job_.notify_one();
    return fut;
}

void ThreadPool::wait() {
    if (g_forked_child || in_worker()) return;  // would deadlock waiting on ourselves
    std::unique_lock<std::mutex> lk(mu_);
    cv_idle_.wait(lk, [this] { return jobs_.empty() && active_ == 0; });
}

ThreadPool& shared() {
    // Intentionally leaked: process lifetime. Constructed on first use with the
    // current governor CPU allotment.
    static ThreadPool* p = new ThreadPool(0);
    return *p;
}

int reconfigure_shared(uint64_t estimate_bytes, const char* what) {
    const chudware::governor::Plan plan =
        chudware::governor::plan_for(estimate_bytes, what ? what : "pool", 0);
    shared().set_max_workers(plan.workers);
    return plan.workers;
}

}  // namespace chudware::pool
