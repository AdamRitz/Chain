#pragma once

#include "../Crypto/WorkElection.h"
#include <deque>
#include <map>

namespace chain::work_consensus {

// The complete submitted set is immutable once its round has closed. Cache
// the election result, including rejected tickets, rather than single groups.
struct DeferredElection {
    work_election::Digest id{};
    std::vector<std::shared_ptr<const work_election::Ticket>> tickets;
};
struct DeferredResult {
    std::vector<work_election::PublicKey> members;
    std::size_t checked = 0;
};
class DeferredElections {
    struct Entry {
        std::shared_ptr<std::promise<DeferredResult>> promise;
        std::shared_future<DeferredResult> future;
    };
    std::mutex mutex_;
    std::map<work_election::Digest, Entry> entries_;
    std::deque<work_election::Digest> order_;
public:
    void Clear() {
        std::lock_guard lock(mutex_);
        for (const auto& [id, entry] : entries_)
            if (entry.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                throw std::logic_error("Cannot clear active deferred elections");
        entries_.clear(); order_.clear();
    }
    std::optional<DeferredResult> Ready(const DeferredElection& election) {
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(election.id);
        if (it == entries_.end() || it->second.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return {};
        return it->second.future.get();
    }
    std::shared_future<DeferredResult> Verify(std::shared_ptr<const DeferredElection> election,
        work_election::VerificationCache& cache, work_election::ProofVerifier& verifier,
        work_election::ProofPriority priority = work_election::ProofPriority::Normal) {
        std::shared_ptr<std::promise<DeferredResult>> promise;
        std::shared_future<DeferredResult> future;
        {
            std::lock_guard lock(mutex_);
            if (const auto it = entries_.find(election->id); it != entries_.end()) return it->second.future;
            promise = std::make_shared<std::promise<DeferredResult>>();
            future = promise->get_future().share();
            entries_.emplace(election->id, Entry{promise, future});
            order_.push_back(election->id);
            while (order_.size() > 64) {
                const auto it = entries_.find(order_.front());
                if (it->second.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) break;
                entries_.erase(it); order_.pop_front();
            }
        }
        struct Pending : std::enable_shared_from_this<Pending> {
            std::shared_ptr<const DeferredElection> election;
            std::shared_ptr<std::promise<DeferredResult>> promise;
            work_election::VerificationCache* cache;
            work_election::ProofVerifier* verifier;
            work_election::ProofPriority priority;
            DeferredResult result;
            void Next(bool valid = false) {
                if (valid) result.members.push_back(election->tickets[result.checked - 1]->publicKey);
                if (result.members.size() == 5 || result.checked == election->tickets.size()) {
                    promise->set_value(std::move(result)); return;
                }
                auto ticket = election->tickets[result.checked++];
                const work_election::AnchorLookup lookup = [ticket](std::uint64_t round, work_election::Digest& anchor) {
                    return work_election::TicketAnchor(*ticket, round, anchor);
                };
                work_election::VerifyTicketAsync(ticket, ticket->context, lookup,
                    [self = shared_from_this()](bool ok) { self->Next(ok); }, cache, verifier, priority);
            }
        };
        auto pending = std::make_shared<Pending>();
        pending->election = std::move(election); pending->promise = promise;
        pending->cache = &cache; pending->verifier = &verifier; pending->priority = priority;
        pending->Next();
        return future;
    }
};
inline DeferredElections deferredElections;

} // namespace chain::work_consensus
