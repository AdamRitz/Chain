#pragma once

#include "ComputePool.h"
#include "WorkComputeControl.h"
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>

namespace chain::work_election {

enum class ProofPriority { Normal, Block };

inline std::unique_ptr<compute::Pool>& DedicatedProofPool() {
    static std::unique_ptr<compute::Pool> pool;
    return pool;
}
// Configure once during startup, before initializing the election or network.
// Zero keeps the shared executor for the A comparison and existing callers.
inline void ConfigureProofPool(std::size_t count) {
    if (count > 64) throw std::invalid_argument("Too many Work verification threads");
    if (DedicatedProofPool()) throw std::logic_error("Work executor already configured");
    if (count) DedicatedProofPool() = std::make_unique<compute::Pool>(count);
}
inline compute::Pool& GetProofPool() {
    return DedicatedProofPool() ? *DedicatedProofPool() : compute::GetPool();
}
inline bool SeparateProofPool() { return bool(DedicatedProofPool()); }

// Scheduling between groups lets a block promote an existing ticket without
// submitting its mathematics again. Generation remains a separate thread.
class ProofVerifier {
    struct State {
        std::mutex mutex;
        std::condition_variable done;
        std::array<std::size_t, 2> pending{};
        std::size_t outstanding = 0;
        bool stopping = false;
    };
    struct Call {
        std::shared_ptr<State> state;
        std::shared_ptr<work_compute::ProofActivity> activity;
        std::size_t kind;
        std::atomic<bool> started{false};
        std::atomic<bool> finished{false};
        Call(std::shared_ptr<State> s, std::size_t k) : state(std::move(s)), kind(k) {
            activity = std::make_shared<work_compute::ProofActivity>();
        }
        void Start() {
            if (!started.exchange(true)) {
                std::lock_guard lock(state->mutex);
                --state->pending[kind];
            }
        }
        void Finish() {
            if (finished.exchange(true)) return;
            {
                std::lock_guard lock(state->mutex);
                if (!started.load()) --state->pending[kind];
                --state->outstanding;
            }
            activity.reset();
            state->done.notify_all();
        }
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();

    static compute::Priority Priority(ProofPriority priority) {
        return priority == ProofPriority::Block ? compute::Priority::Block : compute::Priority::Election;
    }

public:
    ProofVerifier() = default;
    ProofVerifier(const ProofVerifier&) = delete;
    ProofVerifier& operator=(const ProofVerifier&) = delete;
    ~ProofVerifier() {
        std::unique_lock lock(state_->mutex);
        state_->stopping = true;
        state_->done.wait(lock, [&] { return !state_->outstanding; });
    }

    // Number of submitted tickets for which no mathematical group has started.
    [[nodiscard]] std::size_t Pending(ProofPriority priority) {
        std::lock_guard lock(state_->mutex);
        return state_->pending[priority == ProofPriority::Block ? 1 : 0];
    }

    void VerifyGroupsAsync(std::size_t count, std::function<bool(std::size_t)> verify,
                           std::function<void(bool)> complete,
                           ProofPriority priority = ProofPriority::Normal,
                           std::shared_ptr<compute::PriorityToken> token = {}) {
        if (!complete) return;
        if (!count) { complete(true); return; }
        if (!verify) { complete(false); return; }
        const auto kind = priority == ProofPriority::Block ? 1u : 0u;
        std::shared_ptr<Call> call;
        try { call = std::make_shared<Call>(state_, kind); }
        catch (...) { complete(false); return; }
        bool stopped;
        {
            std::lock_guard lock(state_->mutex);
            stopped = state_->stopping;
            if (!stopped) { ++state_->pending[kind]; ++state_->outstanding; }
        }
        if (stopped) { complete(false); return; }
        // Keep a callable copy for submission failures. Submit enqueues all
        // groups atomically, so no callback can race that failure path.
        try {
            GetProofPool().Submit(count,
                [call, verify = std::move(verify)](std::size_t group) {
                    call->Start();
                    return verify(group);
                },
                [call, complete](bool valid, std::exception_ptr error) {
                    call->Finish();
                    complete(valid && !error);
                }, Priority(priority), std::move(token));
        } catch (...) {
            call->Finish();
            complete(false);
        }
    }

    [[nodiscard]] bool VerifyGroups(std::size_t count, const std::function<bool(std::size_t)>& verify,
                                    ProofPriority priority = ProofPriority::Normal,
                                    std::shared_ptr<compute::PriorityToken> token = {}) {
        if (!count) return true;
        if (!verify) return false;
        if (GetProofPool().IsWorker()) {
            // No pool worker may wait for groups queued to the same pool.
            work_compute::ProofActivity activity;
            try { return GetProofPool().Run(count, verify, Priority(priority), std::move(token)); }
            catch (...) { return false; }
        }
        auto result = std::make_shared<std::promise<bool>>();
        auto future = result->get_future();
        VerifyGroupsAsync(count, verify, [result](bool valid) { result->set_value(valid); }, priority, std::move(token));
        return future.get();
    }
};

} // namespace chain::work_election
