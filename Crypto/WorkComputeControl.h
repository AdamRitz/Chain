#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace chain::work_compute {

class Cancelled : public std::runtime_error {
public:
    Cancelled() : std::runtime_error("Work computation cancelled") {}
};

// Only the background generator installs a checkpoint. Mathematical proof
// verification remains independent of the generator's pause/cancel state.
inline std::function<void()>& CurrentCheckpoint() {
    static thread_local std::function<void()> checkpoint;
    return checkpoint;
}
inline void Checkpoint() { if (CurrentCheckpoint()) CurrentCheckpoint()(); }
class ScopedCheckpoint {
    std::function<void()> previous_;
public:
    explicit ScopedCheckpoint(std::function<void()> current)
        : previous_(std::move(CurrentCheckpoint())) { CurrentCheckpoint() = std::move(current); }
    ~ScopedCheckpoint() { CurrentCheckpoint() = std::move(previous_); }
    ScopedCheckpoint(const ScopedCheckpoint&) = delete;
    ScopedCheckpoint& operator=(const ScopedCheckpoint&) = delete;
};

class Control {
    std::mutex mutex_;
    std::condition_variable ready_;
    std::size_t proofs_ = 0;
    bool producing_ = false;
    std::atomic<std::uint64_t> pausedNs_{0};
public:
    void BeginProof() { std::lock_guard lock(mutex_); ++proofs_; }
    void EndProof() {
        { std::lock_guard lock(mutex_); --proofs_; }
        ready_.notify_all();
    }
    void Notify() { ready_.notify_all(); }
    void SetProducing(bool value) {
        { std::lock_guard lock(mutex_); if (producing_==value) return; producing_ = value; }
        ready_.notify_all();
    }
    void Wait(const std::atomic<bool>& running) {
        if (!running.load(std::memory_order_relaxed)) throw Cancelled();
        std::unique_lock lock(mutex_);
        const auto began = std::chrono::steady_clock::now();
        const bool paused = proofs_ || producing_;
        while ((proofs_ || producing_) && running.load(std::memory_order_relaxed))
            ready_.wait_for(lock, std::chrono::milliseconds(50));
        if (paused) pausedNs_ += std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-began).count();
        if (!running.load(std::memory_order_relaxed)) throw Cancelled();
    }
    std::size_t ActiveProofs() { std::lock_guard lock(mutex_); return proofs_; }
    bool Producing() { std::lock_guard lock(mutex_); return producing_; }
    bool Paused() { std::lock_guard lock(mutex_); return producing_ || proofs_; }
    std::uint64_t PausedNs() const { return pausedNs_.load(); }
};
inline Control& GetControl() { static Control control; return control; }
class ProofActivity {
public:
    ProofActivity() { GetControl().BeginProof(); }
    ~ProofActivity() { GetControl().EndProof(); }
    ProofActivity(const ProofActivity&) = delete;
    ProofActivity& operator=(const ProofActivity&) = delete;
};

} // namespace chain::work_compute
