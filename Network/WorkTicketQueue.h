#pragma once

#include "../Crypto/WorkElection.h"
#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <set>

namespace chain::work_queue {

using work_election::Digest;
using work_election::Ticket;

inline constexpr std::size_t kCollectionCapacity = 2048;
// Reserve enough raw-message budget for every identity at the largest legal
// ticket size (v1 or v2). Storage is allocated only as tickets arrive; decoded
// tickets and indexes use additional memory. The receive path shares this bound.
static_assert(kCollectionCapacity <= std::numeric_limits<std::size_t>::max() / work_election::kMaxTicketBytes);
inline constexpr std::size_t kCollectionByteLimit = kCollectionCapacity * work_election::kMaxTicketBytes;
inline constexpr std::size_t kSelectionSize = 5;

inline bool TicketLess(const Ticket& left, const Ticket& right) {
    const auto a = work_election::DeriveScore(left.context, left.publicKey);
    const auto b = work_election::DeriveScore(right.context, right.publicKey);
    return a == b ? left.publicKey < right.publicKey : a < b;
}

// Only records that already passed full verification belong in this span.
// Pending tickets never change the threshold used to skip mathematical work.
inline bool IsCompetitive(const Ticket& ticket,
        std::span<const std::shared_ptr<const Ticket>> verified, std::size_t limit = 10) {
    if (limit == 0) return false;
    const Ticket* worst = nullptr;
    std::size_t count = 0;
    for (const auto& item : verified) {
        if (!item || item->context != ticket.context) continue;
        if (item->publicKey == ticket.publicKey) return false;
        ++count;
        if (!worst || TicketLess(*worst, *item)) worst = item.get();
    }
    return count < limit || (worst && TicketLess(ticket, *worst));
}

struct PendingTicket {
    Ticket record;
    std::vector<std::uint8_t> bytes;
    Digest hash{}, score{};
    std::uint64_t source = 0;

    PendingTicket(Ticket ticket, std::vector<std::uint8_t> message,
                  Digest messageHash, std::uint64_t peer)
        : record(std::move(ticket)), bytes(std::move(message)), hash(messageHash),
          score(work_election::DeriveScore(record.context, record.publicKey)), source(peer) {}
};

// The node holds workQueueMutex for all accesses. Collect one ticket per public
// key, close and sort once, then verify tickets in increasing score order.
class TicketQueue {
    std::vector<PendingTicket> pending_;
    std::set<work_election::PublicKey> seen_;
    std::optional<work_election::Context> context_;
    std::size_t capacity_, byteLimit_, bytes_ = 0;
    bool closed_ = false;

    static bool Less(const PendingTicket& a, const PendingTicket& b) {
        if (a.score != b.score) return a.score < b.score;
        if (a.record.publicKey != b.record.publicKey) return a.record.publicKey < b.record.publicKey;
        return a.hash < b.hash;
    }
public:
    explicit TicketQueue(std::size_t capacity = kCollectionCapacity,
                         std::size_t byteLimit = kCollectionByteLimit)
        : capacity_(capacity), byteLimit_(byteLimit) {}

    std::vector<PendingTicket> Reset(const work_election::Context& context) {
        auto result = Drain();
        context_ = context;
        return result;
    }
    bool Matches(const work_election::Context& context) const {
        return context_ && *context_ == context;
    }
    const std::optional<work_election::Context>& Context() const { return context_; }
    bool Closed() const { return closed_; }
    bool Push(PendingTicket ticket) {
        if (!Matches(ticket.record.context) || closed_ || seen_.contains(ticket.record.publicKey) ||
                seen_.size() >= capacity_ || ticket.bytes.size() > byteLimit_ - bytes_) return false;
        const auto size = ticket.bytes.size();
        const auto identity = ticket.record.publicKey;
        seen_.insert(identity);
        try {
            pending_.push_back(std::move(ticket));
        } catch (...) {
            seen_.erase(identity);
            throw;
        }
        bytes_ += size;
        return true;
    }
    void Close() {
        if (closed_) return;
        // Reverse ordering allows constant-time removal of the smallest ticket.
        std::sort(pending_.begin(), pending_.end(),
            [](const auto& a, const auto& b) { return Less(b, a); });
        closed_ = true;
    }
    std::optional<PendingTicket> TakeBest() {
        if (!closed_ || pending_.empty()) return std::nullopt;
        PendingTicket result = std::move(pending_.back());
        pending_.pop_back();
        bytes_ -= result.bytes.size();
        return result;
    }
    std::size_t Size() const { return pending_.size(); }
    std::size_t Bytes() const { return bytes_; }
    const std::vector<PendingTicket>& Records() const { return pending_; }
    std::vector<PendingTicket> ClearPending() {
        auto result = std::move(pending_);
        pending_.clear();
        bytes_ = 0;
        return result;
    }
    std::vector<PendingTicket> Drain() {
        auto result = ClearPending();
        seen_.clear();
        context_.reset();
        closed_ = false;
        return result;
    }
};

} // namespace chain::work_queue
