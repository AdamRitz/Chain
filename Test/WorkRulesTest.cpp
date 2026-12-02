#include "../Consensus/WorkRules.h"

#include <iostream>
#include <tuple>

namespace {
namespace rules = chain::work_consensus;
namespace legacy = chain::vdf_consensus;
namespace election = chain::work_election;

void Require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<class Fn> void Reject(Fn fn, const char* message) {
    bool rejected = false;
    try { fn(); } catch (const std::invalid_argument&) { rejected = true; }
    Require(rejected, message);
}

struct Fixture {
    legacy::Config config;
    std::array<election::SecretKey, 5> keys{};
    election::Digest chainId{}, anchor{};
    Fixture() {
        config.enabled = config.producerRotation = config.workElection = true;
        config.epochBlocks = 160; config.consecutiveBlocks = 32;
        config.slotMs = 200; config.startTimeMs = 200000;
        config.producerTimeoutSlots = 2; config.futureSlots = 1;
        chainId[0] = 71; anchor[0] = 31;
        for (std::size_t i = 0; i < keys.size(); ++i) {
            std::array<std::uint8_t, crypto_sign_SEEDBYTES> seed{}; seed.fill(static_cast<std::uint8_t>(i + 1));
            election::PublicKey pk{};
            Require(crypto_sign_seed_keypair(pk.data(), keys[i].data(), seed.data()) == 0, "Key generation failed");
            config.bootstrapProducers.push_back(pk);
        }
    }
    rules::State Initial(std::uint64_t epoch = 0) const {
        return rules::Initialize(config, chainId, epoch, 1000, anchor, config.bootstrapProducers, 999);
    }
};

const election::AnchorLookup noHistory = [](std::uint64_t, election::Digest&) { return false; };

legacy::Config TwoStageConfig(const Fixture& f) {
    auto config = f.config;
    config.workElectionVersion = 2;
    config.workProofVersion = 2;
    config.workGroupSize = 16;
    config.commitStartSlot = 40;
    config.commitEndSlot = 50;
    config.revealEndSlot = 60;
    config.ticketEndSlot = 80;
    return config;
}

void TestTwoStageCollection(const Fixture& f) {
    const auto config = TwoStageConfig(f);
    const auto encoded = legacy::EncodeConfig(config);
    Require(encoded.size() == legacy::EncodeConfig(f.config).size() + 40 &&
        legacy::detail::Read64(encoded.data()) == 5, "Two-stage genesis is not version five");
    const auto extension = 176 + config.bootstrapProducers.size() * 32;
    Require(legacy::detail::Read64(encoded.data() + extension) == 2 &&
        legacy::detail::Read64(encoded.data() + extension + 8) == 100 &&
        legacy::detail::Read64(encoded.data() + extension + 16) == 120 &&
        legacy::detail::Read64(encoded.data() + extension + 24) == 5 &&
        legacy::detail::Read64(encoded.data() + extension + 32) == 15,
        "Two-stage parameters were not committed to genesis");
    for (std::size_t field = 0; field < 4; ++field) {
        auto changed = config;
        if (field == 0) ++changed.firstProofEndSlot;
        if (field == 1) ++changed.secondTicketEndSlot;
        if (field == 2) ++changed.firstTicketPercent;
        if (field == 3) ++changed.secondTicketPercent;
        Require(legacy::EncodeConfig(changed) != encoded, "Changed two-stage parameter did not change genesis");
    }
    auto invalid = config; invalid.firstProofEndSlot = invalid.ticketEndSlot;
    Reject([&] { legacy::ValidateConfig(invalid); }, "Zero first verification duration accepted");
    invalid = config; invalid.secondTicketEndSlot = invalid.proofEndSlot;
    Reject([&] { legacy::ValidateConfig(invalid); }, "Zero second verification duration accepted");
    invalid = config; invalid.secondTicketPercent = invalid.firstTicketPercent;
    Reject([&] { legacy::ValidateConfig(invalid); }, "Nonexpanding score range accepted");

    auto state = rules::ForSlot(f.Initial(65), 1060, config);
    for (const auto& [offset, collection, verification] :
        std::vector<std::tuple<std::uint64_t, std::uint8_t, std::uint8_t>>{
            {59, 0, 0}, {60, 1, 0}, {79, 1, 0}, {80, 0, 1}, {99, 0, 1},
            {100, 2, 0}, {119, 2, 0}, {120, 0, 2}, {139, 0, 2}, {140, 0, 0}}) {
        Require(rules::CollectionStage(state, 1000 + offset, config) == collection &&
            rules::VerificationStage(state, 1000 + offset, config) == verification,
            "Two-stage collection or verification boundary changed");
    }
    const auto context = rules::TicketContextFor(state, config);
    election::PublicKey first{}, second{};
    election::SecretKey firstKey{}, secondKey{};
    for (std::uint32_t i = 1; i < 100000 && (first == election::PublicKey{} || second == election::PublicKey{}); ++i) {
        std::array<std::uint8_t, crypto_sign_SEEDBYTES> seed{}; legacy::detail::Write32(seed.data(), i);
        election::PublicKey key{}; election::SecretKey secret{};
        Require(crypto_sign_seed_keypair(key.data(), secret.data(), seed.data()) == 0, "Score test key generation failed");
        Require(rules::ScoreAllowed(context, key, 100) && !rules::ScoreAllowed(context, key, 0),
            "Score percentage endpoints changed");
        if (rules::ScoreAllowed(context, key, 5)) { first = key; firstKey = secret; }
        else if (rules::ScoreAllowed(context, key, 15)) { second = key; secondKey = secret; }
    }
    Require(first != election::PublicKey{} && second != election::PublicKey{}, "Test score ranges could not be populated");
    rules::Delta announce; announce.version = 2;
    election::Digest ticketHash{}; ticketHash[0] = 7;
    announce.announcements.push_back({first, ticketHash});
    auto signingHash = rules::AnnouncementSigningHash(context, announce.announcements[0]);
    Require(crypto_sign_detached(announce.announcements[0].signature.data(), nullptr,
        signingHash.data(), signingHash.size(), firstKey.data()) == 0, "First announcement signing failed");
    Require(rules::VerifyAnnouncement(context, announce.announcements[0]), "Valid announcement signature rejected");
    auto laterContext = context; ++laterContext.targetEpoch;
    Require(!rules::VerifyAnnouncement(laterContext, announce.announcements[0]), "Announcement replayed into a later election");
    auto otherContext = context; otherContext.randomSeed[0] ^= 1;
    Require(!rules::VerifyAnnouncement(otherContext, announce.announcements[0]), "Announcement replayed with another random seed");
    otherContext = context; otherContext.chainId[0] ^= 1;
    Require(!rules::VerifyAnnouncement(otherContext, announce.announcements[0]), "Announcement replayed into another chain");
    auto forged = announce; forged.announcements[0].ticketHash[0] ^= 1;
    Reject([&] { (void)rules::ValidateDelta(state, forged, 1060, noHistory, config); }, "Announcement with replaced signed hash accepted");
    forged = announce; forged.announcements[0].signature[0] ^= 1;
    Reject([&] { (void)rules::ValidateDelta(state, forged, 1060, noHistory, config); }, "Forged announcement signature accepted");
    auto collected = rules::ValidateDelta(state, announce, 1060, noHistory, config);
    Require(rules::AnnouncementCount(collected) == 1 && !rules::FindAnnouncement(state, first) &&
        rules::FindAnnouncement(collected, first)->stage == 1, "Collection modified its parent snapshot");
    rules::Delta empty; empty.version = 2;
    const auto unchanged = rules::ValidateDelta(collected, empty, 1061, noHistory, config);
    Require(unchanged.announcements == collected.announcements, "Empty block copied all announcements");
    Reject([&] { (void)rules::ValidateDelta(collected, announce, 1061, noHistory, config); }, "Duplicate announcement accepted");
    Reject([&] { (void)rules::ValidateDelta(state, announce, 1080, noHistory, config); }, "Late first-stage announcement accepted");
    announce.announcements[0].publicKey = second;
    signingHash = rules::AnnouncementSigningHash(context, announce.announcements[0]);
    Require(crypto_sign_detached(announce.announcements[0].signature.data(), nullptr,
        signingHash.data(), signingHash.size(), secondKey.data()) == 0, "Second announcement signing failed");
    Reject([&] { (void)rules::ValidateDelta(state, announce, 1060, noHistory, config); }, "First stage accepted score above five percent");
    const auto secondCollected = rules::ValidateDelta(collected, announce, 1100, noHistory, config);
    Require(rules::AnnouncementCount(secondCollected) == 2 && rules::FindAnnouncement(secondCollected, second)->stage == 2,
        "Second stage discarded first-stage announcements");
    Require(rules::AnnouncementCount(collected) == 1, "Second collection changed its parent snapshot");
    rules::Delta decoded;
    Require(rules::DecodeDelta(rules::EncodeDelta(announce), decoded) && decoded == announce,
        "Two-stage announcement codec failed");
    Require(!rules::VerifyDeltaProofs({}, config) && rules::VerifyDeltaProofs(empty, config),
        "Delta version is not bound to election version");
    Reject([&] { (void)rules::ValidateDelta(state, {}, 1060, noHistory, config); }, "Legacy delta entered two-stage chain");

    auto partial = state;
    for (std::size_t i = 0; i < 4; ++i) {
        election::Ticket ticket; ticket.publicKey = f.config.bootstrapProducers[i];
        partial.pool.push_back(std::make_shared<const election::Ticket>(ticket));
    }
    Require(!rules::CanFinalize(partial, 1080, config) &&
        rules::ExpectedFinalization(partial, 1140, config).nextCommittee == state.committee,
        "Incomplete election replaced the five-member committee");
    election::Ticket fifth; fifth.publicKey = f.config.bootstrapProducers[4];
    partial.pool.push_back(std::make_shared<const election::Ticket>(fifth));
    partial.firstStageComplete = true;
    Require(!rules::CanFinalize(partial, 1080, config) && !rules::CanFinalize(partial, 1099, config) &&
        rules::CanFinalize(partial, 1100, config), "First-stage election did not wait for its verification deadline");
    rules::Delta final; final.version = 2; final.finalization = rules::ExpectedFinalization(partial, 1100, config);
    const auto frozen = rules::ValidateDelta(partial, final, 1100, noHistory, config);
    Require(frozen.frozen && !rules::CollectionStage(frozen, 1100, config), "Confirmed committee continued collecting tickets");
    Require(!rules::CollectionStage(partial, 1100, config) && !rules::VerificationStage(partial, 1125, config),
        "Completed first stage entered a second stage after skipped slots");
    const auto skipped = rules::ValidateDelta(partial, final, 1125, noHistory, config);
    Require(skipped.frozen, "First-stage result was lost when the next block skipped past the second collection");
    partial.firstStageComplete = false;
    Require(!rules::CanFinalize(partial, 1121, config) && rules::CanFinalize(partial, 1140, config),
        "Five second-stage tickets finalized before the second verification deadline");
}

void TestConfigurationAndCodec(const Fixture& f) {
    auto old = f.config; old.workElection = false;
    const auto bytes = legacy::EncodeConfig(old);
    Require(bytes.size() == 96 && legacy::detail::Read64(bytes.data()) == 3, "Legacy turn genesis changed");
    old.workIterations += 17; old.workGroups = 1; old.bootstrapProducers.clear();
    Require(legacy::EncodeConfig(old) == bytes, "Disabled Work fields changed legacy genesis bytes");
    Require(legacy::detail::Read64(legacy::EncodeConfig(f.config).data()) == 4, "Work genesis version missing");
    auto grouped = f.config; grouped.workProofVersion = 2;
    const auto groupedBytes = legacy::EncodeConfig(grouped);
    Require(groupedBytes.size() == legacy::EncodeConfig(f.config).size() &&
        legacy::detail::Read64(groupedBytes.data() + 96) == 2 &&
        groupedBytes != legacy::EncodeConfig(f.config), "Aggregate proof version is not bound to genesis");
    for (const auto size : {1ULL, 7ULL, 16ULL, 32ULL, 64ULL}) {
        grouped.workGroupSize = size;
        legacy::ValidateConfig(grouped);
        const auto configured = legacy::EncodeConfig(grouped);
        Require(configured.size() == groupedBytes.size() &&
            legacy::detail::Read64(configured.data() + 112) == grouped.workGroups &&
            legacy::detail::Read64(configured.data() + 120) == size && configured != groupedBytes,
            "Group length is not written into genesis parameters");
    }
    grouped.workGroupSize = 32; grouped.workGroups = 3;
    const auto threeGroups = legacy::EncodeConfig(grouped);
    Require(legacy::detail::Read64(threeGroups.data() + 112) == 3 &&
        threeGroups != groupedBytes, "Sampled group count is not written into genesis parameters");
    for (const auto size : std::array<std::uint64_t, 3>{0, 65, std::numeric_limits<std::uint64_t>::max()}) {
        auto invalid = grouped; invalid.workGroupSize = size;
        Reject([&] { legacy::ValidateConfig(invalid); }, "Invalid group length accepted");
    }
    for (const auto count : std::array<std::uint64_t, 3>{0, 33, std::numeric_limits<std::uint64_t>::max()}) {
        auto invalid = grouped; invalid.workGroups = count;
        Reject([&] { legacy::ValidateConfig(invalid); }, "Invalid sampled group count accepted");
    }
    grouped.workGroups = 4; grouped.workGroupSize = 64;
    legacy::ValidateConfig(grouped);
    grouped.workGroups = 5;
    Reject([&] { legacy::ValidateConfig(grouped); }, "More than 256 sampled rounds accepted");
    grouped = f.config; grouped.workProofVersion = 3;
    Reject([&] { legacy::ValidateConfig(grouped); }, "Unknown Work proof version accepted");
    auto changed = f.config; changed.bootstrapProducers[0][0] ^= 1;
    Require(legacy::EncodeConfig(changed) != legacy::EncodeConfig(f.config), "Bootstrap identity not committed by genesis");
    changed = f.config; changed.workGroups = 32; changed.workGroupSize = 64;
    Reject([&] { legacy::ValidateConfig(changed); }, "Unbounded Work proof count accepted");

    legacy::Extension extension;
    extension.slot = 1000; extension.producer = f.config.bootstrapProducers[0];
    extension.turn = legacy::ProducerTurn{0, 1}; extension.work = rules::EncodeDelta({});
    legacy::Extension decoded;
    const auto encoded = legacy::Encode(extension);
    Require(legacy::Parse(encoded, decoded) && decoded == extension, "Work extension roundtrip failed");
    rules::Delta delta;
    Require(rules::DecodeDelta(*decoded.work, delta) && delta == rules::Delta{}, "Empty Work delta roundtrip failed");
    auto trailing = *decoded.work; trailing.push_back(0);
    Require(!rules::DecodeDelta(trailing, delta), "Work delta trailing data accepted");
    auto bad = encoded; bad[50] = 1;
    Require(!legacy::Parse(bad, decoded), "Work block accepted legacy candidate count");
    extension.work.reset();
    const auto oldExtension = legacy::Encode(extension);
    Require(legacy::Parse(oldExtension, decoded) && decoded == extension, "Legacy turn extension no longer decodes");
    Require(rules::VerifyDeltaProofs({}, f.config), "Empty block proof preparation failed");
    rules::Delta duplicateWork;
    election::Ticket repeated;
    repeated.context.iterations = f.config.workIterations;
    repeated.context.groups = static_cast<std::uint32_t>(f.config.workGroups);
    repeated.context.groupSize = static_cast<std::uint32_t>(f.config.workGroupSize);
    repeated.context.matureRounds = 2;
    repeated.works.resize(2);
    duplicateWork.tickets.push_back(repeated);
    Require(!rules::VerifyDeltaProofs(duplicateWork, f.config), "Repeated history round accepted by proof preparation");
    duplicateWork.tickets[0].context.iterations += 1;
    Require(!rules::VerifyDeltaProofs(duplicateWork, f.config), "Wrong Work iterations accepted by proof preparation");
}

void TestBeaconAndFinalization(const Fixture& f) {
    auto state = f.Initial(2);
    const auto context = rules::BeaconContextFor(state);
    election::Digest first{}, second{}; first[0] = 23; second[0] = 29;
    rules::Delta commits;
    commits.commits = {election::CreateCommit(context, f.keys[0], first), election::CreateCommit(context, f.keys[1], second)};
    Reject([&] { (void)rules::ValidateDelta(state, commits, 1079, noHistory, f.config); }, "Early commitment accepted");
    auto committed = rules::ValidateDelta(state, commits, 1080, noHistory, f.config);
    Reject([&] { (void)rules::ValidateDelta(committed, commits, 1081, noHistory, f.config); }, "Duplicate commitment accepted");
    Reject([&] { (void)rules::ValidateDelta(state, commits, 1090, noHistory, f.config); }, "Late commitment accepted");
    rules::Delta reveals;
    reveals.reveals = {election::CreateReveal(context, f.keys[0], first)};
    Reject([&] { (void)rules::ValidateDelta(committed, reveals, 1089, noHistory, f.config); }, "Early reveal accepted");
    auto revealed = rules::ValidateDelta(committed, reveals, 1090, noHistory, f.config);
    Reject([&] { (void)rules::ValidateDelta(revealed, reveals, 1091, noHistory, f.config); }, "Duplicate reveal accepted");
    Reject([&] { (void)rules::ValidateDelta(committed, reveals, 1100, noHistory, f.config); }, "Late reveal changed seed");
    auto otherBranch = committed; otherBranch.anchor[0] ^= 1;
    Reject([&] { (void)rules::ValidateDelta(otherBranch, reveals, 1090, noHistory, f.config); }, "Reveal replayed across round anchor");
    const auto seeded = rules::ForSlot(revealed, 1100, f.config);
    Require(seeded.seedReady && seeded.missingMask == 30, "Accepted reveal incorrectly marked missing");
    Require(rules::TicketContextFor(seeded, f.config).matureRounds == 1, "Latest unfinished Work was sampled");
    Require(rules::ForSlot(revealed, 1120, f.config).seed == seeded.seed, "Seed changed with receive time");
    Reject([&] { (void)rules::ValidateDelta(seeded, {}, 1140, noHistory, f.config); }, "Election result silently omitted");
    rules::Delta final;
    final.finalization = rules::ExpectedFinalization(seeded, 1140, f.config);
    Require(final.finalization->values[0] == first && final.finalization->nextCommittee == f.config.bootstrapProducers,
        "Election result lost reveal or empty-pool committee");
    auto forged = final; forged.finalization->values[0] = {}; forged.finalization->missingMask |= 1;
    Reject([&] { (void)rules::ValidateDelta(seeded, forged, 1140, noHistory, f.config); }, "Producer erased accepted reveal");
    const auto frozen = rules::ValidateDelta(seeded, final, 1140, noHistory, f.config);
    Require(frozen.frozen && frozen.nextCommittee == f.config.bootstrapProducers, "Fallback committee changed");
    Reject([&] { (void)rules::ValidateDelta(frozen, final, 1141, noHistory, f.config); }, "Election finalized twice");
    rules::Delta decoded;
    Require(rules::DecodeDelta(rules::EncodeDelta(final), decoded) && decoded == final, "Final election codec failed");

    auto bootstrap = rules::ForSlot(f.Initial(), 1100, f.config);
    rules::Delta emptyWorkTicket;
    election::Ticket ticket; ticket.context = rules::TicketContextFor(bootstrap, f.config);
    ticket.publicKey = f.config.bootstrapProducers[2];
    election::SignTicket(ticket, f.keys[2]); emptyWorkTicket.tickets.push_back(ticket);
    Reject([&] { (void)rules::ValidateDelta(bootstrap, emptyWorkTicket, 1100, noHistory, f.config); }, "Identity without historical Work entered bootstrap election");
}

void TestTwoStageReplacement(const Fixture& f) {
    auto config = TwoStageConfig(f);
    config.workProofVersion = 1; config.workIterations = 4096;
    config.firstTicketPercent = 99; config.secondTicketPercent = 100;
    auto state = rules::ForSlot(f.Initial(2), 1060, config);
    const auto context = rules::TicketContextFor(state, config);
    election::Digest anchor{}; anchor[0] = 61;
    const election::AnchorLookup history = [&](std::uint64_t round, election::Digest& output) {
        if (round) return false;
        output = anchor; return true;
    };
    std::vector<std::pair<election::Ticket, election::SecretKey>> candidates;
    for (std::uint32_t i = 100; candidates.size() < 6 && i < 1000; ++i) {
        std::array<std::uint8_t, crypto_sign_SEEDBYTES> seed{}; legacy::detail::Write32(seed.data(), i);
        election::PublicKey publicKey{}; election::SecretKey secretKey{};
        Require(crypto_sign_seed_keypair(publicKey.data(), secretKey.data(), seed.data()) == 0,
            "Replacement fixture key generation failed");
        if (!rules::ScoreAllowed(context, publicKey, config.firstTicketPercent)) continue;
        const auto work = election::CreateWork(context.chainId, publicKey, 0, anchor, {}, context.iterations);
        candidates.emplace_back(election::CreateTicket(context, secretKey,
            [&](std::uint64_t round, election::Work& output) {
                if (round) return false;
                output = work; return true;
            }), secretKey);
    }
    Require(candidates.size() == 6, "Replacement fixture could not fill score range");
    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return rules::TicketLess(a.first, b.first); });
    rules::Delta announcements; announcements.version = 2;
    for (const auto& [ticket, key] : candidates) announcements.announcements.push_back(rules::MakeAnnouncement(ticket, key));
    state = rules::ValidateDelta(state, announcements, 1060, history, config);
    rules::Delta selected; selected.version = 2;
    for (std::size_t i = 1; i < candidates.size(); ++i) selected.tickets.push_back(candidates[i].first);
    state = rules::ValidateDelta(state, selected, 1080, history, config);
    Require(state.pool.size() == 5 && state.firstStageComplete && !state.frozen,
        "First five tickets froze election before verification ended");
    rules::Delta better; better.version = 2; better.tickets.push_back(candidates.front().first);
    state = rules::ValidateDelta(state, better, 1081, history, config);
    Require(state.pool.size() == 5 && state.pool.front()->publicKey == candidates.front().first.publicKey &&
        state.pool.back()->publicKey == candidates[4].first.publicKey,
        "Smaller verified ticket did not replace the largest selected score");
    rules::Delta worse; worse.version = 2; worse.tickets.push_back(candidates.back().first);
    Reject([&] { (void)rules::ValidateDelta(state, worse, 1082, history, config); }, "Larger replacement displaced a smaller ticket");
    rules::Delta final; final.version = 2; final.finalization = rules::ExpectedFinalization(state, 1100, config);
    const auto frozen = rules::ValidateDelta(state, final, 1100, history, config);
    Require(frozen.frozen && frozen.nextCommittee.front() == candidates.front().first.publicKey,
        "Finalization did not retain the corrected first-stage selection");
}

