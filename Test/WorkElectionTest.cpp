#include "../Crypto/WorkElection.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <set>
#include <thread>

namespace {

using namespace chain::work_election;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

SecretKey MakeKey(std::uint8_t byte) {
    std::array<std::uint8_t, crypto_sign_SEEDBYTES> seed{};
    seed.fill(byte);
    PublicKey publicKey{}; SecretKey key{};
    Require(crypto_sign_seed_keypair(publicKey.data(), key.data(), seed.data()) == 0, "Key generation failed");
    return key;
}

PublicKey Public(const SecretKey& key) {
    PublicKey publicKey{};
    crypto_sign_ed25519_sk_to_pk(publicKey.data(), key.data());
    return publicKey;
}

Digest Anchor(std::uint64_t round) {
    Digest digest{};
    chain::vdf_election::detail::Write64(std::span(digest).first<8>(), round);
    digest.back() = 17;
    return digest;
}

void TestAsyncCache() {
    VerificationCache cache(2);Digest key{};key[0]=207;
    unsigned starts=0,callbacks=0;std::function<void(bool)> finish;
    auto start=[&](auto complete){++starts;finish=std::move(complete);};
    cache.CheckAsync(key,start,[&](bool valid){Require(valid,"Async owner result changed");++callbacks;});
    cache.CheckAsync(key,start,[&](bool valid){Require(valid,"Async duplicate result changed");++callbacks;});
    Require(starts==1&&callbacks==0,"Async duplicate blocked or started another verification");
    finish(true);finish(false);
    Require(callbacks==2&&cache.Size()==1,"Async completion was duplicated or not cached");
    cache.CheckAsync(key,start,[&](bool valid){Require(valid,"Async cache hit changed result");++callbacks;});
    Require(starts==1&&callbacks==3,"Successful async result was recomputed");
    ++key[0];
    cache.CheckAsync(key,start,[&](bool valid){Require(!valid,"Async failure changed result");++callbacks;});
    cache.Clear();finish(false);
    Require(callbacks==4&&cache.Size()==0,"Clear lost pending callback or retained failure");
    cache.CheckAsync(key,start,[&](bool valid){Require(valid,"Retry after async failure rejected");++callbacks;});
    finish(true);Require(starts==3&&callbacks==5,"Async failure prevented retry");
    ++key[0];
    const auto normal=std::make_shared<chain::compute::PriorityToken>(chain::compute::Priority::Election);
    const auto block=std::make_shared<chain::compute::PriorityToken>(chain::compute::Priority::Block);
    cache.CheckAsync(key,start,[&](bool){++callbacks;},normal);
    cache.CheckAsync(key,start,[&](bool){++callbacks;},block);
    Require(normal->Get()==chain::compute::Priority::Block,"Block duplicate did not promote owner verification");
    finish(true);Require(starts==4&&callbacks==7,"Promotion duplicated mathematical verification");
}

void TestAsyncTicket(const Ticket& ticket,const Context& context,const AnchorLookup& anchors,const SecretKey& key) {
    VerificationCache cache(2);ProofVerifier verifier;
    auto verify=[&](Ticket input,Context expected,AnchorLookup lookup) {
        auto result=std::make_shared<std::promise<bool>>();auto future=result->get_future();
        VerifyTicketAsync(std::make_shared<const Ticket>(std::move(input)),std::move(expected),std::move(lookup),
            [result](bool valid){result->set_value(valid);},&cache,&verifier,ProofPriority::Block);
        return future;
    };
    auto first=verify(ticket,context,anchors),duplicate=verify(ticket,context,anchors);
    Require(first.get()&&duplicate.get()&&cache.Size()==1,"Concurrent async ticket verification failed");
    auto changed=ticket;changed.signature[0]^=1;
    Require(!verify(changed,context,anchors).get(),"Async ticket ignored invalid signature");
    auto different=context;++different.targetEpoch;
    Require(!verify(ticket,different,anchors).get(),"Async cache ignored election context");
    const AnchorLookup forked=[anchors](std::uint64_t round,Digest& anchor){
        if(!anchors(round,anchor))return false;anchor[0]^=1;return true;
    };
    Require(!verify(ticket,context,forked).get(),"Async cache ignored historical branch");
    Require(VerifyTicket(ticket,context,anchors,nullptr,&cache,&verifier),"Synchronous caller could not reuse async result");
    changed=ticket;
    if (changed.context.proofVersion==kGroupVersion) changed.groups.front().proof.back()^=1;
    else changed.works.front().proof.back()^=1;
    SignTicket(changed,key);
    Require(!verify(changed,context,anchors).get(),"Async verification accepted invalid mathematical proof");
    auto result=std::make_shared<std::promise<bool>>();auto future=result->get_future();
    VerifyTicketAsync(std::make_shared<const Ticket>(ticket),context,anchors,
        [result](bool valid){result->set_value(valid);});
    Require(future.get(),"Async default verifier failed to finish");
}

void TestBeacon(const SecretKey& key) {
    BeaconContext context; context.chainId[0] = 7; context.targetEpoch = 21; context.anchor[0] = 9;
    Digest value{}; value.fill(41);
    const auto commit = CreateCommit(context, key, value);
    const auto reveal = CreateReveal(context, key, value);
    Require(VerifyCommit(commit, context), "Valid commitment rejected");
    Require(VerifyReveal(reveal, context, commit), "Valid reveal rejected");
    Commit decodedCommit; Reveal decodedReveal;
    Require(EncodeCommit(commit).size() == kBeaconBytes, "Commit width changed");
    Require(DecodeCommit(EncodeCommit(commit), decodedCommit) && decodedCommit == commit, "Commit roundtrip failed");
    Require(DecodeReveal(EncodeReveal(reveal), decodedReveal) && decodedReveal == reveal, "Reveal roundtrip failed");
    Require(!DecodeCommit(EncodeReveal(reveal), decodedCommit), "Reveal decoded as commit");

    auto changed = reveal; changed.value[4] ^= 1;
    Require(!VerifyReveal(changed, context, commit), "Changed revealed value accepted");
    SignReveal(changed, key);
    Require(!VerifyReveal(changed, context, commit), "Signed value not matching commitment accepted");
    changed = reveal; changed.signature[0] ^= 1;
    Require(!VerifyReveal(changed, context, commit), "Modified reveal signature accepted");
    auto changedCommit = commit; changedCommit.commitment[0] ^= 1;
    Require(!VerifyCommit(changedCommit, context), "Modified commitment accepted");
    SignCommit(changedCommit, key);
    Require(!VerifyReveal(reveal, context, changedCommit), "Reveal used another commitment");
    auto expected = context; ++expected.targetEpoch;
    Require(!VerifyCommit(commit, expected) && !VerifyReveal(reveal, expected, commit), "Cross-epoch beacon accepted");
    expected = context; expected.anchor[0] ^= 1;
    Require(!VerifyCommit(commit, expected), "Cross-branch commitment accepted");
    expected = context; expected.chainId[0] ^= 1;
    Require(!VerifyReveal(reveal, expected, commit), "Cross-chain reveal accepted");
    const auto another = CreateReveal(context, MakeKey(8), value);
    Require(!VerifyReveal(another, context, commit), "Another public key reused commitment");
    auto encoded = EncodeCommit(commit); encoded.push_back(0);
    Require(!DecodeCommit(encoded, decodedCommit), "Trailing commit bytes accepted");
}

void TestSampling(const SecretKey& key) {
    Context context; context.iterations = chain::vdf_election::kMinIterations;
    const auto publicKey = Public(key);
    for (std::uint64_t rounds = 0; rounds < 100; ++rounds) {
        context.matureRounds = rounds;
        for (std::uint8_t seed = 0; seed < 5; ++seed) {
            context.randomSeed[0] = seed;
            const auto groups = SampleGroups(context, publicKey);
            Require(groups == SampleGroups(context, publicKey), "Sampling is not deterministic");
            std::uint64_t previousEnd = 0; std::size_t count = 0;
            for (const auto& group : groups) {
                Require(group.start >= previousEnd && group.count > 0 && group.count <= 8,
                        "Sample groups overlap or have wrong size");
                Require(group.start < rounds && group.count <= rounds - group.start, "Sample exceeds mature history");
                previousEnd = group.start + group.count; count += group.count;
            }
            Require(count == std::min<std::uint64_t>(32, rounds), "Wrong number of sampled rounds");
            if (rounds >= 32) Require(groups.size() == 4, "Wrong full group count");
            if (rounds < 32 && rounds != 0)
                Require(groups.front().start == 0 && previousEnd == rounds, "Short history is not fully covered");
        }
    }
    context.matureRounds = std::numeric_limits<std::uint64_t>::max();
    context.groups = 4; context.groupSize = 1;
    const auto extreme = SampleGroups(context, publicKey);
    Require(extreme.size() == 4, "Large history sampling failed");
    for (std::size_t i = 0; i < extreme.size(); ++i) {
        Require(extreme[i].start < context.matureRounds, "Sample arithmetic overflow");
        if (i) Require(extreme[i - 1].start < extreme[i].start, "Duplicate sample");
    }
}

void TestTicket(const SecretKey& key) {
    Context context; context.chainId[0] = 3; context.targetEpoch = 9; context.anchor[0] = 33;
    context.randomSeed[0] = 64; context.matureRounds = 4;
    context.iterations = chain::vdf_election::kMinIterations; context.groups = 2; context.groupSize = 2;
    const auto publicKey = Public(key);
    std::vector<Work> history;
    Output previous{};
    for (std::uint64_t round = 0; round < context.matureRounds; ++round) {
        // Starting another independent segment is allowed. Only links inside
        // a sampled group are required, not an unbroken chain from genesis.
        if (round == 2) previous.fill(123);
        history.push_back(CreateWork(context.chainId, publicKey, round, Anchor(round), previous, context.iterations));
        previous = WorkOutput(history.back());
    }
    const WorkLookup workLookup = [&](std::uint64_t round, Work& work) {
        if (round >= history.size()) return false;
        work = history[round]; return true;
    };
    const AnchorLookup anchors = [](std::uint64_t round, Digest& digest) { digest = Anchor(round); return true; };
    const auto ticket = CreateTicket(context, key, workLookup);
    Require(VerifyTicketSignature(ticket), "Valid queue signature rejected");
    auto invalidSignature = ticket; invalidSignature.signature[0] ^= 1;
    Require(!VerifyTicketSignature(invalidSignature), "Invalid queue signature accepted");
    VerificationCache cache(2);
    Digest score{};
    Require(VerifyTicket(ticket, context, anchors, &score, &cache), "Valid grouped ticket rejected");
    Require(score == DeriveScore(context, publicKey), "Ticket score mismatch");
    Require(cache.Size() == 1, "Valid ticket not cached");
    Require(VerifyTicket(ticket, context, anchors, nullptr, &cache), "Cached ticket rejected");

    unsigned reads = 0;
    const AnchorLookup forked = [&](std::uint64_t round, Digest& digest) {
        ++reads; digest = Anchor(round); if (round == 2) digest[0] ^= 1; return true;
    };
    Require(!VerifyTicket(ticket, context, forked, nullptr, &cache) && reads > 0,
            "Cache reused ticket from different historical branch");
    const AnchorLookup unavailable = [](std::uint64_t, Digest&) { return false; };
    Require(!VerifyTicket(ticket, context, unavailable, nullptr, &cache), "Missing historical anchor accepted");

    auto modified = ticket; modified.works[1].previousOutput[7] ^= 1; SignTicket(modified, key);
    Require(!VerifyTicket(modified, context, anchors, nullptr, &cache), "Disconnected Work inside group accepted");
    modified = ticket; modified.works[1] = modified.works[0]; SignTicket(modified, key);
    Require(!VerifyTicket(modified, context, anchors), "Duplicate sampled Work accepted");
    modified = ticket; modified.works[0].proof.back() ^= 1;
    Require(!VerifyTicket(modified, context, anchors, nullptr, &cache), "Modified proof reused cached result");
    SignTicket(modified, key);
    Require(!VerifyTicket(modified, context, anchors, nullptr, &cache), "Signed invalid VDF accepted");
    modified = ticket; modified.signature[0] ^= 1;
    Require(!VerifyTicket(modified, context, anchors, nullptr, &cache), "Signature not bound to cache key");
    modified = ticket; modified.publicKey = Public(MakeKey(91)); SignTicket(modified, MakeKey(91));
    Require(!VerifyTicket(modified, context, anchors), "VDF work reused under another public key");
    modified = ticket; modified.works[0].anchor[0] ^= 1; SignTicket(modified, key);
    Require(!VerifyTicket(modified, context, anchors), "Peer-supplied historical anchor trusted");

    auto expected = context; ++expected.targetEpoch;
    Require(!VerifyTicket(ticket, expected, anchors, nullptr, &cache), "Context not rechecked before cache");
    expected = context; ++expected.iterations;
    Require(!VerifyTicket(ticket, expected, anchors), "Wrong VDF work difficulty accepted");
    expected = context; expected.chainId[0] ^= 1;
    Require(!VerifyTicket(ticket, expected, anchors), "Wrong chain accepted");

    Ticket decoded;
    auto bytes = EncodeTicket(ticket);
    Require(bytes.size() == kTicketHeaderBytes + 4 * kWorkBytes + crypto_sign_BYTES, "Ticket length mismatch");
    Require(DecodeTicket(bytes, decoded) && decoded == ticket, "Ticket codec roundtrip failed");
    Require(VerifyTicket(decoded, context, anchors), "Decoded ticket rejected");
    const auto saved = decoded;
    bytes.push_back(0);
    Require(!DecodeTicket(bytes, decoded) && decoded == saved, "Trailing bytes changed decoded output");
    bytes = EncodeTicket(ticket); bytes[4] = 2;
    Require(!DecodeTicket(bytes, decoded), "Wrong ticket version accepted");
    bytes = EncodeTicket(ticket); bytes.resize(kTicketHeaderBytes - 1);
    Require(!DecodeTicket(bytes, decoded), "Truncated ticket accepted");

    Work decodedWork;
    Require(EncodeWork(history[0]).size() == kEncodedWorkBytes, "Stored Work length changed");
    Require(DecodeWork(EncodeWork(history[0]), decodedWork) && decodedWork == history[0], "Work codec failed");
    Require(VerifyWork(context.chainId, publicKey, decodedWork, context.iterations), "Stored Work verification failed");
    auto wrongAnchor = Anchor(0); wrongAnchor[0] ^= 1;
    Require(!VerifyWork(decodedWork, context.chainId, publicKey, wrongAnchor, context.iterations), "Wrong expected anchor accepted");

    // The default four-by-eight scheme checks all available history at startup.
    Context shortContext = context; shortContext.groups = 4; shortContext.groupSize = 8; shortContext.matureRounds = 2;
    const auto shortTicket = CreateTicket(shortContext, key, workLookup);
    Require(shortTicket.works.size() == 2 && VerifyTicket(shortTicket, shortContext, anchors), "Short history ticket rejected");
    Context empty = shortContext; empty.matureRounds = 0;
    Ticket bootstrap; bootstrap.context = empty; bootstrap.publicKey = publicKey; SignTicket(bootstrap, key);
    Require(!VerifyTicket(bootstrap, empty, anchors), "Bootstrap admitted zero-Work ticket");
    bool threw = false;
    try { (void)CreateTicket(empty, key, workLookup); } catch (const std::invalid_argument&) { threw = true; }
    Require(threw, "Created zero-Work ticket");
    Require(!DecodeTicket(EncodeTicket(bootstrap), decoded), "Decoded zero-Work ticket");
}

void TestCacheCoalescing() {
    VerificationCache cache(2); Digest key{}; key[0] = 4;
    std::promise<void> enteredPromise, releasePromise;
    auto entered = enteredPromise.get_future(); auto release = releasePromise.get_future().share();
    std::atomic<unsigned> calls{0};
    auto first = std::async(std::launch::async, [&] {
        return cache.Check(key, [&] { ++calls; enteredPromise.set_value(); release.wait(); return true; });
    });
    entered.wait();
    auto second = std::async(std::launch::async, [&] { return cache.Check(key, [&] { ++calls; return true; }); });
    releasePromise.set_value();
    Require(first.get() && second.get() && calls == 1, "Concurrent cached work not coalesced");
    for (unsigned i = 5; i < 12; ++i) {
        key[0] = static_cast<std::uint8_t>(i);
        Require(cache.Check(key, [] { return true; }), "Cache insertion failed");
        Require(cache.Size() <= 2, "Verification cache exceeded capacity");
    }
    key[0] = 90;
    Require(!cache.Check(key, [] { return false; }), "Failed proof accepted by cache");
    Require(cache.Check(key, [] { return true; }), "Failed result retained in cache");

    VerificationCache clearing(2);
    std::promise<void> startedPromise, finishPromise;
    auto started = startedPromise.get_future(); auto finish = finishPromise.get_future().share();
    auto owner = std::async(std::launch::async, [&] {
        return clearing.Check(key, [&] { startedPromise.set_value(); finish.wait(); return true; });
    });
    started.wait();
    clearing.Clear();
    Require(clearing.Size() == 0, "Clear retained cache entries");
    finishPromise.set_value();
    Require(owner.get() && clearing.Size() == 0, "Clearing interrupted or republished an in-flight result");
}

void TestParallelExecutor() {
    ProofVerifier verifier;
    Require(verifier.VerifyGroups(0, {}), "Empty proof batch rejected");
    Require(!verifier.VerifyGroups(1, {}), "Missing proof verifier accepted");
    std::mutex mutex;
    std::condition_variable ready;
    std::set<std::thread::id> threads;
    std::array<unsigned, 4> calls{};
    unsigned firstGroups = 0;
    const auto caller = std::this_thread::get_id();
    Require(verifier.VerifyGroups(4, [&](std::size_t group) {
        std::unique_lock lock(mutex);
        ++calls[group]; threads.insert(std::this_thread::get_id());
        if (group < 2) {
            ++firstGroups; ready.notify_all();
            if (!ready.wait_for(lock, std::chrono::seconds(2), [&] { return firstGroups == 2; })) return false;
        }
        return true;
    }), "Two proof workers did not process independent groups concurrently");
    Require(threads.size() == 2 && !threads.count(caller), "Proof batch did not use exactly two worker threads");
    Require(std::all_of(calls.begin(), calls.end(), [](unsigned count) { return count == 1; }),
            "Proof group was skipped or processed twice");
    std::atomic<unsigned> completed{0};
    Require(!verifier.VerifyGroups(4, [&](std::size_t group) {
        ++completed;
        if (group == 1) throw std::runtime_error("test proof failure");
        return true;
    }) && completed == 4, "Exception did not fail and finish the proof batch");
    Require(verifier.VerifyGroups(4, [](std::size_t) { return true; }), "Executor not reusable after exception");
    Require(!verifier.VerifyGroups(4, [](std::size_t group) { return group != 3; }), "Invalid group accepted");
    Require(verifier.VerifyGroups(2, [&](std::size_t) {
        return verifier.VerifyGroups(2, [](std::size_t) { return true; }, ProofPriority::Block);
    }), "Nested block verification failed");
    Require(!verifier.VerifyGroups(1, [&](std::size_t) {
        return verifier.VerifyGroups(1, [](std::size_t) -> bool { throw std::runtime_error("nested failure"); },
                                     ProofPriority::Block);
    }), "Nested block exception was not returned as failure");
    auto valid = std::async(std::launch::async, [&] {
        return verifier.VerifyGroups(4, [](std::size_t) { return true; });
    });
    auto invalid = std::async(std::launch::async, [&] {
        return verifier.VerifyGroups(4, [](std::size_t group) { return group != 2; });
    });
    Require(valid.get() && !invalid.get(), "Concurrent callers mixed proof batch results");
}

void TestBlockPriority(bool throwInBlock) {
    ProofVerifier verifier;
    std::promise<void> enteredPromise, releasePromise, releaseSecondPromise;
    auto entered = enteredPromise.get_future();
    auto release = releasePromise.get_future().share();
    auto releaseSecond = releaseSecondPromise.get_future().share();
    std::atomic<unsigned> running{0};
    std::vector<unsigned> order;
    std::mutex orderMutex;
    std::future<bool> first, normal, block;
    // Declared after the futures: on every failure the gate opens before any
    // async future is destroyed and joins its caller.
    struct OpenGate {
        std::promise<void>& promise;
        bool opened = false;
        void Open() { if (!opened) { opened = true; promise.set_value(); } }
        ~OpenGate() { Open(); }
    } gate{releasePromise}, secondGate{releaseSecondPromise};
    const auto waitPending = [&](ProofPriority priority) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            if (verifier.Pending(priority) == 1) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    first = std::async(std::launch::async, [&] {
        return verifier.VerifyGroups(2, [&](std::size_t group) {
            if (++running == 2) enteredPromise.set_value();
            if (group == 0) release.wait(); else releaseSecond.wait();
            return true;
        });
    });
    Require(entered.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
            "First proof batch did not occupy both workers");
    normal = std::async(std::launch::async, [&] {
        return verifier.VerifyGroups(1, [&](std::size_t) {
            std::lock_guard lock(orderMutex); order.push_back(1); return true;
        });
    });
    Require(waitPending(ProofPriority::Normal), "Ordinary ticket did not queue behind active batch");
    block = std::async(std::launch::async, [&] {
        return verifier.VerifyGroups(1, [&](std::size_t) {
            std::lock_guard lock(orderMutex); order.push_back(2);
            if (throwInBlock) throw std::runtime_error("priority block failure");
            return true;
        }, ProofPriority::Block);
    });
    Require(waitPending(ProofPriority::Block), "Block ticket did not queue after ordinary ticket");
    // Leave one worker occupied. The other must select the waiting block and
    // then the ordinary ticket, making dispatch order deterministic.
    gate.Open();
    Require(block.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
            normal.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
            "Free compute worker did not process pending tickets");
    secondGate.Open();
    const bool firstResult = first.get(), normalResult = normal.get(), blockResult = block.get();
    Require(firstResult && normalResult && blockResult == !throwInBlock, "Priority batch result changed");
    Require(order == std::vector<unsigned>({2, 1}), "Waiting ordinary ticket ran before a later block");
    Require(verifier.Pending(ProofPriority::Normal) == 0 && verifier.Pending(ProofPriority::Block) == 0,
            "Priority wait counters were not released");
    Require(verifier.VerifyGroups(2, [](std::size_t) { return true; }), "Executor unusable after priority batch");
}

void TestParallelTicket(const SecretKey& key) {
    Context context; context.chainId[0] = 43; context.targetEpoch = 34; context.anchor[0] = 14;
    context.randomSeed[0] = 29; context.matureRounds = 32;
    context.iterations = chain::vdf_election::kMinIterations;
    const auto publicKey = Public(key);
    std::vector<Work> history;
    Output previous{};
    for (std::uint64_t round = 0; round < context.matureRounds; ++round) {
        history.push_back(CreateWork(context.chainId, publicKey, round, Anchor(round), previous, context.iterations));
        previous = WorkOutput(history.back());
    }
    const auto ticket = CreateTicket(context, key, [&](std::uint64_t round, Work& work) {
        if (round >= history.size()) return false;
        work = history[round]; return true;
    });
    const AnchorLookup anchors = [](std::uint64_t round, Digest& digest) { digest = Anchor(round); return true; };
    Require(ticket.works.size() == 32 && SampleGroups(context, publicKey).size() == 4,
            "Parallel fixture is not four groups of eight");
    ProofVerifier verifier;
    Digest serialScore{}, parallelScore{};
    Require(VerifyTicket(ticket, context, anchors, &serialScore), "Serial 32-proof ticket rejected");
    VerificationCache cache(2);
    Require(VerifyTicket(ticket, context, anchors, &parallelScore, &cache, &verifier), "Parallel 32-proof ticket rejected");
    Require(serialScore == parallelScore && cache.Size() == 1, "Parallel verification changed score or cache");
    Require(VerifyTicket(ticket, context, anchors, nullptr, &cache, &verifier), "Parallel cached ticket rejected");
    for (std::size_t group = 0; group < 4; ++group) {
        auto invalid = ticket;
        invalid.works[group * 8].proof.back() ^= 1;
        SignTicket(invalid, key);
        Require(!VerifyTicket(invalid, context, anchors, nullptr, &cache, &verifier),
                "Parallel verification accepted an invalid group");
        Require(cache.Size() == 1, "Invalid proof added a ticket cache entry");
    }
    auto invalid = ticket; invalid.signature[0] ^= 1;
    Require(!VerifyTicket(invalid, context, anchors, nullptr, &cache, &verifier), "Parallel verification ignored signature");
    invalid = ticket; invalid.works[1].previousOutput[0] ^= 1; SignTicket(invalid, key);
    Require(!VerifyTicket(invalid, context, anchors, nullptr, &cache, &verifier), "Parallel verification ignored group connection");
    const AnchorLookup forked = [](std::uint64_t round, Digest& digest) {
        digest = Anchor(round); if (round == 16) digest[0] ^= 1; return true;
    };
    Require(!VerifyTicket(ticket, context, forked, nullptr, &cache, &verifier), "Parallel cache accepted changed history");
    auto otherContext = context; ++otherContext.targetEpoch;
    Require(!VerifyTicket(ticket, otherContext, anchors, nullptr, &cache, &verifier), "Parallel cache accepted changed round");
    Require(VerifyTicket(ticket, context, anchors, nullptr, nullptr, &verifier), "Parallel executor unusable after failed tickets");
    Require(VerifyTicket(ticket, context, anchors, nullptr, nullptr, &verifier, ProofPriority::Block),
            "Block-priority real ticket rejected");
    auto first = std::async(std::launch::async, [&] {
        return VerifyTicket(ticket, context, anchors, nullptr, nullptr, &verifier);
    });
    auto second = std::async(std::launch::async, [&] {
        return VerifyTicket(ticket, context, anchors, nullptr, nullptr, &verifier);
    });
    Require(first.get() && second.get(), "Concurrent real proof callers failed");
}

void TestGroupTicket(const SecretKey& key) {
    Context context; context.chainId[0] = 83; context.targetEpoch = 34; context.anchor[0] = 21;
    context.randomSeed[0] = 45; context.matureRounds = 32; context.proofVersion = kGroupVersion;
    context.iterations = chain::vdf_election::kMinIterations;
    const auto publicKey = Public(key);
    for (std::uint64_t rounds = 0; rounds < 100; ++rounds) {
        auto sampleContext = context; sampleContext.matureRounds = rounds;
        const auto sampled = SampleGroups(sampleContext, publicKey);
        Require(sampled.size() == std::min<std::uint64_t>(4, rounds / 8), "Fixed sample count includes unfinished group");
        std::uint64_t previousEnd = 0;
        for (const auto& group : sampled) {
            Require(group.start % 8 == 0 && group.count == 8 && group.start >= previousEnd &&
                    group.start + group.count <= rounds, "Fixed sample alignment or maturity invalid");
            previousEnd = group.start + group.count;
        }
        Require(sampled == SampleGroups(sampleContext, publicKey), "Fixed sampling changed across calls");
    }
    std::vector<OutputRecord> records;
    std::vector<Group> groups;
    Output previous{};
    for (std::uint64_t round = 0; round < context.matureRounds; ++round) {
        records.push_back(CreateOutput(context.chainId, publicKey, round, Anchor(round), previous, context.iterations));
        previous = records.back().output;
        if ((round + 1) % 8 == 0)
            groups.push_back(CreateGroup(context.chainId, publicKey, round / 8,
                std::span<const OutputRecord>(records).last(8), context.iterations));
    }
    const GroupLookup groupLookup = [&](std::uint64_t index, Group& group) {
        if (index >= groups.size()) return false;
        group = groups[index]; return true;
    };
    const AnchorLookup anchors = [](std::uint64_t round, Digest& digest) { digest = Anchor(round); return true; };
    const auto ticket = CreateTicket(context, key, {}, groupLookup);
    TestAsyncTicket(ticket,context,anchors,key);
    Require(ticket.works.empty() && ticket.groups.size() == 4 && TicketSampleCount(ticket) == 32 &&
            TicketProofCount(ticket) == 4 && EncodedTicketSize(ticket) == 5290, "Grouped ticket dimensions invalid");
    Digest anchor{}, serialScore{}, parallelScore{};
    for (std::uint64_t round = 0; round < 32; ++round)
        Require(TicketAnchor(ticket, round, anchor) && anchor == Anchor(round), "Grouped anchor lookup failed");
    Require(!TicketAnchor(ticket, 32, anchor), "Anchor lookup exceeded group history");
    Require(VerifyTicket(ticket, context, anchors, &serialScore), "Valid fixed-group ticket rejected");
    ProofVerifier verifier;
    VerificationCache cache(2);
    Require(VerifyTicket(ticket, context, anchors, &parallelScore, &cache, &verifier, ProofPriority::Block),
            "Parallel fixed-group ticket rejected");
    Require(serialScore == parallelScore && cache.Size() == 1, "Grouped score or cache mismatch");
    Require(VerifyTicket(ticket, context, anchors, nullptr, &cache, &verifier), "Grouped cache reuse failed");
    const AnchorLookup forked = [](std::uint64_t round, Digest& digest) {
        digest = Anchor(round); if (round == 15) digest[0] ^= 1; return true;
    };
    Require(!VerifyTicket(ticket, context, forked, nullptr, &cache, &verifier), "Grouped cache ignored historical anchor");
    auto oldContext = context; oldContext.proofVersion = kVersion;
    Require(!VerifyTicket(ticket, oldContext, anchors, nullptr, &cache, &verifier), "Version 2 ticket accepted in old context");
    auto changed = ticket; changed.groups[1] = changed.groups[0]; SignTicket(changed, key);
    Require(!VerifyTicket(changed, context, anchors), "Duplicate fixed group accepted");
    changed = ticket; std::swap(changed.groups[0], changed.groups[1]); SignTicket(changed, key);
    Require(!VerifyTicket(changed, context, anchors), "Reordered fixed groups accepted");
    changed = ticket; changed.groups.pop_back(); SignTicket(changed, key);
    Require(!VerifyTicket(changed, context, anchors), "Missing sampled group accepted");
    changed = ticket; changed.groups[1].previousOutput[0] ^= 1; SignTicket(changed, key);
    Require(!VerifyTicket(changed, context, anchors), "Disconnected adjacent fixed groups accepted");
    changed = ticket; changed.groups[0].previousOutput[0] ^= 1; SignTicket(changed, key);
    Require(!VerifyTicket(changed, context, anchors), "Nonzero genesis Work predecessor accepted");
    for (std::size_t index = 0; index < groups.size(); ++index) {
        changed = ticket; changed.groups[index].proof.back() ^= 1; SignTicket(changed, key);
        Require(!VerifyTicket(changed, context, anchors, nullptr, &cache, &verifier), "Invalid group proof accepted");
        Require(cache.Size() == 1, "Invalid group proof retained in ticket cache");
    }
    changed = ticket; changed.groups[0].outputs[3] = changed.groups[0].outputs[4]; SignTicket(changed, key);
    Require(!VerifyTicket(changed, context, anchors), "Modified internal grouped output accepted");
    changed = ticket; changed.context.chainId[0] ^= 1; SignTicket(changed, key);
    Require(!VerifyTicket(changed, changed.context, anchors), "Grouped proof reused on different chain");
    changed = ticket; ++changed.context.iterations; SignTicket(changed, key);
    Require(!VerifyTicket(changed, changed.context, anchors), "Grouped proof reused with different iterations");
    const auto otherKey = MakeKey(91);
    changed = ticket; changed.publicKey = Public(otherKey); SignTicket(changed, otherKey);
    Require(!VerifyTicket(changed, context, anchors), "Grouped proof reused by another identity");
    changed = ticket; changed.signature[0] ^= 1;
    Require(!VerifyTicket(changed, context, anchors, nullptr, &cache), "Grouped signature ignored");
    changed = ticket; changed.works.emplace_back();
    Require(!VerifyTicket(changed, context, anchors) && !VerifyTicketSignature(changed), "Mixed ticket payload accepted");
    bool rejected = false;
    try { (void)EncodeTicket(changed); } catch (const std::invalid_argument&) { rejected = true; }
    Require(rejected, "Mixed ticket payload encoded");
    changed = ticket; changed.groups.clear(); SignTicket(changed, key);
    Require(!VerifyTicket(changed, context, anchors), "Empty grouped ticket accepted");

    Ticket decoded;
    auto bytes = EncodeTicket(ticket);
    Require(bytes.size() == 5290 && bytes[4] == 2 && bytes[5] == 0, "Grouped ticket encoding width or version changed");
    Require(DecodeTicket(bytes, decoded) && decoded == ticket, "Grouped ticket roundtrip failed");
    Require(VerifyTicket(decoded, context, anchors, nullptr, &cache), "Decoded grouped ticket rejected");
    const auto saved = decoded;
    bytes.push_back(0);
    Require(!DecodeTicket(bytes, decoded) && decoded == saved, "Trailing group ticket bytes accepted");
    bytes = EncodeTicket(ticket); bytes[4] = 1;
    Require(!DecodeTicket(bytes, decoded), "Grouped payload decoded as old version");
    bytes[4] = 3;
    Require(!DecodeTicket(bytes, decoded), "Unknown ticket version accepted");
    bytes = EncodeTicket(ticket); bytes[kTicketHeaderBytes - 4] = 0;
    Require(!DecodeTicket(bytes, decoded), "Zero encoded group count accepted");
    bytes = EncodeTicket(ticket); bytes.resize(bytes.size() - 1);
    Require(!DecodeTicket(bytes, decoded), "Truncated grouped ticket accepted");
    Require(!DecodeTicket(EncodeTicket(changed), decoded), "Empty encoded grouped ticket accepted");

    OutputRecord decodedOutput;
    auto outputBytes = EncodeOutputRecord(records[7]);
    Require(outputBytes.size() == 246 && outputBytes[4] == 2 &&
            DecodeOutputRecord(outputBytes, decodedOutput) && decodedOutput == records[7], "Output record roundtrip failed");
    outputBytes[4] = 1;
    Require(!DecodeOutputRecord(outputBytes, decodedOutput), "Wrong output record version accepted");
    outputBytes = EncodeOutputRecord(records[7]); outputBytes.push_back(0);
    Require(!DecodeOutputRecord(outputBytes, decodedOutput), "Trailing output bytes accepted");
    Group decodedGroup;
    auto groupBytes = EncodeGroup(groups[0]);
    Require(groupBytes.size() == 1270 && groupBytes[4] == 2 &&
            DecodeGroup(groupBytes, decodedGroup) && decodedGroup == groups[0], "Group record roundtrip failed");
    Require(VerifyGroup(decodedGroup, context.chainId, publicKey, context.iterations), "Persisted group rejected");
    groupBytes[4] = 1;
    Require(!DecodeGroup(groupBytes, decodedGroup), "Wrong group record version accepted");
    groupBytes = EncodeGroup(groups[0]); groupBytes.push_back(0);
    Require(!DecodeGroup(groupBytes, decodedGroup), "Trailing group bytes accepted");
    groupBytes = EncodeGroup(groups[0]); std::fill(groupBytes.begin() + 6, groupBytes.begin() + 14, 0xff);
    Require(!DecodeGroup(groupBytes, decodedGroup), "Overflowing group index decoded");
    auto invalidGroup = groups[0]; ++invalidGroup.index;
    Require(!VerifyGroup(invalidGroup, context.chainId, publicKey, context.iterations), "Group proof accepted for another index");
    rejected = false;
    try { (void)CreateGroup(context.chainId, publicKey, 0, std::span<const OutputRecord>(records).subspan(1, 8), context.iterations); }
    catch (const std::invalid_argument&) { rejected = true; }
    Require(rejected, "Nonaligned records produced fixed group");
    rejected = false;
    try { (void)CreateGroup(context.chainId, publicKey, 0, std::span<const OutputRecord>{}, context.iterations); }
    catch (const std::invalid_argument&) { rejected = true; }
    Require(rejected, "Empty records produced fixed group");
    for (std::uint64_t rounds : {std::uint64_t(7), std::uint64_t(8), std::uint64_t(31)}) {
        auto shortContext = context; shortContext.matureRounds = rounds;
        if (rounds < 8) {
            rejected = false;
            try { (void)CreateTicket(shortContext, key, {}, groupLookup); }
            catch (const std::invalid_argument&) { rejected = true; }
            Require(rejected, "Unfinished history produced a ticket");
        } else {
            const auto partial = CreateTicket(shortContext, key, {}, groupLookup);
            Require(partial.groups.size() == rounds / 8 && VerifyTicket(partial, shortContext, anchors),
                    "Complete groups in short history rejected");
        }
    }
}


void TestConfigurableGroupSampling(const SecretKey& key) {
    Context context; context.proofVersion = kGroupVersion;
    const auto publicKey = Public(key);
    for (const std::uint32_t size : {1U, 7U, 16U, 32U, 64U}) {
        context.groupSize = size;
        for (const std::uint32_t count : {1U, 3U, 4U, 32U}) {
            context.groups = count;
            if (std::uint64_t(count) * size > kMaxWorks) {
                Require(!detail::ValidContext(context), "Oversized sampling context accepted");
                continue;
            }
            for (const std::uint64_t rounds : {std::uint64_t(0), std::uint64_t(size - 1),
                    std::uint64_t(size), std::uint64_t(size) * count - 1,
                    std::uint64_t(size) * count, std::uint64_t(10000),
                    std::numeric_limits<std::uint64_t>::max()}) {
                context.matureRounds = rounds;
                const auto sampled = SampleGroups(context, publicKey);
                Require(sampled.size() == std::min<std::uint64_t>(count, rounds / size),
                        "Configurable group count mismatch");
                std::uint64_t previousEnd = 0;
                for (const auto& group : sampled) {
                    Require(group.count == size && group.start % size == 0 &&
                        group.start >= previousEnd && group.start < rounds && group.count <= rounds - group.start,
                        "Configurable sample exceeds complete aligned history");
                    previousEnd = group.start + group.count;
                }
                Require(sampled == SampleGroups(context, publicKey), "Configurable sampling is not deterministic");
            }
        }
        Group group; group.index = 3;
        group.anchors.resize(size); group.outputs.resize(size);
        for (std::size_t i = 0; i < size; ++i) {
            group.anchors[i] = Anchor(3 * size + i);
            group.outputs[i].front() = static_cast<std::uint8_t>(i);
        }
        auto bytes = EncodeGroup(group);
        Require(bytes.size() == EncodedGroupSize(size) && bytes.size() == 214 + 132 * size,
            "Configurable group encoded size mismatch");
        Group decoded;
        Require(DecodeGroup(bytes, decoded) && decoded == group, "Configurable group record roundtrip failed");
        const auto saved = decoded;
        bytes.pop_back();
        Require(!DecodeGroup(bytes, decoded) && decoded == saved, "Truncated variable group changed destination");
        bytes = EncodeGroup(group); bytes.push_back(0);
        Require(!DecodeGroup(bytes, decoded) && decoded == saved, "Trailing variable group bytes accepted");
        group.outputs.pop_back();
        Require(!VerifyGroup(group, context.chainId, publicKey, context.iterations),
                "Unequal group vectors accepted");
        bool rejected = false;
        try { (void)EncodeGroup(group); } catch (const std::invalid_argument&) { rejected = true; }
        Require(rejected, "Unequal group vectors encoded");
    }
    for (const auto size : {std::size_t(0), kMaxGroupSize + 1, std::numeric_limits<std::size_t>::max()}) {
        bool rejected = false;
        try { (void)EncodedGroupSize(size); } catch (const std::invalid_argument&) { rejected = true; }
        Require(rejected, "Unbounded encoded group size accepted");
    }
    Require(kEncodedGroupBytes == 1270 && kGroupBytes == 1264 &&
            kMaxEncodedGroupBytes == EncodedGroupSize(64), "Default group codec constants changed");
}

void TestConfigurableGroupTicket(const SecretKey& key, std::uint32_t count, std::uint32_t size) {
    Context context; context.chainId[0] = 83; context.targetEpoch = 103; context.anchor[0] = 21;
    context.randomSeed[0] = 45; context.groups = count; context.groupSize = size;
    context.matureRounds = std::uint64_t(count) * size; context.proofVersion = kGroupVersion;
    context.iterations = chain::vdf_election::kMinIterations;
    const auto publicKey = Public(key);
    std::vector<OutputRecord> records;
    std::vector<Group> groups;
    Output previous{};
    for (std::uint64_t round = 0; round < context.matureRounds; ++round) {
        records.push_back(CreateOutput(context.chainId, publicKey, round, Anchor(round), previous, context.iterations));
        previous = records.back().output;
        if ((round + 1) % size == 0)
            groups.push_back(CreateGroup(context.chainId, publicKey, round / size,
                std::span<const OutputRecord>(records).last(size), context.iterations));
    }
    const GroupLookup lookup = [&](std::uint64_t index, Group& group) {
        if (index >= groups.size()) return false;
        group = groups[index]; return true;
    };
    const AnchorLookup anchors = [](std::uint64_t round, Digest& digest) { digest = Anchor(round); return true; };
    const auto ticket = CreateTicket(context, key, {}, lookup);
    Require(ticket.groups.size() == count && TicketSampleCount(ticket) == std::size_t(count) * size &&
        TicketProofCount(ticket) == count, "Configurable ticket dimensions mismatch");
    Digest anchor{};
    for (std::uint64_t round = 0; round < context.matureRounds; ++round)
        Require(TicketAnchor(ticket, round, anchor) && anchor == Anchor(round), "Configurable anchor lookup failed");
    Require(!TicketAnchor(ticket, context.matureRounds, anchor), "Configurable anchor lookup exceeded history");
    ProofVerifier verifier;
    VerificationCache cache;
    Require(VerifyTicket(ticket, context, anchors, nullptr, &cache, &verifier), "Valid variable group ticket rejected");
    const auto bytes = EncodeTicket(ticket);
    Require(bytes.size() == EncodedTicketSize(ticket) && bytes.size() ==
        kTicketHeaderBytes + count * GroupBytes(size) + crypto_sign_BYTES, "Variable ticket encoded size mismatch");
    Ticket decoded;
    Require(DecodeTicket(bytes, decoded) && decoded == ticket && VerifyTicketSignature(decoded),
        "Variable ticket codec changed signature");
    Require(VerifyTicket(decoded, context, anchors, nullptr, &cache), "Variable ticket cache lookup failed");
    auto changed = ticket; changed.groups[0].outputs.pop_back();
    Require(!VerifyTicketSignature(changed) && !VerifyTicket(changed, context, anchors),
        "Wrong group vector length accepted in ticket");
    bool rejected = false;
    try { (void)EncodeTicket(changed); } catch (const std::invalid_argument&) { rejected = true; }
    Require(rejected, "Wrong group vector length encoded in ticket");
    changed = ticket; changed.groups[0].proof.back() ^= 1; SignTicket(changed, key);
    Require(!VerifyTicket(changed, context, anchors, nullptr, &cache, &verifier), "Invalid variable proof accepted");
    changed = ticket; changed.groups[0].outputs.back()[0] ^= 1; SignTicket(changed, key);
    Require(!VerifyTicket(changed, context, anchors, nullptr, &cache), "Modified variable output accepted");
    auto invalidBytes = bytes; invalidBytes.push_back(0);
    Require(!DecodeTicket(invalidBytes, decoded), "Trailing variable ticket bytes accepted");
    invalidBytes = bytes; invalidBytes[kTicketHeaderBytes - 4 - 32 - 4] = static_cast<std::uint8_t>(size + 1);
    Require(!DecodeTicket(invalidBytes, decoded), "Ticket encoded with incompatible group length accepted");
    auto fewer = context; --fewer.groups;
    Require(!VerifyTicket(ticket, fewer, anchors), "Ticket reused with a different group count");
    auto shorter = context; --shorter.groupSize;
    Require(!VerifyTicket(ticket, shorter, anchors), "Ticket reused with a different group length");
    rejected = false;
    try {
        (void)CreateTicket(context, key, {}, [&](std::uint64_t index, Group& group) {
            if (!lookup(index, group)) return false;
            group.anchors.pop_back(); return true;
        });
    } catch (const std::invalid_argument&) { rejected = true; }
    Require(rejected, "Local group length mismatch produced a ticket");
}

} // namespace

int main() {
    try {
        Require(sodium_init() >= 0, "libsodium initialization failed");
        const auto key = MakeKey(42);
        TestBeacon(key); TestSampling(key); TestTicket(key); TestCacheCoalescing();TestAsyncCache();
        TestParallelExecutor(); TestBlockPriority(false); TestBlockPriority(true); TestParallelTicket(key); TestGroupTicket(key);
        TestConfigurableGroupSampling(key); TestConfigurableGroupTicket(key, 2, 3); TestConfigurableGroupTicket(key, 3, 32);
        std::cout << "Work election checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Work election check failed: " << error.what() << '\n';
        return 1;
    }
}
