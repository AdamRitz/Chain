#include <filesystem>
#include <iostream>
#include "../Network/Server.h"

namespace {

namespace legacy = chain::vdf_consensus;
namespace rules = chain::work_consensus;
namespace election = chain::work_election;

void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

Wallet Seeded(std::uint8_t value) {
    std::array<std::uint8_t, crypto_sign_SEEDBYTES> seed{}; seed.fill(value);
    Wallet wallet;
    Require(crypto_sign_seed_keypair(wallet.public_key.data(), wallet.private_key.data(), seed.data()) == 0,
        "Test identity generation failed");
    return wallet;
}

void CheckTxCommittee(const std::vector<election::PublicKey>& committee,const std::vector<Wallet>& wallets) {
    const auto savedKey=vdfPublicKey;const bool savedReady=vdfIdentityReady;
    const bool savedRelay=relayTransactions,savedCommittee=committeeTxRelay,savedProduce=produceBlocks;
    auto savedCallback=isTxCommitteeMember;
    vdfIdentityReady=true;relayTransactions=true;committeeTxRelay=false;produceBlocks=true;
    isTxCommitteeMember=IsCurrentTxCommitteeMember;
    const auto relayBytes=DBReadBlockByHash(ReadChainHead().hash);
    for(const auto& wallet:wallets){
        vdfPublicKey=wallet.public_key;
        const bool member=std::find(committee.begin(),committee.end(),vdfPublicKey)!=committee.end();
        Require(IsCurrentTxCommitteeMember()==member,"Transaction relay cached the wrong Work committee");
        Require(CanRelayTransactions()!=member,"Transaction relay did not follow the active Work committee");
    }
    // Hold the same lock as a synchronous disk write. Network lookups must
    // finish while it is held, including after the clock moves to a new slot.
    const auto savedClock=legacy::currentTimeMs;
    const auto clockMs=legacy::CurrentSlot()*legacy::config.slotMs;
    legacy::currentTimeMs=[clockMs]{return clockMs+legacy::config.slotMs;};
    const auto expected=ReadWorkState(legacy::CurrentSlot());
    std::unique_lock writeLock(dbCommitMutex);
    auto reading=std::async(std::launch::async,[&] {
        const bool member=std::find(committee.begin(),committee.end(),vdfPublicKey)!=committee.end();
        Require(IsCurrentTxCommitteeMember()==member,"Published committee changed during a write");
        (void)RefreshVdfProducerPeers();
        (void)PrioritizeVdfBlockPeers(relayBytes,{},0);
        const auto published=ReadPublishedWorkState(ReadChainHead(),legacy::CurrentSlot());
        Require(published&&published->committee==expected.committee&&published->epoch==expected.epoch&&
            published->startSlot==expected.startSlot&&published->seed==expected.seed&&
            published->pendingElection==expected.pendingElection,"Published Work state differs from committed state");
    });
    const bool completed=reading.wait_for(std::chrono::milliseconds(250))==std::future_status::ready;
    writeLock.unlock();reading.get();legacy::currentTimeMs=savedClock;
    Require(completed,"Network committee lookups waited for a disk write");
    vdfPublicKey=savedKey;vdfIdentityReady=savedReady;relayTransactions=savedRelay;
    committeeTxRelay=savedCommittee;produceBlocks=savedProduce;isTxCommitteeMember=savedCallback;
}

void TestUnresolvedCommitteeRelay(const std::vector<Wallet>& wallets) {
    struct Restore {
        ChainHead head=ReadChainHead();
        election::PublicKey key=vdfPublicKey;
        bool ready=vdfIdentityReady;
        ~Restore(){std::lock_guard lock(chainHeadMutex);publishedHead=head;vdfPublicKey=key;vdfIdentityReady=ready;}
    } restore;
    auto pending=std::make_shared<rules::DeferredElection>();pending->id.fill(201);
    auto ticket=std::make_shared<election::Ticket>();ticket->publicKey=wallets[5].public_key;
    pending->tickets.push_back(ticket);
    auto state=std::make_shared<rules::State>();state->epoch=0;state->electionVersion=3;
    state->committee=legacy::config.bootstrapProducers;state->pendingElection=pending;
    state->frozen=true;state->blocksProduced=legacy::config.epochBlocks;
    auto producers=std::make_shared<PublishedProducers>();producers->work=state;
    {std::lock_guard lock(chainHeadMutex);publishedHead.height=legacy::EpochStart(1)-1;publishedHead.producers=producers;}
    Require(!ReadPublishedCommittee(ReadChainHead()).ready,"Unverified committee was published as ready");
    vdfIdentityReady=true;
    for(std::size_t i=0;i<wallets.size();++i) {
        vdfPublicKey=wallets[i].public_key;
        Require(IsCurrentTxCommitteeMember()==(i<6),"Pending election stopped an unrelated transaction relay");
    }
    Require(!ReadPublishedWorkState(ReadChainHead(),legacy::CurrentSlot()),"Pending Work snapshot started committee verification");
}

void TestOwnTicketVerificationTiming() {
    struct Restore {
        legacy::Config config = legacy::config;
        election::PublicKey publicKey = vdfPublicKey;
        bool ready = vdfIdentityReady;
        ~Restore() {
            legacy::config = config;
            vdfPublicKey = publicKey;
            vdfIdentityReady = ready;
        }
    } restore;
    legacy::config.epochBlocks = 160;
    legacy::config.commitStartSlot = 80;
    legacy::config.commitEndSlot = 90;
    legacy::config.revealEndSlot = 100;
    legacy::config.ticketEndSlot = 120;
    legacy::config.proofEndSlot = 140;

    rules::State state;
    state.chainId[0] = 17;
    state.anchor[0] = 23;
    state.epoch = 34;
    state.startSlot = 1000;
    state.seed[0] = 41;
    state.seedReady = true;
    const auto context = rules::TicketContextFor(state, legacy::config);
    // Fixed inputs select score ranges deterministically; no clock or random
    // generator is used, and these checks do not run VDF calculations.
    auto ticketInRange = [&](unsigned lower, unsigned upper) {
        election::Ticket ticket;
        ticket.context = context;
        for (unsigned key = 1; key <= 4096; ++key) {
            ticket.publicKey[0] = static_cast<std::uint8_t>(key);
            ticket.publicKey[1] = static_cast<std::uint8_t>(key >> 8);
            const auto score = election::DeriveScore(context, ticket.publicKey);
            const std::uint64_t prefix = (std::uint64_t(score[0]) << 24) |
                (std::uint64_t(score[1]) << 16) | (std::uint64_t(score[2]) << 8) | score[3];
            if (prefix * 100 >= (std::uint64_t{1} << 32) * lower &&
                prefix * 100 < (std::uint64_t{1} << 32) * upper) return ticket;
        }
        throw std::runtime_error("Fixed ticket fixtures do not cover the requested score range");
    };
    const auto high = ticketInRange(15, 100);
    const auto middle = ticketInRange(5, 15);
    const auto low = ticketInRange(0, 5);
    vdfPublicKey = high.publicKey;
    vdfIdentityReady = true;
    constexpr std::uint64_t remote = 17;
    auto slot = [&](std::uint64_t phase) { return state.startSlot + phase; };

    for (const auto& ticket : {low, middle, high})
        for (const auto phase : {100u, 110u, 119u}) {
            Require(WorkTicketCurrent(ticket, state, slot(phase)) &&
                    WorkTicketCollecting(ticket, state, slot(phase)) &&
                    WorkBroadcastScore(ticket, state, slot(phase)),
                "Collection phase rejected a current ticket because of its score");
            Require(!WorkTicketVerificationAllowed(ticket, state, slot(phase), 0) &&
                    !WorkTicketVerificationAllowed(ticket, state, slot(phase), remote),
                "Ticket verification started before collection ended");
        }
    vdfPublicKey[31] ^= 1;
    Require(!WorkTicketVerificationAllowed(high, state, slot(100), 0),
        "Local source with another public key bypassed the collection deadline");
    vdfPublicKey = high.publicKey;
    vdfIdentityReady = false;
    Require(!WorkTicketVerificationAllowed(high, state, slot(100), 0),
        "Uninitialized local identity bypassed the collection deadline");
    vdfIdentityReady = true;

    for (const auto& ticket : {low, middle, high})
        for (const auto phase : {120u, 139u}) {
            Require(WorkTicketCurrent(ticket, state, slot(phase)) &&
                    WorkTicketVerificationAllowed(ticket, state, slot(phase), 0) &&
                    WorkTicketVerificationAllowed(ticket, state, slot(phase), remote),
                "Collected ticket could not be verified after collection ended");
            Require(!WorkTicketCollecting(ticket, state, slot(phase)) &&
                    !WorkBroadcastScore(ticket, state, slot(phase)),
                "New tickets were broadcast or collected after the deadline");
        }
    for (const auto phase : {99u, 140u}) {
        Require(!WorkTicketCurrent(high, state, slot(phase)) &&
                !WorkTicketVerificationAllowed(high, state, slot(phase), 0) &&
                !WorkTicketVerificationAllowed(high, state, slot(phase), remote) &&
                !WorkTicketCollecting(high, state, slot(phase)) &&
                !WorkBroadcastScore(high, state, slot(phase)),
            "Ticket crossed the seed or proof deadline");
    }
    auto refused = [&](const rules::State& current, const election::Ticket& ticket) {
        for (const auto phase : {100u, 119u, 120u, 139u})
            if (WorkTicketCurrent(ticket, current, slot(phase)) ||
                WorkTicketVerificationAllowed(ticket, current, slot(phase), 0) ||
                WorkTicketVerificationAllowed(ticket, current, slot(phase), remote) ||
                WorkTicketCollecting(ticket, current, slot(phase)) ||
                WorkBroadcastScore(ticket, current, slot(phase))) return false;
        return true;
    };
    auto changed = state;
    changed.frozen = true;
    Require(refused(changed, high), "Frozen election admitted a ticket");
    changed = state; changed.seedReady = false;
    Require(refused(changed, high), "Election without a seed admitted a ticket");
    auto stale = high;
    ++stale.context.targetEpoch;
    Require(refused(state, stale), "Another election context admitted a ticket");
    stale = high; stale.context.anchor[0] ^= 1;
    Require(refused(state, stale), "Another branch anchor admitted a ticket");
    stale = high; stale.context.randomSeed[0] ^= 1;
    Require(refused(state, stale), "Another election seed admitted a ticket");
}

bool SameState(const rules::State& a, const rules::State& b) {
    if (a.chainId != b.chainId || a.epoch != b.epoch || a.startSlot != b.startSlot || a.lastSlot != b.lastSlot ||
        a.anchor != b.anchor || a.committee != b.committee || a.commits != b.commits || a.reveals != b.reveals ||
        a.seed != b.seed || a.missingMask != b.missingMask || a.seedReady != b.seedReady || a.nextCommittee != b.nextCommittee ||
        a.frozen != b.frozen || a.firstStageComplete != b.firstStageComplete ||
        a.turn != b.turn || a.blocksProduced != b.blocksProduced ||
        a.disqualifiedMask != b.disqualifiedMask || a.pool.size() != b.pool.size() ||
        rules::AnnouncementCount(a) != rules::AnnouncementCount(b)) return false;
    if (a.announcements) for (const auto& [key, record] : *a.announcements) {
        const auto* other = rules::FindAnnouncement(b, key);
        if (!other || record.ticketHash != other->ticketHash || record.signature != other->signature || record.stage != other->stage)
            return false;
    }
    for (std::size_t i = 0; i < a.pool.size(); ++i) if (*a.pool[i] != *b.pool[i]) return false;
    return true;
}

rules::State CurrentState() {
    std::shared_lock lock(dbCommitMutex);
    const auto state = DBWorkState();
    Require(bool(state), "Current Work state is missing");
    return *state;
}

struct Branch {
    std::map<std::uint64_t, election::Digest> hashes;
    std::vector<ForkEntry> blocks;
    rules::State state;
    const std::vector<Wallet>* wallets;
    std::uint8_t variant;
    std::size_t elected;

