#pragma once

#include "VdfRules.h"
#include "FixedSlotSchedule.h"
#include "DeferredWorkElection.h"
#include "../Crypto/WorkElection.h"

#include <atomic>
#include <memory>
#include <map>

namespace chain::work_consensus {

using vdf_consensus::Config;
using vdf_consensus::Digest;
using vdf_consensus::PublicKey;
using vdf_consensus::Signature;
using vdf_consensus::ProducerTurn;
using work_election::Commit;
using work_election::Reveal;
using work_election::Ticket;
using work_election::AnchorLookup;

// Explicit upgrade height for an existing test chain. Configured once before
// opening its database; persisted there and identical on every cluster node.
inline std::uint64_t deferredStartEpoch = std::numeric_limits<std::uint64_t>::max();
inline std::uint64_t ElectionVersion(const Config& config, std::uint64_t epoch) {
    return config.workElectionVersion == 2 && epoch >= deferredStartEpoch ? 3 : config.workElectionVersion;
}
inline constexpr std::size_t kPoolSize = 10;
inline constexpr std::size_t kMaxAnnouncements = 2048;
inline work_election::VerificationCache proofCache;
// Network tickets and block verification share the same two mathematical
// workers. Keep them alive until block verification has also stopped.
inline work_election::ProofVerifier& GetProofVerifier() {
    static work_election::ProofVerifier verifier;
    return verifier;
}

struct Finalization {
    Digest seed{};
    std::uint8_t missingMask = 0;
    std::vector<Digest> values;
    std::vector<PublicKey> nextCommittee;
    bool operator==(const Finalization&) const = default;
};

struct Announcement {
    PublicKey publicKey{};
    Digest ticketHash{};
    Signature signature{};
    bool operator==(const Announcement&) const = default;
};

struct AnnouncedTicket {
    Digest ticketHash{};
    Signature signature{};
    std::uint8_t stage = 0;
};
using AnnouncementMap = std::map<PublicKey, AnnouncedTicket>;

struct Delta {
    std::vector<Commit> commits;
    std::vector<Reveal> reveals;
    std::vector<Ticket> tickets;
    std::optional<Finalization> finalization;
    std::uint8_t version = 1;
    std::vector<Announcement> announcements;
    bool operator==(const Delta&) const = default;
};

// Snapshots share accepted proofs. A normal transaction block copies at most
// ten pointers, not thirty-two proofs per candidate.
struct State {
    Digest chainId{};
    std::uint64_t epoch = 0;
    std::uint64_t electionVersion = 1;
    std::shared_ptr<const DeferredElection> pendingElection;
    std::shared_ptr<const DeferredElection> submittedElection;
    std::uint64_t startSlot = 0;
    std::uint64_t lastSlot = 0;
    Digest anchor{};
    std::vector<PublicKey> committee;
    std::vector<Commit> commits;
    std::vector<Reveal> reveals;
    Digest seed{};
    std::uint8_t missingMask = 0;
    bool seedReady = false;
    std::shared_ptr<const AnnouncementMap> announcements;
    std::vector<std::shared_ptr<const Ticket>> pool;
    std::vector<PublicKey> nextCommittee;
    bool frozen = false;
    bool firstStageComplete = false;
    ProducerTurn turn{};
    std::uint64_t blocksProduced = 0;
    std::uint8_t disqualifiedMask = 0;
};

struct Schedule {
    PublicKey producer{};
    ProducerTurn turn{};
    std::uint8_t disqualifiedMask = 0;
};

[[nodiscard]] inline std::uint64_t Offset(const State& state, std::uint64_t slot) {
    if (slot < state.startSlot) throw std::invalid_argument("Work slot precedes its round");
    return slot - state.startSlot;
}

[[nodiscard]] inline std::uint8_t CollectionStage(const State& state, std::uint64_t slot, const Config& config) {
    if (state.frozen) return 0;
    const auto offset = Offset(state, slot);
    if (ElectionVersion(config, state.epoch) == 2 && state.firstStageComplete && offset >= config.firstProofEndSlot) return 0;
    if (offset >= config.revealEndSlot && offset < config.ticketEndSlot) return 1;
    if (ElectionVersion(config, state.epoch) >= 2 && offset >= config.firstProofEndSlot && offset < config.secondTicketEndSlot)
        return 2;
    return 0;
}

[[nodiscard]] inline std::uint8_t VerificationStage(const State& state, std::uint64_t slot, const Config& config) {
    if (state.frozen) return 0;
    const auto offset = Offset(state, slot);
    if (ElectionVersion(config, state.epoch) == 2 && state.firstStageComplete && offset >= config.firstProofEndSlot) return 0;
    if (offset >= config.ticketEndSlot && offset < (ElectionVersion(config, state.epoch) >= 2 ? config.firstProofEndSlot : config.proofEndSlot))
        return 1;
    if (ElectionVersion(config, state.epoch) >= 2 && offset >= config.secondTicketEndSlot && offset < config.proofEndSlot)
        return 2;
    return 0;
}

[[nodiscard]] inline const AnnouncedTicket* FindAnnouncement(const State& state, const PublicKey& publicKey) {
    if (!state.announcements) return nullptr;
    const auto found = state.announcements->find(publicKey);
    return found == state.announcements->end() ? nullptr : &found->second;
}

[[nodiscard]] inline std::size_t AnnouncementCount(const State& state) {
    return state.announcements ? state.announcements->size() : 0;
}

[[nodiscard]] inline Digest HashTicket(const Ticket& ticket) {
    const auto bytes = work_election::detail::Unsigned(ticket);
    return work_election::detail::Hash("Chain/WorkElection/TicketSignature/v1", {bytes});
}

[[nodiscard]] inline Digest AnnouncementSigningHash(const work_election::Context& context,
    const Announcement& record) {
    work_election::detail::Writer out;
    out.U16(context.proofVersion);
    work_election::detail::WriteContext(out, context);
    out.Bytes(record.publicKey); out.Bytes(record.ticketHash);
    return work_election::detail::Hash("Chain/WorkElection/AnnouncementSignature/v2", {out.bytes});
}

[[nodiscard]] inline Announcement MakeAnnouncement(const Ticket& ticket, const work_election::SecretKey& secretKey) {
    Announcement record{ticket.publicKey, HashTicket(ticket)};
    PublicKey publicKey{};
    crypto_sign_ed25519_sk_to_pk(publicKey.data(), secretKey.data());
    if (publicKey != record.publicKey) throw std::invalid_argument("Work announcement signing key mismatch");
    const auto digest = AnnouncementSigningHash(ticket.context, record);
    if (crypto_sign_detached(record.signature.data(), nullptr, digest.data(), digest.size(), secretKey.data()) != 0)
        throw std::runtime_error("Work announcement signing failed");
    return record;
}

[[nodiscard]] inline bool VerifyAnnouncement(const work_election::Context& context, const Announcement& record) noexcept {
    try {
        if (!work_election::detail::ValidContext(context) || record.publicKey == PublicKey{} || record.ticketHash == Digest{}) return false;
        const auto digest = AnnouncementSigningHash(context, record);
        return crypto_sign_verify_detached(record.signature.data(), digest.data(), digest.size(), record.publicKey.data()) == 0;
    } catch (...) { return false; }
}

[[nodiscard]] inline bool ScoreAllowed(const work_election::Context& context, const PublicKey& publicKey,
    std::uint64_t percent) {
    if (!percent || percent > 100) return false;
    const auto score = work_election::DeriveScore(context, publicKey);
    // score is a 256-bit big-endian integer. Its product with 100 is less
    // than percent * 2^256 exactly when the high carry is below percent.
    std::uint32_t carry = 0;
    for (auto it = score.rbegin(); it != score.rend(); ++it)
        carry = (static_cast<std::uint32_t>(*it) * 100 + carry) >> 8;
    return carry < percent;
}

[[nodiscard]] inline bool AnnouncementAllowsTicket(const State& state, const Ticket& ticket,
    std::uint8_t stage, const Config& config) {
    const auto* found = FindAnnouncement(state, ticket.publicKey);
    return stage && found && found->stage && found->stage <= stage &&
        found->ticketHash == HashTicket(ticket) &&
        ScoreAllowed(ticket.context, ticket.publicKey,
            found->stage == 1 ? config.firstTicketPercent : config.secondTicketPercent);
}

[[nodiscard]] inline bool CanFinalize(const State& state, std::uint64_t slot, const Config& config) {
    if (state.frozen || !state.seedReady) return false;
    if (Offset(state, slot) >= config.proofEndSlot) return true;
    return ElectionVersion(config, state.epoch) == 2 && state.firstStageComplete &&
        Offset(state, slot) >= config.firstProofEndSlot;
}

[[nodiscard]] inline work_election::BeaconContext BeaconContextFor(const State& state) {
    if (state.epoch > std::numeric_limits<std::uint64_t>::max() - (state.electionVersion >= 3 ? 2 : 1))
        throw std::invalid_argument("Work epoch overflow");
    return {state.chainId, state.epoch + (state.electionVersion >= 3 ? 2 : 1), state.anchor};
}

[[nodiscard]] inline State Initialize(const Config& config, const Digest& chainId,
    std::uint64_t epoch, std::uint64_t startSlot, const Digest& anchor,
    const std::vector<PublicKey>& committee, std::uint64_t lastSlot = 0) {
    vdf_consensus::ValidateConfig(config);
    if (!config.workElection || committee.empty() || committee.size() > vdf_consensus::kMaxCandidates ||
        startSlot < vdf_consensus::StartSlot(config) || lastSlot >= startSlot)
        throw std::invalid_argument("Invalid Work round initialization");
    for (std::size_t i = 0; i < committee.size(); ++i) {
        if (committee[i] == PublicKey{} || std::find(committee.begin(), committee.begin() + i, committee[i]) != committee.begin() + i)
            throw std::invalid_argument("Invalid Work committee");
    }
    State state;
    state.chainId = chainId;
    state.epoch = epoch;
    state.electionVersion = ElectionVersion(config, epoch);
    state.startSlot = startSlot;
    state.lastSlot = lastSlot;
    state.anchor = anchor;
    state.committee = committee;
    return state;
}

[[nodiscard]] inline std::shared_ptr<const DeferredElection> MakeDeferredElection(const State& state) {
    auto result = std::make_shared<DeferredElection>();
    result->tickets = state.pool;
    // Include the round and branch even when no tickets were submitted.
    work_election::detail::Writer out;
    out.Bytes(state.chainId); out.U64(state.epoch); out.Bytes(state.anchor); out.Bytes(state.seed);
    for (const auto& ticket : result->tickets) {
        const auto bytes = work_election::EncodeTicket(*ticket);
        out.Bytes(work_election::detail::Hash("Chain/WorkElection/SubmittedTicket/v3", {bytes}));
    }
    result->id = work_election::detail::Hash("Chain/WorkElection/SubmittedSet/v3", {out.bytes});
    return result;
}

[[nodiscard]] inline std::vector<PublicKey> ResolveDeferredCommittee(
    std::shared_ptr<const DeferredElection> election, const std::vector<PublicKey>& fallback) {
    if (!election) return fallback;
    auto ready = deferredElections.Ready(*election);
    if (!ready) {
        // No producer of the new round is authorized until its older election
        // has been checked. Cold sync/restart may need to finish this work.
        work_election::GetProofPool().SetElectionPaused(false);
        work_compute::GetControl().SetProducing(false);
        ready = deferredElections.Verify(election, proofCache, GetProofVerifier()).get();
    }
    return ready->members.size() == vdf_consensus::kMaxCandidates ? ready->members : fallback;
}

[[nodiscard]] inline State ForNextEpoch(const State& parent, std::uint64_t slot,
    const Digest& anchor, const Config& config) {
    if (!parent.frozen || parent.blocksProduced != config.epochBlocks ||
        parent.epoch == std::numeric_limits<std::uint64_t>::max())
        throw std::invalid_argument("Incomplete previous Work round");
    const auto committee = parent.electionVersion >= 3 ?
        ResolveDeferredCommittee(parent.pendingElection, parent.committee) : parent.nextCommittee;
    auto state = Initialize(config, parent.chainId, parent.epoch + 1, slot, anchor, committee, parent.lastSlot);
    if (parent.electionVersion >= 3) state.pendingElection = parent.submittedElection;
    return state;
}

// Reveals become authoritative only through the parent chain. All nodes derive
// the same absent values even when their broadcast receive times differ.
[[nodiscard]] inline State ForSlot(const State& parent, std::uint64_t slot, const Config& config) {
    State state = parent;
    if (state.seedReady || Offset(state, slot) < config.revealEndSlot) return state;
    const auto context = BeaconContextFor(state);
    std::vector<std::uint8_t> bytes;
    bytes.insert(bytes.end(), state.chainId.begin(), state.chainId.end());
    const auto at = bytes.size(); bytes.resize(at + 8);
    vdf_consensus::detail::Write64(bytes.data() + at, context.targetEpoch);
    bytes.insert(bytes.end(), state.anchor.begin(), state.anchor.end());
    state.missingMask = 0;
    bytes.push_back(static_cast<std::uint8_t>(state.committee.size()));
    for (std::size_t i = 0; i < state.committee.size(); ++i) {
        const auto& pk = state.committee[i];
        bytes.insert(bytes.end(), pk.begin(), pk.end());
        const auto found = std::find_if(state.reveals.begin(), state.reveals.end(),
            [&](const Reveal& record) { return record.publicKey == pk; });
        Digest value{};
        if (found != state.reveals.end()) value = found->value;
        else state.missingMask |= static_cast<std::uint8_t>(1u << i);
        bytes.insert(bytes.end(), value.begin(), value.end());
    }
    bytes.push_back(state.missingMask);
    state.seed = vdf_election::detail::Hash("Chain/WorkElection/Beacon/v1", {bytes});
    state.seedReady = true;
    return state;
}

[[nodiscard]] inline work_election::Context TicketContextFor(const State& state, const Config& config) {
    if (!state.seedReady) throw std::invalid_argument("Work random seed is not available");
    work_election::Context context;
    context.chainId = state.chainId;
    context.targetEpoch = state.epoch + (ElectionVersion(config, state.epoch) >= 3 ? 2 : 1);
    context.anchor = state.anchor;
    context.randomSeed = state.seed;
    // Round e-1 finished immediately before this round and may still be computing.
    context.matureRounds = state.epoch > 0 ? state.epoch - 1 : 0;
    context.iterations = config.workIterations;
    context.groups = static_cast<std::uint32_t>(config.workGroups);
    context.groupSize = static_cast<std::uint32_t>(config.workGroupSize);
    context.proofVersion = static_cast<std::uint16_t>(config.workProofVersion);
    return context;
}

[[nodiscard]] inline bool TicketLess(const Ticket& left, const Ticket& right) {
    const auto a = work_election::DeriveScore(left.context, left.publicKey);
    const auto b = work_election::DeriveScore(right.context, right.publicKey);
    return a == b ? left.publicKey < right.publicKey : a < b;
}

[[nodiscard]] inline Finalization ExpectedFinalization(const State& parent, std::uint64_t slot,
    const Config& config) {
    const auto state = ForSlot(parent, slot, config);
    if (!CanFinalize(state, slot, config))
        throw std::invalid_argument("Work election is not complete");
    Finalization record;
    record.seed = state.seed;
    record.missingMask = state.missingMask;
    for (const auto& pk : state.committee) {
        const auto found = std::find_if(state.reveals.begin(), state.reveals.end(),
            [&](const Reveal& reveal) { return reveal.publicKey == pk; });
        record.values.push_back(found == state.reveals.end() ? Digest{} : found->value);
    }
    if (ElectionVersion(config, state.epoch) >= 3) return record;
    for (const auto& ticket : state.pool) {
        record.nextCommittee.push_back(ticket->publicKey);
        if (record.nextCommittee.size() == vdf_consensus::kMaxCandidates) break;
    }
    if (record.nextCommittee.empty() || (config.workElectionVersion == 2 && record.nextCommittee.size() < vdf_consensus::kMaxCandidates))
        record.nextCommittee = state.committee;
    return record;
}

// Closing an elapsed fixed round uses only records already in its parent
// branch. It also works when nobody produced a finalization block.
[[nodiscard]] inline State CloseFixedRound(const State& parent, const Config& config) {
    if (!FixedEnabledForEpoch(parent.epoch))
        throw std::invalid_argument("Cannot close a legacy round by its clock");
    if (parent.frozen) return parent;
    const auto start = FixedEpochStartSlot(parent.epoch, config);
    if (parent.startSlot != start || config.epochBlocks - 1 > UINT64_MAX - start)
        throw std::invalid_argument("Invalid fixed round start");
    const auto last = start + config.epochBlocks - 1;
    auto state = ForSlot(parent, last, config);
    const auto finalization = ExpectedFinalization(state, last, config);
    state.nextCommittee = finalization.nextCommittee;
    state.frozen = true;
    if (state.electionVersion >= 3 && !state.pool.empty()) state.submittedElection = MakeDeferredElection(state);
    return state;
}

// Advance through elapsed rounds even when entire rounds contain no blocks.
// At most the two outstanding elections need resolution; empty intervening
// rounds preserve the committee and can then be skipped in constant time.
[[nodiscard]] inline State ForFixedSlot(const State& parent, std::uint64_t slot,
    const Digest& anchor, const Config& config, bool waitForProofs = true) {
    const auto target = FixedEpochAtSlot(slot, config);
    if (target < parent.epoch || slot <= parent.lastSlot)
        throw std::invalid_argument("Fixed schedule slot does not follow its parent");
    if (!FixedEnabledForEpoch(parent.epoch) && parent.lastSlot >= fixedSchedule.startSlot)
        throw std::invalid_argument("Fixed schedule activation overlaps legacy block slots");
    State state = parent;
    while (state.epoch < target) {
        if (FixedEnabledForEpoch(state.epoch)) state = CloseFixedRound(state, config);
        else if (state.epoch == UINT64_MAX || state.epoch + 1 != fixedSchedule.startEpoch ||
            !state.frozen || state.blocksProduced != config.epochBlocks)
            throw std::invalid_argument("Fixed schedule activation requires a complete legacy round");
        auto committee = state.nextCommittee;
        if (state.electionVersion >= 3) {
            if (waitForProofs) committee = ResolveDeferredCommittee(state.pendingElection, state.committee);
            else if (!state.pendingElection) committee = state.committee;
            else {
                const auto ready = deferredElections.Ready(*state.pendingElection);
                if (!ready) throw std::runtime_error("Fixed schedule committee verification is pending");
                committee = ready->members.size() == vdf_consensus::kMaxCandidates ? ready->members : state.committee;
            }
        }
        if (committee.empty()) committee = state.committee;
        auto next = Initialize(config, state.chainId, state.epoch + 1,
            FixedEpochStartSlot(state.epoch + 1, config), anchor, committee, state.lastSlot);
        if (state.electionVersion >= 3) next.pendingElection = state.submittedElection;
        state = std::move(next);
        if (state.epoch < target && !state.pendingElection) {
            state = Initialize(config, state.chainId, target, FixedEpochStartSlot(target, config),
                anchor, state.committee, state.lastSlot);
        }
    }
    if (state.startSlot != FixedEpochStartSlot(state.epoch, config))
        throw std::invalid_argument("Fixed schedule round has an inconsistent start slot");
    return ForSlot(state, slot, config);
}

// Empty slots remove an owner for the rest of a legacy round. The following owner
// completes the unfinished 32-block allocation. If every member timed out,
// recovery reopens only the existing committee after the configured gap.
[[nodiscard]] inline std::optional<Schedule> Preview(const State& state, std::uint64_t slot,
    const Config& config) noexcept {
    try {
        if (FixedEnabledForEpoch(state.epoch)) {
            if (!config.workElection || state.committee.empty() || state.committee.size() > 5 ||
                !config.consecutiveBlocks || slot < state.startSlot || slot <= state.lastSlot ||
                state.startSlot != FixedEpochStartSlot(state.epoch, config) ||
                slot - state.startSlot >= config.epochBlocks) return std::nullopt;
            const auto offset = slot - state.startSlot;
            const auto owner = offset / config.consecutiveBlocks;
            // A smaller bootstrap committee repeats its members over five
            // windows. A normal elected committee always contains five keys.
            return Schedule{state.committee[owner % state.committee.size()],
                ProducerTurn{owner, offset % config.consecutiveBlocks + 1}, 0};
        }
        if (!config.workElection || state.committee.empty() || state.committee.size() > 5 ||
            !config.producerTimeoutSlots || !config.consecutiveBlocks || state.turn.blocks > config.consecutiveBlocks ||
            slot < state.startSlot || slot <= state.lastSlot || state.blocksProduced >= config.epochBlocks)
            return std::nullopt;
        auto turn = state.turn;
        auto mask = state.disqualifiedMask;
        const auto count = state.committee.size();
        const auto all = static_cast<std::uint8_t>((1u << count) - 1);
        if (mask & static_cast<std::uint8_t>(~all)) return std::nullopt;
        if (!state.epoch && !state.blocksProduced) {
            // Before the first block, all nodes use the genesis clock. Delayed
            // startup removes no identity; an offline first key cannot stall
            // another fixed bootstrap member forever.
            const auto start = vdf_consensus::StartSlot(config);
            if (slot < start) return std::nullopt;
            const auto owner = ((slot - start) / config.producerTimeoutSlots) % count;
            return Schedule{state.committee[owner], ProducerTurn{owner, 1}, 0};
        }
        auto next = [&] {
            for (std::size_t i = 0; i < count; ++i) {
                if (turn.number == std::numeric_limits<std::uint64_t>::max()) throw std::invalid_argument("Work turn overflow");
                ++turn.number;
                if (!(mask & (1u << (turn.number % count)))) return;
            }
        };
        if (turn.blocks == config.consecutiveBlocks) { turn.blocks = 0; next(); }
        auto skipped = state.lastSlot ? (slot - state.lastSlot - 1) / config.producerTimeoutSlots : 0;
        while (skipped && mask != all) {
            mask |= static_cast<std::uint8_t>(1u << (turn.number % count));
            --skipped;
            if (mask != all) next();
        }
        if (mask == all) {
            if (slot - state.lastSlot < vdf_consensus::RecoverySlotGap(count, config)) return std::nullopt;
            mask = 0;
            const auto recovery = vdf_consensus::RecoverySlotGap(count, config);
            const auto offset = (slot - state.lastSlot - recovery) / config.producerTimeoutSlots;
            if (state.turn.number == std::numeric_limits<std::uint64_t>::max() ||
                offset > std::numeric_limits<std::uint64_t>::max() - state.turn.number - 1) return std::nullopt;
            turn.number = state.turn.number + 1 + offset;
            // Keep the remaining allocation, including when the timed-out owner was first.
            if (state.turn.blocks == config.consecutiveBlocks) turn.blocks = 0;
        }
        ++turn.blocks;
        return Schedule{state.committee[turn.number % count], turn, mask};
    } catch (...) { return std::nullopt; }
}

[[nodiscard]] inline State ValidateDelta(const State& parent, const Delta& delta, std::uint64_t slot,
    const AnchorLookup& lookup, const Config& config) {
    const auto version = ElectionVersion(config, parent.epoch);
    const bool deferred = version >= 3, twoStage = version >= 2;
    if (!config.workElection || delta.version != version ||
        delta.commits.size() > 5 || delta.reveals.size() > 5 ||
        delta.tickets.size() > (deferred ? kPoolSize : (twoStage ? vdf_consensus::kMaxCandidates : kPoolSize)) ||
        delta.announcements.size() > kMaxAnnouncements || (!twoStage && !delta.announcements.empty()))
        throw std::invalid_argument("Invalid Work delta size");
    auto state = ForSlot(parent, slot, config);
    const auto offset = Offset(state, slot);
    const auto beacon = BeaconContextFor(state);
    const auto member = [&](const PublicKey& pk) {
        return std::find(state.committee.begin(), state.committee.end(), pk) != state.committee.end();
    };
    for (const auto& commit : delta.commits) {
        if (offset < config.commitStartSlot || offset >= config.commitEndSlot || !member(commit.publicKey) ||
            std::any_of(state.commits.begin(), state.commits.end(), [&](const Commit& old) { return old.publicKey == commit.publicKey; }) ||
            !work_election::VerifyCommit(commit, beacon))
            throw std::invalid_argument("Invalid Work random commitment");
        state.commits.push_back(commit);
    }
    for (const auto& reveal : delta.reveals) {
        if (offset < config.commitEndSlot || offset >= config.revealEndSlot || !member(reveal.publicKey) ||
            std::any_of(state.reveals.begin(), state.reveals.end(), [&](const Reveal& old) { return old.publicKey == reveal.publicKey; }))
            throw std::invalid_argument("Invalid Work random reveal");
        const auto commit = std::find_if(state.commits.begin(), state.commits.end(),
            [&](const Commit& old) { return old.publicKey == reveal.publicKey; });
        if (commit == state.commits.end() || !work_election::VerifyReveal(reveal, beacon, *commit))
            throw std::invalid_argument("Work reveal does not match its commitment");
        state.reveals.push_back(reveal);
    }
    if (!delta.announcements.empty()) {
        const auto stage = CollectionStage(state, slot, config);
        if (!twoStage || !stage || AnnouncementCount(state) + delta.announcements.size() > kMaxAnnouncements)
            throw std::invalid_argument("Work ticket announcement is outside collection or exceeds its limit");
        const auto context = TicketContextFor(state, config);
        auto announcements = state.announcements ? std::make_shared<AnnouncementMap>(*state.announcements) :
            std::make_shared<AnnouncementMap>();
        for (const auto& record : delta.announcements) {
            if (record.publicKey == PublicKey{} || record.ticketHash == Digest{} ||
                !ScoreAllowed(context, record.publicKey, stage == 1 ? config.firstTicketPercent : config.secondTicketPercent) ||
                !VerifyAnnouncement(context, record) ||
                !announcements->emplace(record.publicKey, AnnouncedTicket{record.ticketHash, record.signature, stage}).second)
                throw std::invalid_argument("Invalid or duplicate Work ticket announcement");
        }
        state.announcements = std::move(announcements);
    }
    for (const auto& ticket : delta.tickets) {
        const auto poolLimit = deferred ? kMaxAnnouncements : (twoStage ? vdf_consensus::kMaxCandidates : kPoolSize);
        if (offset < config.revealEndSlot || offset >= config.proofEndSlot || state.frozen ||
            (twoStage && !AnnouncementAllowsTicket(state, ticket, VerificationStage(state, slot, config), config)) ||
            std::any_of(state.pool.begin(), state.pool.end(), [&](const auto& old) { return old->publicKey == ticket.publicKey; }) ||
            (state.pool.size() == poolLimit && (deferred || !TicketLess(ticket, *state.pool.back()))))
            throw std::invalid_argument("Invalid or noncompetitive Work ticket");
        const auto context = TicketContextFor(state, config);
        const bool valid = deferred ? work_election::CheckTicketData(ticket, context, lookup) :
            work_election::VerifyTicket(ticket, context, lookup, nullptr,
                &proofCache, &GetProofVerifier(), work_election::ProofPriority::Block);
        if (!context.matureRounds || !valid)
            throw std::invalid_argument("Invalid Work history proof");
        state.pool.push_back(std::make_shared<const Ticket>(ticket));
        std::sort(state.pool.begin(), state.pool.end(), [](const auto& a, const auto& b) { return TicketLess(*a, *b); });
        if (state.pool.size() > poolLimit) state.pool.pop_back();
        if (version == 2 && VerificationStage(state, slot, config) == 1 && state.pool.size() == vdf_consensus::kMaxCandidates)
            state.firstStageComplete = true;
    }
    if (CanFinalize(state, slot, config)) {
        const auto expected = ExpectedFinalization(state, slot, config);
        if (!delta.finalization || *delta.finalization != expected)
            throw std::invalid_argument("Missing or inconsistent Work election result");
        state.nextCommittee = expected.nextCommittee;
        state.frozen = true;
        if (deferred) state.submittedElection = MakeDeferredElection(state);
    } else if (delta.finalization) {
        throw std::invalid_argument("Unexpected Work election result");
    }
    return state;
}

[[nodiscard]] inline State Advance(const State& parent, const Delta& delta, std::uint64_t slot,
    const PublicKey& producer, const ProducerTurn& turn, const AnchorLookup& lookup, const Config& config) {
    const auto expected = Preview(parent, slot, config);
    if (!expected || expected->producer != producer || expected->turn != turn)
        throw std::invalid_argument("Invalid Work block producer or turn");
    auto state = ValidateDelta(parent, delta, slot, lookup, config);
    state.turn = turn;
    state.lastSlot = slot;
    state.disqualifiedMask = expected->disqualifiedMask;
    ++state.blocksProduced;
    return state;
}

// Run in block verification workers before taking the database commit lock.
// This checks VDF mathematics against the ticket's declared historical hashes.
// Advance still checks the election context and all hashes against the branch.
[[nodiscard]] inline bool CheckDeltaProofShape(const Delta& delta, const Config& config) noexcept {
    try {
        const bool deferred = delta.version == 3, twoStage = delta.version >= 2;
        const bool versionAllowed = delta.version == config.workElectionVersion ||
            (config.workElectionVersion == 2 && deferred && deferredStartEpoch != UINT64_MAX);
        if (!config.workElection || !versionAllowed ||
            delta.commits.size() > 5 || delta.reveals.size() > 5 ||
            delta.announcements.size() > kMaxAnnouncements || (!twoStage && !delta.announcements.empty()) ||
            delta.tickets.size() > (deferred ? kPoolSize : (twoStage ? vdf_consensus::kMaxCandidates : kPoolSize))) return false;
        // Announcement signatures use the branch's complete ticket context;
        // ValidateDelta verifies them once that context is available.
        for (const auto& record : delta.announcements)
            if (record.publicKey == PublicKey{} || record.ticketHash == Digest{}) return false;
        for (std::size_t i = 0; i < delta.tickets.size(); ++i) {
            const auto& ticket = delta.tickets[i];
            if (ticket.context.iterations != config.workIterations || ticket.context.groups != config.workGroups ||
                ticket.context.groupSize != config.workGroupSize ||
                ticket.context.proofVersion != config.workProofVersion ||
                (twoStage && !ScoreAllowed(ticket.context, ticket.publicKey, config.secondTicketPercent)) ||
                !work_election::TicketSampleCount(ticket) ||
                work_election::TicketSampleCount(ticket) > work_election::kMaxWorks ||
                std::any_of(delta.tickets.begin(), delta.tickets.begin() + i,
                    [&](const Ticket& other) { return other.publicKey == ticket.publicKey; })) return false;
        }
        return true;
    } catch (...) { return false; }
}

[[nodiscard]] inline bool VerifyDeltaProofs(const Delta& delta, const Config& config) noexcept {
    if (!CheckDeltaProofShape(delta, config)) return false;
    for (const auto& ticket : delta.tickets) {
        const AnchorLookup lookup = [&](std::uint64_t round, Digest& anchor) {
            return work_election::TicketAnchor(ticket, round, anchor);
        };
        if (delta.version >= 3) {
            if (!work_election::CheckTicketData(ticket, ticket.context, lookup)) return false;
        } else if (!work_election::VerifyTicket(ticket, ticket.context, lookup, nullptr,
                &proofCache, &GetProofVerifier(), work_election::ProofPriority::Block)) return false;
    }
    return true;
}

inline void VerifyDeltaProofsAsync(std::shared_ptr<const Delta> delta, const Config& config,
                                  std::function<void(bool)> complete) {
    if (!CheckDeltaProofShape(*delta, config)) { complete(false); return; }
    if (delta->version >= 3) { complete(VerifyDeltaProofs(*delta, config)); return; }
    // Tickets share the cache with election verification. No computation worker
    // waits for another ticket or for the groups making up its own ticket.
    struct Pending : std::enable_shared_from_this<Pending> {
        std::shared_ptr<const Delta> delta;
        std::function<void(bool)> complete;
        std::size_t index = 0;
        std::atomic<bool> finished{false};
        void Finish(bool valid) noexcept {
            if (finished.exchange(true)) return;
            try { complete(valid); } catch (...) {}
        }
        void Next(bool valid) noexcept {
            if (finished.load()) return;
            try {
                if (!valid || index == delta->tickets.size()) { Finish(valid); return; }
                auto ticket = std::shared_ptr<const Ticket>(delta, &delta->tickets[index++]);
                const auto context = ticket->context;
                const AnchorLookup lookup = [ticket](std::uint64_t round, Digest& anchor) {
                    return work_election::TicketAnchor(*ticket, round, anchor);
                };
                work_election::VerifyTicketAsync(ticket, context, lookup,
                    [self = shared_from_this()](bool ok) { self->Next(ok); },
                    &proofCache, &GetProofVerifier(), work_election::ProofPriority::Block);
            } catch (...) { Finish(false); }
        }
    };
    auto pending = std::make_shared<Pending>();
    pending->delta = std::move(delta); pending->complete = std::move(complete);
    pending->Next(true);
}

namespace detail {
inline void Append32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    const auto offset = out.size(); out.resize(offset + 4);
    vdf_consensus::detail::Write32(out.data() + offset, value);
}
inline void Append(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> value) {
    out.insert(out.end(), value.begin(), value.end());
}
struct Reader {
    std::span<const std::uint8_t> bytes;
    std::size_t offset = 0;
    std::span<const std::uint8_t> Take(std::size_t n) {
        if (n > bytes.size() - offset) throw std::invalid_argument("Truncated Work delta");
        auto result = bytes.subspan(offset, n); offset += n; return result;
    }
    std::uint8_t Byte() { return Take(1)[0]; }
    std::span<const std::uint8_t> Record() {
        const auto n = vdf_consensus::detail::Read32(Take(4).data()); return Take(n);
    }
    template<class T> void Fixed(T& out) { const auto in = Take(out.size()); std::copy(in.begin(), in.end(), out.begin()); }
};
} // namespace detail

