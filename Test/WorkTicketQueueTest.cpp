#include "../Network/WorkTicketQueue.h"

#include <iostream>
#include <numeric>
#include <random>

namespace {
namespace election = chain::work_election;
namespace queue = chain::work_queue;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

election::Ticket Ticket(std::uint32_t identity) {
    election::Ticket result;
    result.context.chainId[0] = 3;
    result.context.targetEpoch = 9;
    result.context.randomSeed[0] = 17;
    result.context.matureRounds = 32;
    for (std::size_t i = 0; i < sizeof(identity); ++i)
        result.publicKey[i] = static_cast<std::uint8_t>(identity >> (8 * i));
    return result;
}

queue::PendingTicket Pending(std::uint32_t identity, std::uint8_t score,
                              std::size_t bytes = 1, std::uint8_t hash = 0) {
    election::Digest digest{}; digest[0] = hash;
    queue::PendingTicket result(Ticket(identity), std::vector<std::uint8_t>(bytes), digest, identity);
    Require(result.score == election::DeriveScore(result.record.context, result.record.publicKey),
            "Pending score is not derived from ticket");
    // Explicit scores exercise ordering without finding hash collisions.
    result.score.fill(0); result.score[0] = score;
    return result;
}

void TestOrdering() {
    queue::TicketQueue pending;
    const auto context = Ticket(0).context;
    Require(!pending.Push(Pending(9, 7)), "Queue admitted ticket before context was set");
    Require(pending.Reset(context).empty(), "Empty reset returned records");
    Require(pending.Matches(context) && !pending.Closed(), "Reset did not open context");
    Require(pending.Push(Pending(9, 7)), "First push failed");
    Require(pending.Push(Pending(4, 3, 2, 2)), "Second push failed");
    Require(pending.Push(Pending(2, 3, 3, 3)), "Third push failed");
    Require(!pending.Push(Pending(2, 1, 4, 1)), "Second ticket from same public key admitted");
    Require(pending.Size() == 3 && pending.Bytes() == 6, "Queue accounting mismatch");
    Require(pending.Records().size() == 3 && pending.Records().front().source == 9,
            "Collection records unavailable before closing");
    Require(!pending.TakeBest(), "Verification started while collection was open");
    pending.Close();
    pending.Close();
    Require(pending.Closed() && pending.Records().front().source == 9,
            "Close did not sort in decreasing order");
    Require(!pending.Push(Pending(1, 0)), "Late ticket changed closed collection");
    const auto best = pending.TakeBest();
    Require(best && best->record.publicKey[0] == 2 && best->hash[0] == 3 && best->source == 2,
            "Equal score did not use public key");
    Require(pending.Bytes() == 3, "Taking best did not release bytes");
    Require(!pending.Push(Pending(2, 0)), "Taken identity was admitted again");
    Require(pending.TakeBest()->record.publicKey[0] == 4, "Score ordering failed");
    Require(pending.TakeBest()->record.publicKey[0] == 9, "Worst score was not last");
    Require(!pending.TakeBest() && pending.Size() == 0 && pending.Bytes() == 0, "Empty queue retained items");
}

void TestThousandCandidates() {
    constexpr std::size_t count = 1000;
    std::vector<election::Ticket> expected;
    std::vector<std::uint32_t> arrival(count);
    std::iota(arrival.begin(), arrival.end(), 1);
    for (auto identity : arrival) expected.push_back(Ticket(identity));
    std::sort(expected.begin(), expected.end(), queue::TicketLess);
    std::mt19937 random(20261129);
    std::shuffle(arrival.begin(), arrival.end(), random);
    queue::TicketQueue pending;
    pending.Reset(Ticket(0).context);
    for (auto identity : arrival) {
        Require(pending.Push(queue::PendingTicket(Ticket(identity), {1, 2, 3}, {}, identity)),
                "Thousand-candidate collection rejected a unique identity");
        Require(!pending.TakeBest(), "Collection performed verification before close");
    }
    Require(pending.Size() == count && pending.Bytes() == count * 3, "Large collection accounting mismatch");
    pending.Close();
    for (std::size_t i = 0; i < queue::kSelectionSize; ++i) {
        auto item = pending.TakeBest();
        Require(item && item->record == expected[i], "First five did not match complete candidate ordering");
    }
    Require(pending.Size() == count - queue::kSelectionSize, "Selecting five consumed additional candidates");
    auto unused = pending.ClearPending();
    Require(unused.size() == count - queue::kSelectionSize && pending.Size() == 0 && pending.Bytes() == 0,
            "Unused candidates were not released");
    Require(pending.Closed() && pending.Matches(Ticket(0).context), "Clear reopened current collection");
    Require(!pending.Push(queue::PendingTicket(Ticket(1001), {}, {}, 1001)),
            "New candidate admitted after selection finished");
}

void TestInvalidCandidates() {
    queue::TicketQueue pending;
    pending.Reset(Ticket(0).context);
    for (std::uint8_t i = 20; i > 0; --i)
        Require(pending.Push(Pending(i, i)), "Invalid-candidate fixture overflow");
    pending.Close();
    std::size_t checked = 0;
    std::vector<std::uint64_t> valid;
    while (valid.size() < queue::kSelectionSize) {
        auto item = pending.TakeBest();
        Require(item.has_value(), "Queue exhausted before five valid tickets");
        ++checked;
        // The full proof verifier belongs to the caller. Simulate four failed proofs.
        if (item->source > 4) valid.push_back(item->source);
    }
    Require(checked == 9 && valid == std::vector<std::uint64_t>({5, 6, 7, 8, 9}),
            "Invalid proofs did not fall through to the next candidate");
    Require(pending.Size() == 11, "Caller consumed candidates after five successes");
    pending.ClearPending();
    Require(pending.Closed() && !pending.TakeBest(), "Completed selection retained verification work");
}

void TestContextAndDrain() {
    queue::TicketQueue pending;
    auto context = Ticket(0).context;
    pending.Reset(context);
    auto other = Pending(2, 0);
    ++other.record.context.randomSeed[0];
    Require(!pending.Matches(other.record.context) && !pending.Push(std::move(other)),
            "Same epoch with a different random seed entered collection");
    Require(pending.Push(Pending(1, 1, 4)), "Context fixture push failed");
    auto released = pending.ClearPending();
    Require(released.size() == 1 && pending.Matches(context) && !pending.Closed(),
            "Clear changed context or collection state");
    Require(!pending.Push(Pending(1, 0)), "Clear forgot previously seen public key");
    Require(pending.Push(Pending(2, 2, 5)), "Clear rejected a new public key");
    pending.Close();
    ++context.targetEpoch;
    auto replaced = pending.Reset(context);
    Require(replaced.size() == 1 && replaced.front().source == 2 && pending.Bytes() == 0,
            "Reset lost outstanding record or byte accounting");
    Require(pending.Matches(context) && !pending.Closed(), "Reset did not replace closed context");
    Require(!pending.Push(Pending(1, 0)), "Previous epoch admitted after reset");
    auto next = Pending(1, 0, 6); next.record.context = context;
    Require(pending.Push(std::move(next)), "New round rejected a previously seen identity");
    pending.Close();
    auto drained = pending.Drain();
    Require(drained.size() == 1 && drained.front().bytes.size() == 6, "Drain lost outstanding messages");
    Require(pending.Size() == 0 && pending.Bytes() == 0 && !pending.Closed() &&
            !pending.Matches(context) && pending.Drain().empty(), "Drain did not reset lifecycle");
    auto afterDrain = Pending(1, 0); afterDrain.record.context = context;
    Require(!pending.Push(std::move(afterDrain)), "Drained queue admitted without reset");
    pending.Reset(Ticket(0).context);
    Require(pending.Push(Pending(1, 0)), "Drain retained previous identities");
}

void TestSecondCollection() {
    queue::TicketQueue pending;
    const auto context = Ticket(0).context;
    pending.Reset(context);
    auto first = Pending(1, 1, 4); first.stage = 1; first.announcementHash[0] = 11;
    auto unannounced = Pending(2, 2, 5); unannounced.stage = 1;
    Require(pending.Push(std::move(first)) && pending.Push(std::move(unannounced)), "First stage collection failed");
    pending.Close();
    auto selected = pending.TakeBestIf([](const auto& item) { return item.announcementHash[0] != 0; });
    Require(selected && selected->source == 1 && selected->stage == 1,
            "Verification did not select a recorded first-stage hash");
    Require(!pending.TakeBestIf([](const auto& item) { return item.announcementHash[0] != 0; }) &&
            pending.Size() == 1 && pending.Bytes() == 5, "Unannounced first-stage ticket was consumed");
    pending.Reopen();
    Require(!pending.Closed() && pending.Matches(context), "Second collection changed the election context");
    Require(!pending.Push(Pending(1, 0)) && !pending.Push(Pending(2, 0)),
            "Second collection forgot checked or retained identities");
    auto second = Pending(3, 0, 6); second.stage = 2;
    Require(pending.Push(std::move(second)), "Second stage rejected a new identity");
    Require(!pending.TakeBest(), "Verification ran before second collection closed");
    pending.Close();
    auto best = pending.TakeBestIf([](const auto&) { return true; });
    Require(best && best->source == 3 && best->stage == 2, "Second stage did not sort new and retained tickets");
    Require(pending.TakeBest()->source == 2 && pending.Bytes() == 0,
            "Retained first-stage ticket unavailable in second verification");
    pending.Reopen();
    Require(!pending.Push(Pending(3, 0)), "Reopening caused duplicate verification");
    pending.Reset(context);
    Require(pending.Push(Pending(1, 0)), "Branch reset retained old selection identities");
}

void TestMessageEnvelope() {
    auto ticket = Ticket(7);
    ticket.works.emplace_back();
    election::Signature announcement{}; announcement.fill(29);
    const auto legacy = queue::EncodeMessage(ticket);
    const auto signedMessage = queue::EncodeMessage(ticket, &announcement);
    Require(signedMessage.size() == legacy.size() + crypto_sign_BYTES &&
            std::equal(legacy.begin(), legacy.end(), signedMessage.begin()), "Announcement envelope altered the ticket");
    election::Ticket decoded;
    election::Signature signature{};
    Require(queue::DecodeMessage(legacy, false, decoded, signature) && decoded == ticket && signature == election::Signature{},
            "Legacy ticket message changed");
    Require(queue::DecodeMessage(signedMessage, true, decoded, signature) && decoded == ticket && signature == announcement,
            "New message lost the independent announcement signature");
    Require(!queue::DecodeMessage(legacy, true, decoded, signature), "New election accepted a missing announcement signature");
    Require(!queue::DecodeMessage(signedMessage, false, decoded, signature), "Legacy election accepted an extra signature");
    auto truncated = signedMessage; truncated.pop_back();
    Require(!queue::DecodeMessage(truncated, true, decoded, signature), "Truncated announcement envelope accepted");
    auto extra = signedMessage; extra.push_back(0);
    Require(!queue::DecodeMessage(extra, true, decoded, signature), "Extra announcement byte accepted");
}

void TestCapacity() {
    queue::TicketQueue pending(2, 8);
    pending.Reset(Ticket(0).context);
    Require(pending.Push(Pending(1, 1, 4)), "First bounded push failed");
    Require(!pending.Push(Pending(2, 2, 5)), "Byte capacity exceeded");
    Require(!pending.Push(Pending(2, 2, 65536)), "Oversized message admitted");
    Require(pending.Push(Pending(2, 2, 4)), "Rejected bytes consumed identity or exact bound rejected");
    Require(!pending.Push(Pending(3, 0, 0)), "Item capacity exceeded");
    Require(pending.Size() == 2 && pending.Bytes() == 8, "Rejected item changed accounting");
    pending.ClearPending();
    Require(!pending.Push(Pending(3, 0, 1)), "Clearing messages bypassed per-round identity capacity");
    queue::TicketQueue disabled(0, 8);
    disabled.Reset(Ticket(0).context);
    Require(!disabled.Push(Pending(1, 1)), "Zero item bound admitted message");
    queue::TicketQueue noBytes(2, 0);
    noBytes.Reset(Ticket(0).context);
    Require(!noBytes.Push(Pending(1, 1)), "Zero byte bound admitted message");
    queue::TicketQueue defaults;
    defaults.Reset(Ticket(0).context);
    for (std::uint32_t i = 0; i < queue::kCollectionCapacity; ++i)
        Require(defaults.Push(Pending(i, 0, queue::kMaxTicketMessageBytes)),
                "Default byte budget rejected the maximum number of largest legal tickets");
    Require(defaults.Size() == queue::kCollectionCapacity && defaults.Bytes() == queue::kCollectionByteLimit &&
            defaults.Bytes() == queue::kCollectionCapacity * queue::kMaxTicketMessageBytes,
            "Default capacity and byte limit disagree");
    Require(!defaults.Push(Pending(queue::kCollectionCapacity, 0, 0)), "Default queue exceeded identity limit");
    defaults.Reset(Ticket(0).context);
    queue::TicketQueue byteBound(2, election::kMaxTicketBytes);
    byteBound.Reset(Ticket(0).context);
    Require(!byteBound.Push(Pending(1, 0, election::kMaxTicketBytes + 1)), "Oversized single message exceeded byte bound");
    Require(byteBound.Push(Pending(1, 0, election::kMaxTicketBytes)), "Exact configured byte bound rejected");
    Require(!byteBound.Push(Pending(2, 0, 1)), "Queue exceeded total byte bound");
    for (std::uint32_t groups = 1; groups <= election::kMaxGroups; ++groups)
        for (std::uint32_t size = 1; size <= election::kMaxGroupSize; ++size) {
            if (std::size_t(groups) * size > election::kMaxWorks) continue;
            const auto ticketBytes = election::kTicketHeaderBytes + groups * election::GroupBytes(size) + crypto_sign_BYTES;
            Require(ticketBytes <= election::kMaxTicketBytes &&
                    queue::kCollectionCapacity * (ticketBytes + crypto_sign_BYTES) <= queue::kCollectionByteLimit,
                    "Legal aggregate parameters exceed the collection budget");
        }
}

void TestVerifiedThreshold() {
    std::vector<election::Ticket> candidates;
    for (std::uint32_t i = 1; i <= 12; ++i) candidates.push_back(Ticket(i));
    std::sort(candidates.begin(), candidates.end(), queue::TicketLess);
    std::vector<std::shared_ptr<const election::Ticket>> verified;
    for (std::size_t i = 1; i <= 9; ++i) verified.push_back(std::make_shared<const election::Ticket>(candidates[i]));
    Require(queue::IsCompetitive(candidates.back(), verified), "Fewer than ten valid tickets rejected a new identity");
    Require(!queue::IsCompetitive(candidates[2], verified), "Already verified identity admitted twice");
    verified.push_back(std::make_shared<const election::Ticket>(candidates[10]));
    std::reverse(verified.begin(), verified.end());
    Require(queue::IsCompetitive(candidates.front(), verified), "Better score rejected by full verified set");
    Require(!queue::IsCompetitive(candidates.back(), verified), "Worse score admitted against verified top ten");
    Require(!queue::IsCompetitive(candidates.front(), verified, 0), "Zero winner count admitted candidate");
    auto otherRound = candidates.front(); ++otherRound.context.targetEpoch;
    verified.push_back(std::make_shared<const election::Ticket>(otherRound));
    verified.push_back(nullptr);
    Require(queue::IsCompetitive(candidates.front(), verified), "Another round affected identity or score threshold");
    Require(queue::IsCompetitive(otherRound, {}), "Empty verified set rejected candidate");
    queue::TicketQueue pending;
    pending.Reset(Ticket(0).context);
    for (std::uint32_t i = 1; i <= 32; ++i) Require(pending.Push(Pending(i, 0)), "Pending fixture overflow");
    Require(queue::IsCompetitive(candidates.back(), {}), "Pending tickets changed verified threshold");
}
} // namespace

int main() {
    try {
        Require(sodium_init() >= 0, "libsodium initialization failed");
        TestOrdering(); TestThousandCandidates(); TestInvalidCandidates();
        TestContextAndDrain(); TestSecondCollection(); TestMessageEnvelope(); TestCapacity(); TestVerifiedThreshold();
        std::cout << "Work ticket queue checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Work ticket queue check failed: " << error.what() << '\n';
        return 1;
    }
}