void TestAggregateTicket(const Fixture& f) {
    auto config = f.config;
    config.workProofVersion = 2;
    config.workIterations = 4096;
    auto state = rules::ForSlot(f.Initial(9), 1100, config);
    auto context = rules::TicketContextFor(state, config);
    Require(context.proofVersion == 2 && context.matureRounds == 8,
        "Consensus lost aggregate proof configuration");
    chain::work_batch_vdf::Engine engine({context.chainId, config.bootstrapProducers[0], context.iterations});
    std::array<chain::work_batch_vdf::Record, 8> records{};
    election::Group group;
    for (std::uint64_t round = 0; round < 8; ++round) {
        auto& record = records[round];
        record.input.round = round;
        record.input.anchor[0] = static_cast<std::uint8_t>(round + 1);
        if (round) record.input.previousOutput = records[round - 1].output;
        record = engine.Eval(record.input);
        group.anchors[round] = record.input.anchor;
        group.outputs[round] = record.output;
    }
    group.proof = engine.ProveGroup(0, records);
    const election::GroupLookup groups = [&](std::uint64_t index, election::Group& result) {
        if (index) return false;
        result = group; return true;
    };
    const election::AnchorLookup history = [&](std::uint64_t round, election::Digest& result) {
        if (round >= 8) return false;
        result = group.anchors[round]; return true;
    };
    rules::Delta delta;
    delta.tickets.push_back(election::CreateTicket(context, f.keys[0], {}, groups));
    Require(rules::VerifyDeltaProofs(delta, config), "Aggregate block proof verification failed");
    const auto accepted = rules::ValidateDelta(state, delta, 1100, history, config);
    Require(accepted.pool.size() == 1, "Aggregate ticket did not enter the election");
    Require(rules::ExpectedFinalization(accepted, 1140, config).nextCommittee ==
        std::vector<election::PublicKey>{config.bootstrapProducers[0]}, "Aggregate ticket did not elect its producer");
    rules::Delta decoded;
    Require(rules::DecodeDelta(rules::EncodeDelta(delta), decoded) && decoded == delta,
        "Aggregate block ticket encoding changed");
    const election::AnchorLookup changedHistory = [&](std::uint64_t round, election::Digest& result) {
        if (!history(round, result)) return false;
        result[0] ^= 1; return true;
    };
    Reject([&] { (void)rules::ValidateDelta(state, delta, 1100, changedHistory, config); },
        "Cached aggregate proof bypassed historical branch checks");
    auto bad = delta;
    bad.tickets[0].groups[0].proof[0] ^= 1;
    election::SignTicket(bad.tickets[0], f.keys[0]);
    Require(!rules::VerifyDeltaProofs(bad, config), "Forged aggregate proof entered block preparation");
    Require(!rules::VerifyDeltaProofs(delta, f.config), "Aggregate proof entered a legacy Work chain");

    auto twoStage = TwoStageConfig(f);
    twoStage.workIterations = config.workIterations;
    twoStage.workGroupSize = config.workGroupSize;
    // Permit every score in stage two to reuse this fixed, valid VDF fixture.
    twoStage.firstTicketPercent = 99; twoStage.secondTicketPercent = 100;
    auto collecting = rules::ForSlot(f.Initial(9), 1100, twoStage);
    auto twoStageDelta = delta; twoStageDelta.version = 2;
    rules::Delta announcement; announcement.version = 2;
    announcement.announcements.push_back(rules::MakeAnnouncement(delta.tickets[0], f.keys[0]));
    collecting = rules::ValidateDelta(collecting, announcement, 1100, history, twoStage);
    Reject([&] { (void)rules::ValidateDelta(collecting, twoStageDelta, 1119, history, twoStage); },
        "Full proof entered the second collection stage");
    const auto secondAccepted = rules::ValidateDelta(collecting, twoStageDelta, 1120, history, twoStage);
    Require(secondAccepted.pool.size() == 1, "Announced ticket did not enter second verification");
    Require(rules::ExpectedFinalization(secondAccepted, 1140, twoStage).nextCommittee == twoStage.bootstrapProducers,
        "One valid ticket replaced the full existing committee");
    auto missing = rules::ForSlot(f.Initial(9), 1120, twoStage);
    Reject([&] { (void)rules::ValidateDelta(missing, twoStageDelta, 1120, history, twoStage); },
        "Unannounced ticket entered verification");
    auto wrongHash = announcement; wrongHash.announcements[0].ticketHash[0] ^= 1;
    const auto changedDigest = rules::AnnouncementSigningHash(delta.tickets[0].context, wrongHash.announcements[0]);
    Require(crypto_sign_detached(wrongHash.announcements[0].signature.data(), nullptr,
        changedDigest.data(), changedDigest.size(), f.keys[0].data()) == 0,
        "Different ticket hash signing failed");
    missing = rules::ValidateDelta(missing, wrongHash, 1100, history, twoStage);
    Reject([&] { (void)rules::ValidateDelta(missing, twoStageDelta, 1120, history, twoStage); },
        "Ticket changed after collection cutoff");
}