    Branch(const election::Digest& genesis, const std::vector<Wallet>& identities,
           std::uint8_t branchVariant, std::size_t electedIndex)
        : wallets(&identities), variant(branchVariant), elected(electedIndex) {
        hashes.emplace(1, genesis);
        state = rules::Initialize(legacy::config, genesisRoot, 0, legacy::StartSlot(), genesis,
                                 legacy::config.bootstrapProducers, legacy::StartSlot() - 1);
    }

    const Wallet& WalletFor(const election::PublicKey& key) const {
        const auto found = std::find_if(wallets->begin(), wallets->end(), [&](const Wallet& wallet) { return wallet.public_key == key; });
        Require(found != wallets->end(), "Test committee contains an unknown key");
        return *found;
    }

    election::Digest Anchor(std::uint64_t round) const {
        const auto start = legacy::EpochStart(round);
        std::vector<std::uint8_t> encoded(16 + legacy::config.epochBlocks * 32);
        legacy::detail::Write64(encoded.data(), round);
        legacy::detail::Write64(encoded.data() + 8, legacy::config.epochBlocks);
        for (std::uint64_t i = 0; i < legacy::config.epochBlocks; ++i) {
            const auto& hash = hashes.at(start + i);
            std::copy(hash.begin(), hash.end(), encoded.begin() + 16 + i * 32);
        }
        return chain::vdf_election::detail::Hash("Chain/VdfConsensus/Anchor/v1", {genesisRoot, encoded});
    }