[[nodiscard]] inline std::vector<std::uint8_t> EncodeDelta(const Delta& delta) {
    if ((delta.version < 1 || delta.version > 3) ||
        delta.commits.size() > 5 || delta.reveals.size() > 5 || delta.tickets.size() > kPoolSize ||
        delta.announcements.size() > kMaxAnnouncements || (delta.version == 1 && !delta.announcements.empty()))
        throw std::invalid_argument("Oversized Work delta");
    std::vector<std::uint8_t> bytes{delta.version, static_cast<std::uint8_t>(delta.commits.size()),
        static_cast<std::uint8_t>(delta.reveals.size()), static_cast<std::uint8_t>(delta.tickets.size()),
        static_cast<std::uint8_t>(delta.finalization ? 1 : 0)};
    if (delta.version >= 2) detail::Append32(bytes, static_cast<std::uint32_t>(delta.announcements.size()));
    const auto add = [&](const std::vector<std::uint8_t>& encoded) {
        detail::Append32(bytes, static_cast<std::uint32_t>(encoded.size())); detail::Append(bytes, encoded);
    };
    for (const auto& record : delta.commits) add(work_election::EncodeCommit(record));
    for (const auto& record : delta.reveals) add(work_election::EncodeReveal(record));
    for (const auto& record : delta.announcements) {
        detail::Append(bytes, record.publicKey);
        detail::Append(bytes, record.ticketHash);
        detail::Append(bytes, record.signature);
    }
    for (const auto& record : delta.tickets) add(work_election::EncodeTicket(record));
    if (delta.finalization) {
        const auto& record = *delta.finalization;
        if (record.values.empty() || record.values.size() > 5 || (delta.version < 3 && record.nextCommittee.empty()) || record.nextCommittee.size() > 5 ||
            record.missingMask >= (1u << record.values.size())) throw std::invalid_argument("Invalid Work election result encoding");
        detail::Append(bytes, record.seed);
        bytes.push_back(record.missingMask);
        bytes.push_back(static_cast<std::uint8_t>(record.values.size()));
        for (const auto& value : record.values) detail::Append(bytes, value);
        bytes.push_back(static_cast<std::uint8_t>(record.nextCommittee.size()));
        for (const auto& pk : record.nextCommittee) detail::Append(bytes, pk);
    }
    if (bytes.size() > vdf_consensus::kMaxWorkDeltaBytes) throw std::invalid_argument("Oversized Work delta");
    return bytes;
}