void TestScheduling(const Fixture& f) {
    auto state = f.Initial();
    auto schedule = rules::Preview(state, 4000, f.config);
    Require(schedule && schedule->producer == f.config.bootstrapProducers[0], "Delayed initial startup removed bootstrap owner");
    const auto initialReplacement = rules::Preview(state, 1002, f.config);
    Require(initialReplacement && initialReplacement->producer == f.config.bootstrapProducers[1] &&
        initialReplacement->turn == legacy::ProducerTurn{1, 1} && initialReplacement->disqualifiedMask == 0,
        "Offline first bootstrap member prevented chain startup");
    const auto delayedReplacement = rules::Preview(state, 4002, f.config);
    Require(delayedReplacement && delayedReplacement->producer == f.config.bootstrapProducers[1] &&
        delayedReplacement->disqualifiedMask == 0, "Delayed startup changed the deterministic initial schedule");
    for (std::uint64_t index = 0; index < 160; ++index) {
        const auto slot = 1000 + index;
        schedule = rules::Preview(state, slot, f.config);
        Require(schedule && schedule->producer == f.config.bootstrapProducers[index / 32], "Consecutive producer schedule differs");
        rules::Delta delta;
        if (index == 140) delta.finalization = rules::ExpectedFinalization(state, slot, f.config);
        state = rules::Advance(state, delta, slot, schedule->producer, schedule->turn, noHistory, f.config);
    }
    Require(state.blocksProduced == 160 && state.frozen && !rules::Preview(state, 1160, f.config), "Finished round continued producing");
    auto next = rules::ForNextEpoch(state, 1160, f.anchor, f.config);
    Require(next.epoch == 1 && next.blocksProduced == 0 && next.startSlot == 1160, "Next round did not reset its deadlines");
    Require(rules::Preview(next, 1160, f.config)->producer == f.config.bootstrapProducers[0], "Next round did not restart schedule");

    state = f.Initial();
    auto first = rules::Preview(state, 1000, f.config);
    state = rules::Advance(state, {}, 1000, first->producer, first->turn, noHistory, f.config);
    auto timeout = rules::Preview(state, 1003, f.config);
    Require(timeout && timeout->producer == f.config.bootstrapProducers[1] && timeout->turn.blocks == 2 && timeout->disqualifiedMask == 1,
        "Two empty slots did not transfer remaining allocation");
    auto outsider = f.config.bootstrapProducers[1]; outsider[0] ^= 1;
    Reject([&] { (void)rules::Advance(state, {}, 1003, outsider, timeout->turn, noHistory, f.config); }, "Outside identity produced after timeout");
    state = rules::Advance(state, {}, 1003, timeout->producer, timeout->turn, noHistory, f.config);
    Require(state.disqualifiedMask == 1, "Timed-out member was not retained in round state");
    Require(!rules::Preview(state, 1012, f.config), "All-timed-out committee recovered before recovery gap");
    const auto recovered = rules::Preview(state, 1023, f.config);
    Require(recovered && recovered->disqualifiedMask == 0 &&
        std::find(f.config.bootstrapProducers.begin(), f.config.bootstrapProducers.end(), recovered->producer) != f.config.bootstrapProducers.end(),
        "Recovery failed or admitted outside identity");
}