    election::Digest Secret(const election::PublicKey& key) const {
        auto value = key;
        value[0] ^= static_cast<std::uint8_t>(state.epoch + 101);
        // Both branches share the first two complete rounds, then choose
        // different legitimate randomness for the following election.
        if (state.epoch >= 2) value[1] ^= variant;
        return value;
    }

    const ForkEntry& Add(const std::vector<election::Ticket>& tickets = {},
        const std::vector<rules::Announcement>& announcements = {}) {
        const auto height = hashes.rbegin()->first + 1;
        const auto slot = legacy::StartSlot() + blocks.size();
        const auto parent = hashes.rbegin()->second;
        if (legacy::Epoch(height) != state.epoch) state = rules::ForNextEpoch(state, slot, parent, legacy::config);
        state = rules::ForSlot(state, slot, legacy::config);
        const auto schedule = rules::Preview(state, slot, legacy::config);
        Require(bool(schedule), "Test branch has no scheduled producer");
        const auto offset = rules::Offset(state, slot);
        const auto beacon = rules::BeaconContextFor(state);
        rules::Delta delta;
        delta.version = static_cast<std::uint8_t>(legacy::config.workElectionVersion);
        delta.tickets = tickets;
        delta.announcements = announcements;
        if (offset == legacy::config.commitStartSlot) {
            for (const auto& key : state.committee)
                delta.commits.push_back(election::CreateCommit(beacon, WalletFor(key).private_key, Secret(key)));
        }
        if (offset == legacy::config.commitEndSlot) {
            for (const auto& key : state.committee)
                delta.reveals.push_back(election::CreateReveal(beacon, WalletFor(key).private_key, Secret(key)));
        }
        if (legacy::config.workElectionVersion == 1 && state.epoch == 2 &&
            offset == legacy::config.revealEndSlot && tickets.empty()) {
            const auto context = rules::TicketContextFor(state, legacy::config);
            Require(context.matureRounds == 1, "Test maturity assumption changed");
            const auto& wallet = wallets->at(elected);
            const auto work = election::CreateWork(genesisRoot, wallet.public_key, 0, Anchor(0), {}, context.iterations);
            delta.tickets.push_back(election::CreateTicket(context, wallet.private_key,
                [&](std::uint64_t round, election::Work& output) {
                    if (round != 0) return false;
                    output = work; return true;
                }));
        }
        if (rules::CanFinalize(state, slot, legacy::config))
            delta.finalization = rules::ExpectedFinalization(state, slot, legacy::config);

        Block block;
        block.height = height; block.previousHash = parent;
        legacy::Extension extension;
        extension.slot = slot; extension.producer = schedule->producer; extension.turn = schedule->turn;
        extension.work = rules::EncodeDelta(delta); block.vdf = std::move(extension);
        block.merkleRoot = legacy::MerkleRoot(MerkleCompute(std::vector<election::Digest>{}), *block.vdf);
        (void)SerializeBlockALL(block);
        legacy::Sign(*block.vdf, block.hash, WalletFor(schedule->producer).private_key);
        auto bytes = SerializeBlockALL(block);
        Require(VerifyBlock(bytes), "Independent Work branch block failed generic verification");
        state = rules::Advance(state, delta, slot, schedule->producer, schedule->turn,
            [&](std::uint64_t round, election::Digest& anchor) {
                try { anchor = Anchor(round); return true; } catch (...) { return false; }
            }, legacy::config);
        hashes.emplace(height, block.hash);
        blocks.emplace_back(std::move(block), std::move(bytes));
        return blocks.back();
    }
};

void TestWorkBlockValidationReuse(const std::filesystem::path& directory,
                                 const std::vector<Wallet>& wallets) {
    struct Restore {
        legacy::Config config=legacy::config;
        decltype(legacy::currentTimeMs) clock=legacy::currentTimeMs;
        election::Digest genesis=genesisRoot;
        ~Restore() {
            db.reset(); ClearVdfExtensionCache(); ClearWorkStateCache();
            legacy::config=config; legacy::currentTimeMs=clock; genesisRoot=genesis;
        }
    } restore;
    InitDB(directory.string(),true); GenerateGenesisBlock();
    Branch branch(DBReadCurrentBlock(),wallets,0,5);
    const auto first=branch.Add();
    const auto validate=[&](const std::vector<std::uint8_t>& bytes,bool committing=false) {
        std::shared_lock lock(dbCommitMutex);
        return DBValidateVdfBlock(bytes,committing);
    };
    auto checks=workBlockChecks.load();
    auto hits=workBlockCacheHits.load();
    Require(DBCheckBlockUsers(first.second),"Initial Work candidate was rejected");
    Require(workBlockChecks==checks+1&&workBlockCacheHits==hits+1,
        "Candidate preparation and account execution repeated Work validation");
    {
        UserMap changed;
        std::shared_lock lock(dbCommitMutex);
        Require(DBApplyBlockUsers(first.second,changed),"Repeated account execution rejected a valid Work block");
    }
    Require(workBlockChecks==checks+1&&workBlockCacheHits==hits+2,
        "Account execution did not reuse successful Work validation");
    Require(DBCommitBlock(first.first.hash,first.second),"Cached Work block could not commit");
    Require(workBlockChecks==checks+1&&workBlockCacheHits==hits+3,
        "Candidate, execution and commit did not share one Work validation");
    hits=workBlockCacheHits.load();
    Require(!validate(first.second)&&workBlockCacheHits==hits,
        "Changed parent height reused the previous block's Work validation");

    const auto next=branch.Add();
    const auto slot=next.first.vdf->slot;
    legacy::currentTimeMs=[slot] {return (slot-1)*legacy::config.slotMs;};
    Require(DBCheckBlockUsers(next.second),"Permitted future-slot candidate was rejected");
    checks=workBlockChecks.load(); hits=workBlockCacheHits.load();
    Require(!DBCommitBlock(next.first.hash,next.second)&&workBlockCacheHits==hits,
        "Cached future-slot candidate committed before its slot");
    legacy::currentTimeMs=[slot] {return (slot-2)*legacy::config.slotMs;};
    Require(!validate(next.second)&&workBlockCacheHits==hits,
        "Cached candidate bypassed the future-slot limit after clock correction");
    legacy::currentTimeMs=[slot] {return slot*legacy::config.slotMs;};

    auto altered=next.first;
    altered.vdf->signature[0]^=1;
    const auto badSignature=SerializeBlockALL(altered);
    Require(altered.hash==next.first.hash,"Signature fixture unexpectedly changed its header hash");
    Require(!validate(badSignature)&&!validate(badSignature)&&workBlockCacheHits==hits,
        "Changed signature or a previous failure reused successful Work validation");
    altered=next.first;
    rules::Delta badDelta;
    Require(rules::DecodeDelta(*altered.vdf->work,badDelta),"Work fixture delta is malformed");
    badDelta.version=2;
    altered.vdf->work=rules::EncodeDelta(badDelta);
    const auto badWork=SerializeBlockALL(altered);
    Require(altered.hash==next.first.hash,"Work fixture unexpectedly changed its header hash");
    Require(!validate(badWork)&&!validate(badWork)&&workBlockCacheHits==hits,
        "Changed Work bytes or a failed delta reused successful validation");

    const auto originalConfig=legacy::config;
    std::swap(legacy::config.bootstrapProducers[0],legacy::config.bootstrapProducers[1]);
    Require(!validate(next.second)&&workBlockCacheHits==hits,
        "Changed bootstrap committee reused another configuration's state");
    legacy::config=originalConfig;
    Require(validate(next.second),"Restored configuration could not reuse its valid block");
    const auto oldGenesis=genesisRoot;
    genesisRoot[0]^=1;
    checks=workBlockChecks.load(); hits=workBlockCacheHits.load();
    Require(!validate(next.second)&&workBlockCacheHits==hits,
        "Changed genesis reused validation of another chain's signed commit");
    genesisRoot=oldGenesis;
    Require(validate(next.second),"Restored genesis lost successful Work validation");
    {
        std::unique_lock lock(dbCommitMutex);
        InvalidateExecutionCache();
    }
    checks=workBlockChecks.load(); hits=workBlockCacheHits.load();
    Require(validate(next.second)&&workBlockChecks==checks+1&&workBlockCacheHits==hits,
        "Changed database state version reused a previous Work validation");
    Require(DBCommitBlock(next.first.hash,next.second),"Work block did not commit when its slot arrived");
    Require(SameState(CurrentState(),branch.state),"Cached Work validation changed the committed state");
    const auto pending=branch.Add();
    legacy::currentTimeMs=[] {return std::uint64_t{100000}*legacy::config.slotMs;};
    Require(validate(pending.second),"Pending Work block could not be prepared before reopening");
    const auto sizeBefore=workBlocks.size();
    Require(sizeBefore>0&&sizeBefore<=maxWorkBlocks,"Work validation cache is empty or exceeds its bound");
    db.reset(); InitDB(directory.string(),true); GenerateGenesisBlock();
    Require(workBlocks.empty(),"Database reopening retained successful block checks");
    checks=workBlockChecks.load(); hits=workBlockCacheHits.load();
    Require(validate(pending.second)&&workBlockChecks==checks+1&&workBlockCacheHits==hits,
        "Database reopening reused a check from the previous database instance");
}

void TestTwoStageRelayCollection(rules::State state,const election::Ticket& ticket,const Wallet& wallet) {
    struct Restore {
        legacy::Config config=legacy::config;
        decltype(legacy::currentTimeMs) clock=legacy::currentTimeMs;
        chain::work_queue::TicketQueue queue=workTicketQueue;
        chain::work_relay::State relay=workRelay;
        decltype(workVerifiedMessages) verified=workVerifiedMessages;
        decltype(workVerifiedOrder) order=workVerifiedOrder;
        uint64_t start=workCollectionStartSlot,phase=workCollectionPhase;
        uint8_t stage=workCollectionStage;
        ~Restore() {
            std::lock_guard queueLock(workQueueMutex);
            std::lock_guard relayLock(workRelayMutex);
            legacy::config=config;legacy::currentTimeMs=clock;
            workTicketQueue=std::move(queue);workRelay=std::move(relay);
            workVerifiedMessages=std::move(verified);workVerifiedOrder=std::move(order);
            workCollectionStartSlot=start;workCollectionPhase=phase;workCollectionStage=stage;
        }
    } restore;
    Require(workPendingTickets==0&&workTicketQueue.Size()==0,"Relay phase test inherited queued tickets");
    legacy::config.workElectionVersion=2;
    legacy::config.commitStartSlot=40;legacy::config.commitEndSlot=50;legacy::config.revealEndSlot=60;
    legacy::config.ticketEndSlot=80;legacy::config.firstProofEndSlot=100;
    legacy::config.secondTicketEndSlot=120;legacy::config.proofEndSlot=140;
    state.seedReady=true;state.frozen=false;state.firstStageComplete=false;
    const auto context=rules::TicketContextFor(state,legacy::config);
    Require(context==ticket.context&&wallet.public_key==ticket.publicKey,"Relay phase ticket context changed");
    const auto announcement=rules::MakeAnnouncement(ticket,wallet.private_key);
    const auto body=std::make_shared<const std::vector<uint8_t>>(EncodeWorkTicketMessage(ticket,&announcement));
    const auto hash=chain::work_relay::MessageHash(*body);
    const auto relayContext=chain::work_relay::ContextHash(context);
    const auto update=[&](uint64_t phase) {
        const auto slot=state.startSlot+phase;
        legacy::currentTimeMs=[slot] {return slot*legacy::config.slotMs;};
        std::shared_lock lock(dbCommitMutex);UpdateWorkCollectionLocked(state,slot);
    };
    const auto hasBody=[&] {
        std::lock_guard lock(workRelayMutex);return workRelay.Body(relayContext,hash)==body;
    };
    update(60);
    Require(!workTicketQueue.Closed()&&WorkRelayContext()==std::optional(relayContext),
        "First collection did not enable ticket inventories");
    {
        std::lock_guard lock(workRelayMutex);
        Require(workRelay.Store(relayContext,hash,body),"First collection could not retain a valid ticket body");
    }
    update(80);
    Require(workTicketQueue.Closed()&&!WorkRelayContext()&&hasBody(),
        "First verification did not stop relay while retaining ticket bodies");
    update(100);
    Require(!workTicketQueue.Closed()&&WorkRelayContext()==std::optional(relayContext)&&hasBody(),
        "Second collection did not reopen the same context and retain its bodies");
    update(120);
    Require(workTicketQueue.Closed()&&!WorkRelayContext()&&hasBody(),
        "Second verification did not stop relay while retaining ticket bodies");
    state.firstStageComplete=true;
    update(100);
    Require(!WorkRelayContext()&&!workTicketQueue.Context()&&!hasBody(),
        "Completed first-stage election retained a collection or relay body");
}

void TestPreparedTicketBroadcastTiming(const std::filesystem::path& directory,
                                     const std::vector<Wallet>& wallets) {
    struct Restore {
        legacy::Config config = legacy::config;
        decltype(legacy::currentTimeMs) clock = legacy::currentTimeMs;
        election::PublicKey publicKey = vdfPublicKey;
        bool ready = vdfIdentityReady;
        bool producing = produceBlocks;
        ~Restore() {
            db.reset();
            ClearVdfExtensionCache(); ClearWorkStateCache();
            { std::lock_guard lock(workRuntimeMutex); workRuntimeSets.clear(); }
            { std::lock_guard lock(workQueueMutex); workTicketQueue.Drain(); }
            legacy::config = config; legacy::currentTimeMs = clock;
            vdfPublicKey = publicKey; vdfIdentityReady = ready; produceBlocks = producing;
        }
    } restore;
    auto bootstrap = nlohmann::json::array();
    for (std::size_t i = 0; i < 5; ++i) bootstrap.push_back(U32ToHex(wallets[i].public_key));
    SetGenesisUsers({{"base_fee", 0}, {"accounts", nlohmann::json::array()},
        {"vdf", {{"enabled", true}, {"producer_rotation", true}, {"epoch_blocks", 160},
            {"consecutive_blocks", 32}, {"producer_timeout_slots", 8}, {"slot_ms", 200},
            {"start_time_ms", 200000}, {"fallback_slots", 20}, {"future_slots", 1}, {"producers", 5},
            {"iterations", chain::vdf_election::kMinIterations}, {"work_election", true},
            {"work_iterations", chain::vdf_election::kMinIterations}, {"work_groups", 4}, {"work_group_size", 8},
            {"commit_start_slot", 80}, {"commit_end_slot", 90}, {"reveal_end_slot", 100},
            {"ticket_end_slot", 120}, {"proof_end_slot", 140}, {"bootstrap_producers", bootstrap}}}});
    ClearVdfExtensionCache(); ClearWorkStateCache();
    InitDB(directory.string(), true); GenerateGenesisBlock();
    Branch branch(DBReadCurrentBlock(), wallets, 0, 5);
    const auto commit = [&](const std::vector<election::Ticket>& tickets = std::vector<election::Ticket>{}) {
        const auto& entry = branch.Add(tickets);
        Require(DBCheckBlockUsers(entry.second) && DBCommitBlock(entry.first.hash, entry.second),
            "Broadcast boundary fixture block was rejected");
    };
    for (unsigned phase = 0; phase < 2 * 160 + 100; ++phase) commit();
    const auto startSlot = branch.state.startSlot;
    const auto state = rules::ForSlot(branch.state, startSlot + 100, legacy::config);
    const auto context = rules::TicketContextFor(state, legacy::config);
    Require(context.matureRounds == 1, "Broadcast fixture should require one historical Work");
    std::vector<election::Ticket> candidates;
    for (unsigned seed = 8; seed < 15; ++seed) {
        const auto wallet = Seeded(static_cast<std::uint8_t>(seed));
        const auto work = election::CreateWork(genesisRoot, wallet.public_key, 0,
            branch.Anchor(0), {}, context.iterations);
        candidates.push_back(election::CreateTicket(context, wallet.private_key,
            [&](std::uint64_t round, election::Work& output) {
                if (round != 0) return false;
                output = work; return true;
            }));
        Require(election::VerifyTicket(candidates.back(), context,
            [&](std::uint64_t round, election::Digest& anchor) {
                if (round != 0) return false;
                anchor = branch.Anchor(0); return true;
            }, nullptr, &rules::proofCache), "Broadcast fixture ticket is invalid");
    }
    std::sort(candidates.begin(), candidates.end(), rules::TicketLess);
    bool relayChecked=false;
    for (unsigned seed=8;seed<15;++seed) {
        const auto wallet=Seeded(static_cast<std::uint8_t>(seed));
        if (wallet.public_key==candidates.front().publicKey) {
            TestTwoStageRelayCollection(state,candidates.front(),wallet);relayChecked=true;break;
        }
    }
    Require(relayChecked,"Relay phase test did not find its ticket identity");
    const auto checkFullSelection = [&](const rules::State& current) {
        Require(WorkTicketCompetitive(candidates[0], current),
            "Five worse verified tickets excluded an already collected better ticket");
        Require(!WorkTicketCompetitive(candidates[6], current),
            "A worse ticket remained competitive against five verified tickets");
        Require(!WorkTicketCompetitive(candidates[3], current),
            "An already verified identity remained competitive");
    };
    for (std::size_t i = 1; i <= 5; ++i)
        Require(StoreWorkTicket(std::make_shared<const election::Ticket>(candidates[i]), state),
            "Five-ticket ranking fixture was not stored");
    checkFullSelection(state);
    { std::lock_guard lock(workRuntimeMutex); workRuntimeSets.clear(); }
    auto priorSelection = state;
    for (std::size_t i = 1; i <= 5; ++i)
        priorSelection.pool.push_back(std::make_shared<const election::Ticket>(candidates[i]));
    checkFullSelection(priorSelection);
    // Insert worst first so every new valid ticket improves the runtime pool.
    for (auto it = candidates.rbegin(); it != candidates.rend(); ++it)
        Require(StoreWorkTicket(std::make_shared<const election::Ticket>(*it), state),
            "A better verified fixture ticket was not stored");
    const auto stored = ReadWorkSet(rules::BeaconContextFor(state)).tickets;
    Require(stored.size() == 5, "Runtime pool retained more than five verified tickets");
    for (std::size_t i = 0; i < stored.size(); ++i)
        Require(*stored[i] == candidates[i], "Runtime pool did not retain the five smallest valid scores");
    {
        std::lock_guard lock(workQueueMutex);
        Require(workPendingTickets == 0 && workTicketQueue.Size() == 0,
            "Block preparation fixture inherited pending ticket messages");
        workTicketQueue.Reset(context);
    }
    Require(!WorkSelectionReady(state, startSlot + 120), "An open collection was treated as a completed selection");
    vdfIdentityReady = true; produceBlocks = true;
    const auto prepare = [&](unsigned phase, std::size_t expectedTickets) {
        const auto slot = startSlot + phase;
        legacy::currentTimeMs = [slot] { return slot * legacy::config.slotMs; };
        const auto current = rules::ForSlot(branch.state, slot, legacy::config);
        const auto schedule = rules::Preview(current, slot, legacy::config);
        Require(bool(schedule), "Broadcast fixture has no scheduled producer");
        vdfPublicKey = schedule->producer;
        legacy::Extension extension;
        Require(PrepareWorkBlock(DBReadBlockHeight() + 1, DBReadCurrentBlock(), extension),
            "Scheduled producer could not prepare the broadcast fixture block");
        rules::Delta delta;
        Require(extension.work && rules::DecodeDelta(*extension.work, delta),
            "Prepared broadcast delta could not be decoded");
        Require(delta.tickets.size() == expectedTickets && delta.tickets.size() <= 5,
            "Prepared block did not respect the collection deadline or five-ticket limit");
        if (expectedTickets) {
            std::vector<election::Ticket> expected;
            for (std::size_t i = 0; i < 5; ++i)
                if (std::none_of(branch.state.pool.begin(), branch.state.pool.end(), [&](const auto& old) {
                        return old->publicKey == candidates[i].publicKey;
                    })) expected.push_back(candidates[i]);
            Require(delta.tickets == expected,
                "Prepared block omitted a selected ticket or repeated an existing ticket");
        }
        Require(SameState(CurrentState(), branch.state), "Preparing a block changed the existing ticket pool");
    };
    prepare(100, 0);
    prepare(119, 0);
    prepare(120, 0);
    {
        std::lock_guard lock(workQueueMutex);
        workTicketQueue.Close();
    }
    Require(WorkSelectionReady(state, startSlot + 120), "A closed, fully processed collection was not ready");
    auto anotherState = state; ++anotherState.epoch;
    Require(!WorkSelectionReady(anotherState, startSlot + 120), "Another election reused the completed selection");
    {
        struct PendingCheck {
            PendingCheck() { std::lock_guard lock(workQueueMutex); ++workPendingTickets; }
            ~PendingCheck() { std::lock_guard lock(workQueueMutex); --workPendingTickets; }
        } pending;
        Require(!WorkSelectionReady(state, startSlot + 120), "A pending proof was omitted from selection readiness");
        prepare(120, 0);
    }
    prepare(120, 5);
    // An already accepted ticket stays in the parent pool even if this node
    // also holds its runtime copy. Block preparation must not send it again.
    legacy::currentTimeMs = [] { return std::uint64_t{100000} * legacy::config.slotMs; };
    commit({candidates[1]});
    for (unsigned phase = 101; phase < 119; ++phase) commit();
    Require(branch.state.pool.size() == 1 && *branch.state.pool.front() == candidates[1],
        "Accepted fixture ticket was not preserved in the parent pool");
    prepare(119, 0);
    prepare(120, 4);
    prepare(139, 4);
    prepare(140, 0);
}

void ClearForkCache() {
    std::lock_guard lock(forkMutex);
    forkBlocks.clear(); forkChecks.clear(); forkBytes = 0; forkReady = false;
}

void QueueAncestors(const Branch& branch) {
    for (std::size_t i = 0; i + 1 < branch.blocks.size(); ++i) {
        const auto& entry = branch.blocks[i];
        if (DBReadBlockHashByHeight(entry.first.height) == entry.first.hash) continue;
        Require(QueueForkBlock(entry.first, entry.second, false), "Alternative ancestor was not queued");
    }
}

void TestDeferredStateRecovery(const std::filesystem::path& directory,const std::vector<Wallet>& wallets) {
    auto genesis=GetGenesisConfig();
    genesis["vdf"]["work_election_version"]=3;
    genesis["vdf"]["work_groups"]=1;genesis["vdf"]["work_group_size"]=1;
    genesis["vdf"]["first_ticket_percent"]=99;genesis["vdf"]["second_ticket_percent"]=100;
    SetGenesisUsers(genesis);ClearVdfExtensionCache();ClearWorkStateCache();ClearForkCache();
    InitDB(directory.string(),true);GenerateGenesisBlock();
    Branch branch(DBReadCurrentBlock(),wallets,0,5);
    const auto commit=[&](const ForkEntry& entry){
        Require(DBCheckBlockUsers(entry.second)&&DBCommitBlock(entry.first.hash,entry.second),"Deferred block rejected");
    };
    while(branch.blocks.size()<25)commit(branch.Add());
    const auto state=rules::ForSlot(branch.state,branch.state.startSlot+5,legacy::config);
    const auto context=rules::TicketContextFor(state,legacy::config);
    Require(state.epoch==2&&context.targetEpoch==4,"Deferred recovery fixture targeted wrong round");
    std::vector<election::Ticket> tickets;std::vector<rules::Announcement> announcements;
    for(std::size_t i=1;i<7;++i) {
        const auto& wallet=wallets[i];
        chain::work_batch_vdf::Engine engine({genesisRoot,wallet.public_key,context.iterations,1});
        const std::array<election::OutputRecord,1> output{engine.Eval({0,branch.Anchor(0),{}})};
        const auto group=election::CreateGroup(genesisRoot,wallet.public_key,0,output,context.iterations);
        tickets.push_back(election::CreateTicket(context,wallet.private_key,{},
            [&](std::uint64_t index,election::Group& out){out=group;return index==0;}));
        announcements.push_back(rules::MakeAnnouncement(tickets.back(),wallet.private_key));
    }
    commit(branch.Add({},announcements));commit(branch.Add(tickets));commit(branch.Add());
    Require(CurrentState().submittedElection&&CurrentState().submittedElection->tickets.size()==6,"Lost closed submissions");
    const auto submissionId=CurrentState().submittedElection->id;
    ClearVdfExtensionCache();ClearWorkStateCache();
    Require(CurrentState().submittedElection->id==submissionId,"Cold replay changed submitted election");
    while(branch.blocks.size()<31)commit(branch.Add());
    Require(CurrentState().epoch==3&&CurrentState().committee==legacy::config.bootstrapProducers&&
        CurrentState().pendingElection&&CurrentState().pendingElection->id==submissionId,"i+1 activated the new election early");
    ClearVdfExtensionCache();ClearWorkStateCache();
    Require(CurrentState().pendingElection->id==submissionId,"Restart lost the previous round submissions");
    auto expected=tickets;std::sort(expected.begin(),expected.end(),rules::TicketLess);
    std::vector<election::PublicKey> members;for(std::size_t i=0;i<5;++i)members.push_back(expected[i].publicKey);
    while(branch.blocks.size()<41)commit(branch.Add());
    Require(CurrentState().epoch==4&&CurrentState().committee==members,"i+2 did not adopt the verified committee");
    const auto head=DBReadCurrentBlock();db.reset();ClearVdfExtensionCache();ClearWorkStateCache();
    rules::deferredElections.Clear();rules::proofCache.Clear();
    InitDB(directory.string(),true);GenerateGenesisBlock();
    Require(DBReadCurrentBlock()==head&&CurrentState().committee==members,"Cold restart could not verify deferred committee history");
    db.reset();ClearForkCache();
}

void TestTwoStageStateRecovery(const std::filesystem::path& directory, const std::vector<Wallet>& wallets) {
    auto bootstrap = nlohmann::json::array();
    for (std::size_t i = 0; i < 5; ++i) bootstrap.push_back(U32ToHex(wallets[i].public_key));
    SetGenesisUsers({{"base_fee", 0}, {"accounts", nlohmann::json::array()},
        {"vdf", {{"enabled", true}, {"producer_rotation", true}, {"epoch_blocks", 10},
            {"consecutive_blocks", 2}, {"producer_timeout_slots", 2}, {"slot_ms", 200},
            {"start_time_ms", 200000}, {"fallback_slots", 20}, {"future_slots", 1}, {"producers", 5},
            {"iterations", chain::vdf_election::kMinIterations}, {"work_election", true},
            {"work_election_version", 2}, {"work_proof_version", 2},
            {"work_iterations", chain::vdf_election::kMinIterations}, {"work_groups", 4}, {"work_group_size", 16},
            {"commit_start_slot", 1}, {"commit_end_slot", 2}, {"reveal_end_slot", 3},
            {"ticket_end_slot", 4}, {"first_proof_end_slot", 5}, {"second_ticket_end_slot", 6},
            {"proof_end_slot", 7}, {"first_ticket_percent", 5}, {"second_ticket_percent", 15},
            {"bootstrap_producers", bootstrap}}}});
    ClearVdfExtensionCache(); ClearWorkStateCache(); ClearForkCache();
    InitDB(directory.string(), true); GenerateGenesisBlock();
    const auto genesis = DBReadCurrentBlock();
    Branch main(genesis, wallets, 0, 5), alternate(genesis, wallets, 1, 6);
    const auto commit = [&](const ForkEntry& entry) {
        Require(DBCheckBlockUsers(entry.second) && DBCommitBlock(entry.first.hash, entry.second),
            "Two-stage fixture block was rejected");
    };
    for (unsigned offset = 0; offset < 3; ++offset) {
        commit(main.Add()); alternate.Add();
    }
    const auto ready = rules::ForSlot(main.state, main.state.startSlot + 3, legacy::config);
    const auto context = rules::TicketContextFor(ready, legacy::config);
    std::vector<rules::Announcement> announcements;
    for (unsigned seed = 8; seed < 256 && announcements.size() < 2; ++seed) {
        const auto wallet = Seeded(static_cast<std::uint8_t>(seed));
        if (!rules::ScoreAllowed(context, wallet.public_key, legacy::config.firstTicketPercent)) continue;
        election::Ticket ticket; ticket.context = context; ticket.publicKey = wallet.public_key;
        announcements.push_back(rules::MakeAnnouncement(ticket, wallet.private_key));
    }
    Require(announcements.size() == 2, "Two-stage recovery fixture could not select announcement identities");
    commit(main.Add({}, {announcements[0]}));
    Require(rules::FindAnnouncement(CurrentState(), announcements[0].publicKey), "Committed announcement was not stored");
    ClearVdfExtensionCache(); ClearWorkStateCache();
    Require(SameState(CurrentState(), main.state), "Cold replay lost the announcement or its collection stage");

    alternate.Add({}, {announcements[1]}); alternate.Add();
    QueueAncestors(alternate);
    std::vector<std::vector<std::uint8_t>> detached;
    Require(AdoptFork(alternate.blocks.back(), detached) == 1 && !detached.empty(),
        "Two-stage announcement fork was not adopted");
    Require(SameState(CurrentState(), alternate.state) &&
        !rules::FindAnnouncement(CurrentState(), announcements[0].publicKey) &&
        rules::FindAnnouncement(CurrentState(), announcements[1].publicKey),
        "Reorganization retained another branch's announcement");
    ClearForkCache(); ClearVdfExtensionCache(); ClearWorkStateCache();
    const auto saved = alternate.state;
    db.reset(); InitDB(directory.string(), true); GenerateGenesisBlock();
    Require(SameState(CurrentState(), saved), "Restart did not recover two-stage announcement state");

    while (alternate.state.blocksProduced < 8) commit(alternate.Add());
    Require(CurrentState().frozen && CurrentState().nextCommittee == legacy::config.bootstrapProducers &&
        !CurrentState().firstStageComplete, "Incomplete two-stage election did not retain the full committee");
    ClearVdfExtensionCache(); ClearWorkStateCache();
    Require(SameState(CurrentState(), alternate.state), "Replay changed two-stage finalization state");
    while (alternate.state.epoch == 0) commit(alternate.Add());
    Require(CurrentState().committee == legacy::config.bootstrapProducers && rules::AnnouncementCount(CurrentState()) == 0,
        "Next election reused old announcements or changed the fallback committee");
    db.reset(); ClearForkCache(); ClearVdfExtensionCache(); ClearWorkStateCache();
}

ForkEntry WrongProducer(const ForkEntry& entry, const Wallet& wrong) {
    auto block = entry.first;
    block.vdf->producer = wrong.public_key;
    block.merkleRoot = legacy::MerkleRoot(MerkleCompute(std::vector<election::Digest>{}), *block.vdf);
    (void)SerializeBlockALL(block);
    legacy::Sign(*block.vdf, block.hash, wrong.private_key);
    auto bytes = SerializeBlockALL(block);
    Require(VerifyBlock(bytes), "Wrong-producer fixture must retain valid block encoding and signatures");
    return {std::move(block), std::move(bytes)};
}

} // namespace

