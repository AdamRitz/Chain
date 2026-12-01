#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace chain::compute {

enum class Priority : std::size_t { Block, Transaction, Election };

class PriorityToken {
    friend class Pool;
    std::atomic<Priority> priority_;
public:
    explicit PriorityToken(Priority priority) : priority_(priority) {}
    [[nodiscard]] Priority Get() const { return priority_.load(std::memory_order_relaxed); }
};

// Callers keep chain state outside this pool. Jobs only perform bounded pieces
// of calculation; continuations must not wait for work queued to this pool.
class Pool {
public:
    using Verify = std::function<bool(std::size_t)>;
    using Complete = std::function<void(bool, std::exception_ptr)>;
    struct Metrics {
        std::array<std::uint64_t, 3> completed{}, waitNs{}, runNs{};
    };

private:
    struct Task {
        std::function<void()> run;
        std::shared_ptr<PriorityToken> token;
        std::chrono::steady_clock::time_point queued = std::chrono::steady_clock::now();
    };
    std::mutex lifecycle_;
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::condition_variable idle_;
    std::array<std::deque<Task>, 3> queues_;
    std::vector<std::thread> workers_;
    std::size_t threadCount_ = 0;
    std::size_t active_ = 0;
    std::size_t blockStreak_ = 0;
    std::size_t nextOrdinary_ = 1;
    bool used_ = false;
    bool stopping_ = false;
    bool electionPaused_ = false;
    Metrics metrics_;
    inline static thread_local Pool* current_ = nullptr;

    bool EmptyLocked() const {
        return queues_[0].empty() && queues_[1].empty() && queues_[2].empty();
    }

    bool AvailableLocked(std::size_t kind) const {
        return !queues_[kind].empty() && (kind != 2 || !electionPaused_ || stopping_);
    }

    std::size_t SelectLocked() {
        // Blocks run first. After eight block tasks, allow one other task so
        // transaction admission and an election can still finish under load.
        if (AvailableLocked(0) &&
            (blockStreak_ < 8 || (!AvailableLocked(1) && !AvailableLocked(2)))) {
            ++blockStreak_;
            return 0;
        }
        blockStreak_ = 0;
        const auto selected = AvailableLocked(nextOrdinary_) ? nextOrdinary_ : 3 - nextOrdinary_;
        nextOrdinary_ = 3 - selected;
        return selected;
    }

    void Worker() {
        current_ = this;
        std::unique_lock lock(mutex_);
        for (;;) {
            ready_.wait(lock, [&] { return stopping_ || AvailableLocked(0) || AvailableLocked(1) || AvailableLocked(2); });
            if (EmptyLocked() && stopping_) break;
            const auto selected = SelectLocked();
            auto& queue = queues_[selected];
            auto task = std::move(queue.front());
            queue.pop_front();
            ++active_;
            const auto began = std::chrono::steady_clock::now();
            metrics_.waitNs[selected] += std::chrono::duration_cast<std::chrono::nanoseconds>(began-task.queued).count();
            lock.unlock();
            // Enqueued wrappers capture all exceptions in their futures.
            task.run();
            // Captures may release large buffers or post a continuation from
            // a destructor. Release them before taking the queue lock again.
            // Keep active_ set until this cleanup finishes for WaitIdle().
            task = {};
            const auto elapsed = std::chrono::steady_clock::now()-began;
            lock.lock();
            ++metrics_.completed[selected];
            metrics_.runNs[selected] += std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
            --active_;
            if (!active_ && EmptyLocked()) idle_.notify_all();
        }
        current_ = nullptr;
    }

    void Start(std::size_t count) {
        if (!count) throw std::invalid_argument("Compute pool needs at least one worker");
        { std::lock_guard lock(mutex_); threadCount_ = count; }
        try {
            workers_.reserve(count);
            for (std::size_t i = 0; i < count; ++i) workers_.emplace_back([this] { Worker(); });
        } catch (...) {
            { std::lock_guard lock(mutex_); stopping_ = true; }
            ready_.notify_all();
            for (auto& worker : workers_) if (worker.joinable()) worker.join();
            throw;
        }
    }