[[nodiscard]] inline bool DecodeDelta(std::span<const std::uint8_t> bytes, Delta& result) noexcept {
    try {
        if (bytes.size() > vdf_consensus::kMaxWorkDeltaBytes) return false;
        detail::Reader reader{bytes};
        const auto version = reader.Byte();
        if (version < 1 || version > 3) return false;
        const auto commits = reader.Byte(), reveals = reader.Byte(), tickets = reader.Byte(), finalized = reader.Byte();
        if (commits > 5 || reveals > 5 || tickets > kPoolSize || finalized > 1) return false;
        const auto announcements = version >= 2 ? vdf_consensus::detail::Read32(reader.Take(4).data()) : 0;
        if (announcements > kMaxAnnouncements) return false;
        Delta delta;
        delta.version = version;
        delta.commits.resize(commits); delta.reveals.resize(reveals); delta.tickets.resize(tickets);
        delta.announcements.resize(announcements);
        for (auto& record : delta.commits) if (!work_election::DecodeCommit(reader.Record(), record)) return false;
        for (auto& record : delta.reveals) if (!work_election::DecodeReveal(reader.Record(), record)) return false;
        for (auto& record : delta.announcements) {
            reader.Fixed(record.publicKey); reader.Fixed(record.ticketHash); reader.Fixed(record.signature);
        }
        for (auto& record : delta.tickets) if (!work_election::DecodeTicket(reader.Record(), record)) return false;
        if (finalized) {
            Finalization record;
            reader.Fixed(record.seed); record.missingMask = reader.Byte();
            const auto count = reader.Byte();
            if (!count || count > 5 || record.missingMask >= (1u << count)) return false;
            record.values.resize(count);
            for (auto& value : record.values) reader.Fixed(value);
            const auto members = reader.Byte();
            if ((version < 3 && !members) || members > 5) return false;
            record.nextCommittee.resize(members);
            for (auto& pk : record.nextCommittee) reader.Fixed(pk);
            delta.finalization = std::move(record);
        }
        if (reader.offset != bytes.size()) return false;
        result = std::move(delta);
        return true;
    } catch (...) { return false; }
}

} // namespace chain::work_consensus
