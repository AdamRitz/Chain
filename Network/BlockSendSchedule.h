#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stdexcept>

namespace chain {
// A scheduled send keeps its monotonic deadline while other work runs.
// An overdue deadline is handled once, then the following slot is scheduled.
class BlockSendSchedule {
public:
    using Clock=std::chrono::steady_clock;
private:
    Clock::time_point deadline_{};
    std::uint64_t period_=0,ahead_=0,version_=0;
    bool armed_=false;
public:
    BlockSendSchedule(std::uint64_t period,std::uint64_t ahead):period_(period),ahead_(ahead) {
        if (!period_||!ahead_||ahead_>period_) throw std::invalid_argument("Invalid block send schedule");
    }
    void Observe(std::uint64_t logicalMs,Clock::time_point now,std::uint64_t version) {
        if (armed_&&version==version_) return;
        const auto phase=logicalMs%period_,send=period_-ahead_;
        const auto candidate=now+std::chrono::milliseconds(static_cast<std::int64_t>(send)-static_cast<std::int64_t>(phase));
        deadline_=armed_?std::min(deadline_,candidate):candidate;
        version_=version;armed_=true;
    }
    bool Due(Clock::time_point now) const { return armed_&&now>=deadline_; }
    Clock::time_point Deadline() const { return deadline_; }
    void Advance(std::uint64_t logicalMs,Clock::time_point now,bool producedCurrentSlot=false) {
        const auto phase=logicalMs%period_,send=period_-ahead_;
        const auto delay=!producedCurrentSlot&&phase<send?send-phase:period_-phase+send;
        deadline_=now+std::chrono::milliseconds(delay);
    }
};
} // namespace chain