    void Enqueue(Priority priority, std::vector<std::function<void()>> tasks,
                 const std::shared_ptr<PriorityToken>& token = {}) {
        std::unique_lock lock(mutex_);
        if (stopping_) throw std::runtime_error("Compute pool is stopped");
        if (token && token->Get() < priority) priority = token->Get();
        auto& queue = queues_[static_cast<std::size_t>(priority)];
        // Roll back an allocation failure before workers can see a partial
        // group, otherwise its completion callback could wait forever.
        std::size_t inserted = 0;
        try {
            for (auto& task : tasks) { queue.push_back({std::move(task), token}); ++inserted; }
        } catch (...) {
            while (inserted) { queue.pop_back(); --inserted; }
            throw;
        }
        used_ = true;
        lock.unlock();
        ready_.notify_all();
    }

public:
    explicit Pool(std::size_t count = 2) { Start(count); }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
    ~Pool() { Join(); }

    // Configure at node startup, before any producer can submit a task.
    void Configure(std::size_t count) {
        if (!count) throw std::invalid_argument("Compute pool needs at least one worker");
        if (IsWorker()) throw std::logic_error("Cannot configure pool from its worker");
        std::lock_guard lifecycle(lifecycle_);
        {
            std::lock_guard lock(mutex_);
            if (stopping_) throw std::logic_error("Cannot configure a stopped compute pool");
            if (workers_.size() == count) return;
            if (used_) throw std::logic_error("Configure compute pool before submitting work");
            stopping_ = true;
        }
        ready_.notify_all();
        for (auto& worker : workers_) worker.join();
        workers_.clear();
        { std::lock_guard lock(mutex_); stopping_ = false; }
        Start(count);
    }

    [[nodiscard]] bool IsWorker() const { return current_ == this; }
    // Leave paused work in the queue, so shared workers remain available for
    // transaction and block verification. A running group finishes normally.
    void SetElectionPaused(bool value) {
        { std::lock_guard lock(mutex_); electionPaused_ = value; }
        ready_.notify_all();
    }
    [[nodiscard]] bool ElectionPaused() const { std::lock_guard lock(mutex_); return electionPaused_; }
    [[nodiscard]] std::size_t ThreadCount() const { std::lock_guard lock(mutex_); return threadCount_; }
    [[nodiscard]] std::size_t Pending(Priority priority) const {
        std::lock_guard lock(mutex_); return queues_[static_cast<std::size_t>(priority)].size();
    }
    [[nodiscard]] std::size_t Active() const { std::lock_guard lock(mutex_); return active_; }
    [[nodiscard]] bool Busy() const { std::lock_guard lock(mutex_); return active_ || !EmptyLocked(); }
    [[nodiscard]] Metrics ReadMetrics() const { std::lock_guard lock(mutex_); return metrics_; }

    // A block referring to an already queued ticket promotes the existing
    // groups. Running calculations continue; no proof is submitted twice.
    void Promote(const std::shared_ptr<PriorityToken>& token, Priority priority) {
        if (!token) return;
        auto previous = token->Get();
        while (priority < previous && !token->priority_.compare_exchange_weak(previous, priority)) {}
        std::lock_guard lock(mutex_);
        const auto destination = static_cast<std::size_t>(token->Get());
        for (std::size_t source = destination + 1; source < queues_.size(); ++source) {
            auto& queue = queues_[source];
            for (auto task = queue.begin(); task != queue.end();) {
                if (task->token != token) { ++task; continue; }
                // Copy before erasing to keep the original task if allocation
                // fails. Completion callbacks always run outside mutex_.
                try { queues_[destination].push_back(*task); }
                catch (...) {
                    // Scheduling failure must not strand a cached ticket's
                    // waiters. Unmoved jobs still execute in their old queue;
                    // any later submission observes the promoted token.
                    ready_.notify_all();
                    return;
                }
                task = queue.erase(task);
            }
        }
        ready_.notify_all();
    }

