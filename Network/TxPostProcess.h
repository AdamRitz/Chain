#pragma once
#include "../Crypto/ComputePool.h"

namespace chain::tx_postprocess {
inline std::unique_ptr<compute::Pool>& Executor() {
    static std::unique_ptr<compute::Pool> pool;
    return pool;
}
inline void Configure(std::size_t count) {
    if (count > 1) throw std::invalid_argument("Transaction postprocessing uses zero or one thread");
    if (Executor()) throw std::logic_error("Transaction postprocessing already configured");
    if (count) Executor() = std::make_unique<compute::Pool>(count);
}
// Every caller retains the original transaction-count/byte reservation until
// registration and relay finish. This queue cannot bypass admission limits.
// Registration precedes relay; the pool gives relay a turn after eight
// registration tasks. Zero threads preserves the original inline path.
inline void Post(std::function<void()> task, bool registration = true) {
    if (Executor()) Executor()->Post(registration ? compute::Priority::Block : compute::Priority::Transaction, std::move(task));
    else task();
}
inline void WaitIdle() { if (Executor()) Executor()->WaitIdle(); }
inline void Join() { if (Executor()) Executor()->Join(); }
} // namespace chain::tx_postprocess