void TestFixedSlots(const Fixture& f) {
    struct Restore {
        rules::FixedScheduleActivation activation=rules::fixedSchedule;
        std::uint64_t deferred=rules::deferredStartEpoch;
        ~Restore(){rules::fixedSchedule=activation;rules::deferredStartEpoch=deferred;}
    } restore;
    auto config=TwoStageConfig(f);
    config.workIterations=3000000;config.workGroups=4;config.workGroupSize=16;
    const auto genesis=legacy::EncodeConfig(config);
    rules::fixedSchedule={65,20000};rules::deferredStartEpoch=66;
    Require(legacy::EncodeConfig(config)==genesis,"Activation changed genesis or saved Work parameters");
    Require(rules::FixedActivationHeight(config)==10402&&
        rules::FixedEpoch(10401,30000,config)==64&&rules::FixedEpoch(10402,20160,config)==66,
        "Fixed schedule changed historical height mapping or required 160 actual blocks");
    Reject([&]{(void)rules::FixedEpoch(10402,19999,config);},"Fixed block preceded activation slot");

    auto old=rules::Initialize(config,f.chainId,64,1000,f.anchor,config.bootstrapProducers,999);
    const auto oldSchedule=rules::Preview(old,1003,config);
    Require(oldSchedule&&oldSchedule->producer==config.bootstrapProducers[1],"Legacy timeout replay changed");
    old.frozen=true;old.nextCommittee=old.committee;old.blocksProduced=160;old.lastSlot=1159;
    auto first=rules::ForFixedSlot(old,20032,f.anchor,config);
    Require(first.epoch==65&&first.startSlot==20000&&first.blocksProduced==0,
        "Activation did not retain the previous committee and saved history");
    for(std::uint64_t offset=0;offset<160;++offset) {
        const auto scheduled=rules::Preview(first,20000+offset,config);
        Require(scheduled&&scheduled->producer==config.bootstrapProducers[offset/32]&&
            scheduled->turn==legacy::ProducerTurn{offset/32,offset%32+1}&&scheduled->disqualifiedMask==0,
            "Fixed slot owner depends on missed blocks or timeout count");
    }
    auto firstB=rules::Preview(first,20032,config);
    rules::Delta empty;empty.version=2;
    auto accepted=rules::Advance(first,empty,20032,firstB->producer,firstB->turn,noHistory,config);
    Require(accepted.blocksProduced==1&&accepted.lastSlot==20032,"Skipped A slots created synthetic blocks");
    Require(!rules::Preview(accepted,20032,config),"Fixed schedule allowed two blocks at the same slot on one branch");
    auto previous=first;previous.lastSlot=20020;previous.blocksProduced=160;previous.disqualifiedMask=31;
    previous.turn={999,32};
    const auto otherParent=rules::Preview(previous,20033,config);
    const auto sameTime=rules::Preview(accepted,20033,config);
    Require(otherParent&&sameTime&&otherParent->producer==sameTime->producer&&otherParent->turn==sameTime->turn,
        "Different parent heights assigned different owners at the same fixed slot");
    Reject([&]{(void)rules::Advance(accepted,empty,20033,config.bootstrapProducers[0],sameTime->turn,noHistory,config);},
        "Previous owner produced during the following member's fixed window");

    election::Digest secret{};secret[0]=99;
    rules::Delta commit;commit.version=2;
    commit.commits.push_back(election::CreateCommit(rules::BeaconContextFor(accepted),f.keys[1],secret));
    auto schedule=rules::Preview(accepted,20040,config);
    accepted=rules::Advance(accepted,commit,20040,schedule->producer,schedule->turn,noHistory,config);
    rules::Delta reveal;reveal.version=2;
    reveal.reveals.push_back(election::CreateReveal(rules::BeaconContextFor(accepted),f.keys[1],secret));
    schedule=rules::Preview(accepted,20050,config);
    accepted=rules::Advance(accepted,reveal,20050,schedule->producer,schedule->turn,noHistory,config);
    const auto closed=rules::CloseFixedRound(accepted,config);
    Require(closed.frozen&&closed.seedReady&&closed.reveals==accepted.reveals&&closed.blocksProduced==3&&
        closed.missingMask==29,"Closing a sparse round changed committed reveals or fabricated blocks");
    const auto next=rules::ForFixedSlot(accepted,20160,f.anchor,config);
    Require(next.epoch==66&&next.electionVersion==3&&next.startSlot==20160&&next.committee==first.committee,
        "Sparse round did not advance at its fixed boundary or lost the deferred upgrade");
    Require(!rules::Preview(accepted,20160,config),"A previous round authorized the next round slot");
    const auto farEpoch=1000065ULL;
    const auto far=rules::ForFixedSlot(accepted,rules::FixedEpochStartSlot(farEpoch,config)+96,f.anchor,config,false);
    Require(far.epoch==farEpoch&&far.blocksProduced==0&&far.lastSlot==accepted.lastSlot&&
        rules::Preview(far,far.startSlot+96,config)->producer==config.bootstrapProducers[3],
        "Long downtime required synthetic blocks or moved the fixed window");

    using SlotHash=std::pair<std::uint64_t,election::Digest>;
    const std::vector<SlotHash> missing;
    const std::vector<SlotHash> present{{20032,{}}};
    const auto emptyAnchor=rules::FixedRoundAnchor(f.chainId,65,missing,config);
    const auto presentAnchor=rules::FixedRoundAnchor(f.chainId,65,present,config);
    Require(emptyAnchor!=presentAnchor&&presentAnchor==rules::FixedRoundAnchor(f.chainId,65,present,config),
        "Empty slot and actual block have ambiguous Work inputs");
    const std::vector<SlotHash> moved{{20033,{}}};
    Require(presentAnchor!=rules::FixedRoundAnchor(f.chainId,65,moved,config),"Anchor omitted signed slot position");
    auto changed=present;changed[0].second[0]=1;
    Require(presentAnchor!=rules::FixedRoundAnchor(f.chainId,65,changed,config),"Reorganization retained the old Work anchor");
    Reject([&]{(void)rules::FixedRoundAnchor(f.chainId,65,std::vector<SlotHash>{{20032,{}},{20032,{}}},config);},
        "Duplicate slot accepted in round anchor");
    Reject([&]{(void)rules::FixedRoundAnchor(f.chainId,65,std::vector<SlotHash>{{20160,{}}},config);},
        "Different round's block accepted in anchor");
}
} // namespace