    std::future<void> Post(Priority priority, std::function<void()> task,
                           std::shared_ptr<PriorityToken> token = {}) {
        if (!task) throw std::invalid_argument("Empty compute task");
        auto result = std::make_shared<std::promise<void>>();
        auto future = result->get_future();
        std::vector<std::function<void()>> tasks;
        tasks.emplace_back([task = std::move(task), result] {
            try { task(); result->set_value(); }
            catch (...) { result->set_exception(std::current_exception()); }
        });
        Enqueue(priority, std::move(tasks), token);
        return future;
    }

    // The callback runs on the worker finishing the last group. Both a false
    // verification result and an exception are delivered; callback exceptions
    // are retained in the returned future. Captures must own their input data.
    std::future<void> Submit(std::size_t count, Verify verify, Complete complete,
                             Priority priority = Priority::Transaction,
                             std::shared_ptr<PriorityToken> token = {}) {
        if (!complete || (count && !verify)) throw std::invalid_argument("Empty compute group callback");
        struct Batch {
            std::mutex mutex;
            std::size_t remaining;
            bool valid = true;
            std::exception_ptr error;
            Verify verify;
            Complete complete;
            std::promise<void> completion;
            Batch(std::size_t n, Verify v, Complete c) : remaining(n), verify(std::move(v)), complete(std::move(c)) {}
            void Finish(bool result, std::exception_ptr failure = {}) {
                bool finalValid;
                std::exception_ptr finalError;
                {
                    std::lock_guard lock(mutex);
                    valid = valid && result;
                    if (failure && !error) error = failure;
                    if (remaining && --remaining) return;
                    finalValid = valid; finalError = error;
                }
                try { complete(finalValid, finalError); completion.set_value(); }
                catch (...) { completion.set_exception(std::current_exception()); }
            }
        };
        auto batch = std::make_shared<Batch>(count, std::move(verify), std::move(complete));
        auto future = batch->completion.get_future();
        if (!count) { batch->Finish(true); return future; }
        std::vector<std::function<void()>> tasks;
        tasks.reserve(count);
        for (std::size_t i = 0; i < count; ++i) tasks.emplace_back([batch, i] {
            bool valid = false;
            std::exception_ptr error;
            try { valid = batch->verify(i); } catch (...) { error = std::current_exception(); }
            batch->Finish(valid, error);
        });
        Enqueue(priority, std::move(tasks), token);
        return future;
    }

    [[nodiscard]] bool Run(std::size_t count, const Verify& verify,
                           Priority priority = Priority::Transaction,
                           std::shared_ptr<PriorityToken> token = {}) {
        if (!count) return true;
        if (!verify) throw std::invalid_argument("Empty compute group callback");
        // A worker must never wait for work posted to its own bounded pool.
        if (IsWorker()) {
            for (std::size_t i = 0; i < count; ++i) if (!verify(i)) return false;
            return true;
        }
        std::promise<bool> result;
        auto future = result.get_future();
        auto completed = Submit(count, verify, [&](bool valid, std::exception_ptr error) {
            if (error) result.set_exception(error); else result.set_value(valid);
        }, priority, std::move(token));
        // Keep the stack promise alive until the completion callback returns.
        completed.get();
        return future.get();
    }

    void WaitIdle() {
        if (IsWorker()) throw std::logic_error("Worker cannot wait for its own compute pool");
        std::unique_lock lock(mutex_);
        idle_.wait(lock, [&] { return !active_ && EmptyLocked(); });
    }

    // Stop callers first. All accepted work and its callbacks finish before
    // joining workers; submissions after shutdown begins are rejected.
    void Join() {
        if (IsWorker()) throw std::logic_error("Worker cannot join its own compute pool");
        std::lock_guard lifecycle(lifecycle_);
        { std::lock_guard lock(mutex_); stopping_ = true; }
        ready_.notify_all();
        for (auto& worker : workers_) if (worker.joinable()) worker.join();
    }
};

inline Pool& GetPool() { static Pool pool; return pool; }

} // namespace chain::compute