int main(int argc, char** argv) {
    try {
        Require(sodium_init() >= 0, "Sodium initialization failed");
        spdlog::set_level(spdlog::level::off);
        const auto directory = std::filesystem::path(argc > 1 ? argv[1] : "work-state-data") / std::to_string(GetSteadyTime());
        std::filesystem::create_directories(directory);
        std::vector<Wallet> wallets;
        for (std::uint8_t i = 1; i <= 7; ++i) wallets.push_back(Seeded(i));
        auto bootstrap = nlohmann::json::array();
        for (std::size_t i = 0; i < 5; ++i) bootstrap.push_back(U32ToHex(wallets[i].public_key));
        SetGenesisUsers({{"base_fee", 0}, {"accounts", nlohmann::json::array()},
            {"vdf", {{"enabled", true}, {"producer_rotation", true}, {"epoch_blocks", 10},
                {"consecutive_blocks", 2}, {"producer_timeout_slots", 2}, {"slot_ms", 200},
                {"start_time_ms", 200000}, {"fallback_slots", 20}, {"future_slots", 1}, {"producers", 5},
                {"iterations", chain::vdf_election::kMinIterations}, {"work_election", true},
                {"work_iterations", chain::vdf_election::kMinIterations}, {"work_groups", 4}, {"work_group_size", 8},
                {"commit_start_slot", 1}, {"commit_end_slot", 2}, {"reveal_end_slot", 3},
                {"ticket_end_slot", 4}, {"proof_end_slot", 5}, {"bootstrap_producers", bootstrap}}}});
        TestOwnTicketVerificationTiming();
        legacy::currentTimeMs = [] { return std::uint64_t{100000} * legacy::config.slotMs; };
        InitDB(directory.string(), true); GenerateGenesisBlock();
        const auto genesis = DBReadCurrentBlock();
        CheckTxCommittee(legacy::config.bootstrapProducers,wallets);
        TestUnresolvedCommitteeRelay(wallets);
        Branch main(genesis, wallets, 0, 5);
        for (unsigned i = 0; i < 31; ++i) {
            const auto& entry = main.Add();
            if (i==0) {
                const auto savedClock=legacy::currentTimeMs;
                const auto slot=entry.first.vdf->slot,version=ReadChainHead().version;
                legacy::currentTimeMs=[slot]{return slot*legacy::config.slotMs;};
                Require(FreshVdfProposal(entry.second,*entry.first.vdf,version),"Fresh own-turn proposal was discarded");
                Block parsed;std::vector<bool> checked;std::shared_ptr<rules::Delta> delta;
                Require(PrepareBlockVerification(entry.second,parsed,checked,delta),"Successor fixture failed authentication");
                auto waiting=TrackPendingSuccessor(parsed);
                Require(bool(waiting),"Authenticated successor was not tracked");
                const auto head=ReadChainHead();
                Require(pendingSuccessors.Wait(head.version,head.hash,1000,400),"Pending successor did not defer production");
                Require(!pendingSuccessors.Wait(head.version+1,head.hash,1001,400),"Another state version inherited successor wait");
                auto extra=TrackPendingSuccessor(parsed);
                Require(!pendingSuccessors.Wait(head.version,head.hash,1400,400),"Repeated successors extended the wait");
                waiting.reset();extra.reset();
                Require(!pendingSuccessors.Wait(head.version,head.hash,1401,400),"Finished successor retained its reservation");
                pendingSuccessors.Clear();
                parsed.vdf->producer=wallets[6].public_key;
                Require(!TrackPendingSuccessor(parsed),"Unauthorized producer suppressed takeover");
                parsed=entry.first;parsed.previousHash[0]^=1;
                Require(!TrackPendingSuccessor(parsed),"Another parent's successor suppressed takeover");
                const auto state=ReadWorkState(slot);
                const auto savedKey=vdfPublicKey;const bool savedReady=vdfIdentityReady;
                vdfIdentityReady=true;vdfPublicKey=entry.first.vdf->producer;
                UpdateWorkProductionPause(state,slot);
                Require(chain::work_compute::GetControl().Producing(),"Current producer did not pause Work");
                vdfPublicKey=wallets[6].public_key;UpdateWorkProductionPause(state,slot);
                Require(!chain::work_compute::GetControl().Producing(),"Ordinary node incorrectly paused Work");
                vdfPublicKey=savedKey;vdfIdentityReady=savedReady;
                legacy::currentTimeMs=[slot]{return (slot+legacy::config.producerTimeoutSlots+1)*legacy::config.slotMs;};
                Require(!FreshVdfProposal(entry.second,*entry.first.vdf,version),"Proposal survived another producer taking over");
                legacy::currentTimeMs=savedClock;
            }
            Require(DBCheckBlockUsers(entry.second), "Prepared Work block rejected");
            Require(DBCommitBlock(entry.first.hash, entry.second), "Work block commit failed");
            Require(SameState(CurrentState(), main.state), "Committed state differs from independent branch calculation");
            // A full block can arrive before its own 200 ms slot has ended.
            // Observing the next round must also tolerate a clock correction.
            std::uint64_t previewSlot = 0;
            const auto upcoming = ReadWorkState(entry.first.vdf->slot, &previewSlot);
            Require(previewSlot == entry.first.vdf->slot + 1 && upcoming.epoch == legacy::Epoch(entry.first.height + 1),
                    "Same-slot head did not produce a valid next-block preview");
            const auto corrected = ReadWorkState(entry.first.vdf->slot - 1, &previewSlot);
            Require(previewSlot == entry.first.vdf->slot + 1 && SameState(upcoming, corrected),
                    "Clock correction changed the next-block preview");
        }
        const auto mainHead = DBReadCurrentBlock();
        const auto savedMain = CurrentState();
        CheckTxCommittee(savedMain.committee,wallets);
        Require(savedMain.epoch == 3 && savedMain.committee == std::vector<election::PublicKey>{wallets[5].public_key},
                "Historical Work did not elect a new producer");
        {
            std::shared_lock lock(dbCommitMutex);
            Require(DBWorkAnchor(0) == main.Anchor(0), "Database historical digest differs from branch digest");
        }
        ClearVdfExtensionCache(); ClearWorkStateCache();
        Require(SameState(CurrentState(), savedMain), "Cold replay changed committee, random seed or producer turn");

        Branch alternate(genesis, wallets, 1, 6);
        for (unsigned i = 0; i < 32; ++i) alternate.Add();
        Require(alternate.hashes.at(21) == main.hashes.at(21) && alternate.hashes.at(23) != main.hashes.at(23),
                "Fork does not preserve its intended common prefix");
        Require(alternate.state.committee == std::vector<election::PublicKey>{wallets[6].public_key},
                "Alternative branch did not derive its own committee");

        QueueAncestors(alternate);
        auto invalidTip = WrongProducer(alternate.blocks.back(), wallets[0]);
        std::vector<std::vector<std::uint8_t>> detached;
        Require(AdoptFork(invalidTip, detached) == -1, "Invalid Work fork was accepted");
        Require(detached.empty() && DBReadCurrentBlock() == mainHead && SameState(CurrentState(), savedMain),
                "Failed fork leaked its committee or state into the canonical chain");
        ClearVdfExtensionCache(); ClearWorkStateCache();
        Require(SameState(CurrentState(), savedMain), "Failed fork changed persistent election records");
        ClearForkCache();

        QueueAncestors(alternate);
        Require(AdoptFork(alternate.blocks.back(), detached) == 1, "Valid Work fork was not adopted");
        Require(!detached.empty() && DBReadCurrentBlock() == alternate.blocks.back().first.hash &&
                SameState(CurrentState(), alternate.state), "Adopted fork retained old committee state");
        CheckTxCommittee(alternate.state.committee,wallets);
        ClearForkCache();
        const auto savedHead = DBReadCurrentBlock();
        const auto savedAlternate = CurrentState();
        db.reset(); InitDB(directory.string(), true); GenerateGenesisBlock();
        Require(DBReadCurrentBlock() == savedHead && SameState(CurrentState(), savedAlternate),
                "Database reopening did not recover the selected committee and producer turn");
        Require(CurrentState().committee == std::vector<election::PublicKey>{wallets[6].public_key},
                "Restart restored the wrong branch committee");
        CheckTxCommittee(CurrentState().committee,wallets);
        db.reset(); ClearForkCache();
        TestWorkBlockValidationReuse(directory / "validation-reuse",wallets);
        TestPreparedTicketBroadcastTiming(directory / "broadcast", wallets);
        TestTwoStageStateRecovery(directory / "two-stage", wallets);
        TestDeferredStateRecovery(directory / "deferred", wallets);
        std::cout << "Work state checks passed. Database: " << directory.string() << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Work state check failed: " << error.what() << '\n';
        return 1;
    }
}