void TestDeferredElection(const Fixture& f) {
    auto config=TwoStageConfig(f);config.workElectionVersion=3;
    config.workIterations=4096;config.workGroups=1;config.workGroupSize=1;
    config.firstTicketPercent=99;config.secondTicketPercent=100;
    auto state=rules::Initialize(config,f.chainId,2,1000,f.anchor,config.bootstrapProducers,999);
    state=rules::ForSlot(state,1100,config);
    const auto context=rules::TicketContextFor(state,config);
    Require(context.targetEpoch==4&&rules::BeaconContextFor(state).targetEpoch==4,"Election does not target i+2");
    election::Digest anchor{};anchor[0]=41;
    const election::AnchorLookup lookup=[&](std::uint64_t round,election::Digest& out){out=anchor;return round==0;};
    std::vector<std::pair<election::Ticket,election::SecretKey>> candidates;
    for(std::size_t i=0;i<6;++i) {
        std::array<std::uint8_t,32> seed{};seed.fill(static_cast<std::uint8_t>(31+i));
        election::PublicKey pk{};election::SecretKey sk{};
        crypto_sign_seed_keypair(pk.data(),sk.data(),seed.data());
        chain::work_batch_vdf::Engine engine({context.chainId,pk,context.iterations,1});
        const std::array<election::OutputRecord,1> records{engine.Eval({0,anchor,{}})};
        const auto group=election::CreateGroup(context.chainId,pk,0,records,context.iterations);
        candidates.emplace_back(election::CreateTicket(context,sk,{},[&](std::uint64_t index,election::Group& out){out=group;return index==0;}),sk);
    }
    std::sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b){return rules::TicketLess(a.first,b.first);});
    // A signed candidate can submit an invalid equation; it must never win.
    candidates.front().first.groups[0].proof[0]^=1;
    election::SignTicket(candidates.front().first,candidates.front().second);
    rules::Delta announcements;announcements.version=3;
    rules::Delta tickets;tickets.version=3;
    for(const auto& [ticket,key]:candidates){announcements.announcements.push_back(rules::MakeAnnouncement(ticket,key));tickets.tickets.push_back(ticket);}
    state=rules::ValidateDelta(state,announcements,1100,lookup,config);
    const auto before=rules::proofCache.Size();
    Require(rules::VerifyDeltaProofs(tickets,config),"Submitted data incorrectly required VDF mathematics");
    state=rules::ValidateDelta(state,tickets,1120,lookup,config);
    Require(rules::proofCache.Size()==before&&state.pool.size()==6,"Submission ran VDF checks or lost candidates");
    auto tampered=tickets;tampered.tickets[0].signature[0]^=1;
    Require(!rules::VerifyDeltaProofs(tampered,config),"Deferred submission accepted an invalid signature");
    const election::AnchorLookup wrong=[&](std::uint64_t round,election::Digest& out){if(!lookup(round,out))return false;out[0]^=1;return true;};
    auto collected=rules::ValidateDelta(rules::ForSlot(rules::Initialize(config,f.chainId,2,1000,f.anchor,config.bootstrapProducers,999),1100,config),announcements,1100,lookup,config);
    Reject([&]{(void)rules::ValidateDelta(collected,tickets,1120,wrong,config);},"Deferred proof accepted the wrong history");
    Reject([&]{(void)rules::ValidateDelta(collected,tickets,1140,lookup,config);},"Proof submission deadline moved");
    rules::Delta close;close.version=3;close.finalization=rules::ExpectedFinalization(state,1140,config);
    Require(close.finalization->nextCommittee.empty(),"Unverified candidates became the committee");
    rules::Delta decoded;Require(rules::DecodeDelta(rules::EncodeDelta(close),decoded)&&decoded==close,"Deferred close codec failed");
    auto frozen=rules::ValidateDelta(state,close,1140,lookup,config);
    frozen.blocksProduced=160;frozen.lastSlot=1159;
    auto following=rules::ForNextEpoch(frozen,1160,f.anchor,config);
    Require(following.committee==state.committee&&following.pendingElection,"Committee changed at i+1");
    const auto result=rules::deferredElections.Verify(following.pendingElection,rules::proofCache,rules::GetProofVerifier()).get();
    Require(result.checked==6&&result.members.size()==5&&result.members.front()==candidates[1].first.publicKey,
        "Invalid smaller ticket was elected or valid replacements were skipped");
    {
        const auto activation=rules::fixedSchedule;rules::fixedSchedule={2,1000};
        auto sparse=state;sparse.lastSlot=1120;sparse.blocksProduced=3;
        const auto nextFixed=rules::ForFixedSlot(sparse,1160,f.anchor,config,false);
        Require(nextFixed.epoch==3&&nextFixed.committee==state.committee&&nextFixed.pendingElection&&
            nextFixed.pendingElection->id==frozen.submittedElection->id,
            "Fixed boundary lost submitted proofs when the finalization slot was empty");
        const auto electedFixed=rules::ForFixedSlot(nextFixed,1320,f.anchor,config,false);
        Require(electedFixed.epoch==4&&electedFixed.committee==result.members,
            "Sparse fixed rounds did not activate the verified i+2 committee");
        const auto afterDowntime=rules::ForFixedSlot(nextFixed,1000+1000*160,f.anchor,config,false);
        Require(afterDowntime.epoch==1002&&afterDowntime.committee==result.members,
            "Empty-round fast-forward skipped an outstanding committee election");
        rules::fixedSchedule=activation;
    }
    following.frozen=true;following.blocksProduced=160;following.lastSlot=1319;
    following.submittedElection=rules::MakeDeferredElection(following);
    const auto active=rules::ForNextEpoch(following,1320,f.anchor,config);
    Require(active.committee==result.members,"Verified committee did not activate at i+2");
    const auto originalId=frozen.submittedElection->id;
    auto other=frozen;other.anchor[0]^=1;
    Require(rules::MakeDeferredElection(other)->id!=originalId,"Reorganization reused another branch election");
    other=frozen;other.pool={};
    Require(rules::ResolveDeferredCommittee(rules::MakeDeferredElection(other),state.committee)==state.committee,
        "Fewer than five valid candidates replaced the existing committee");
    rules::deferredStartEpoch=66;
    const auto old=TwoStageConfig(f);
    Require(rules::ElectionVersion(old,65)==2&&rules::ElectionVersion(old,66)==3,"Scheduled upgrade moved historical rules");
    rules::deferredStartEpoch=UINT64_MAX;
}

int main() {
    try {
        Require(sodium_init() >= 0, "Sodium initialization failed");
        const Fixture fixture;
        TestConfigurationAndCodec(fixture);
        TestTwoStageCollection(fixture);
        TestBeaconAndFinalization(fixture);
        TestTwoStageReplacement(fixture);
        TestAggregateTicket(fixture);
        TestDeferredElection(fixture);
        TestScheduling(fixture);
        TestFixedSlots(fixture);
        std::cout << "Work rules tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n'; return 1;
    }
}
