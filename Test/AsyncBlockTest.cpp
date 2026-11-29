#include "../Transaction/Block.h"

#include <filesystem>
#include <future>
#include <iostream>

using namespace std;
namespace consensus = chain::vdf_consensus;
namespace work = chain::work_election;
namespace rules = chain::work_consensus;

namespace {
size_t checks = 0;
void Require(bool value, const char* message) {
    if (!value) throw runtime_error(message);
    ++checks;
}

struct Completion {
    struct Result { unique_ptr<VerifiedBlock> block; exception_ptr error; };
    promise<Result> result;
    future<Result> ready = result.get_future();
    atomic<unsigned> calls{0};
};

void Start(const shared_ptr<Completion>& completed, vector<uint8_t> bytes) {
    VerifyBlockAsync(std::move(bytes), [completed](unique_ptr<VerifiedBlock> block, exception_ptr error) {
        if (completed->calls.fetch_add(1) == 0) completed->result.set_value({std::move(block), error});
    });
}

unique_ptr<VerifiedBlock> Await(const shared_ptr<Completion>& completed, bool expected) {
    Require(completed->ready.wait_for(chrono::seconds(10)) == future_status::ready,
            "Asynchronous block verification did not complete");
    auto result = completed->ready.get();
    if (result.error) rethrow_exception(result.error);
    Require(bool(result.block) == expected, "Asynchronous block verification returned the wrong result");
    chain::compute::GetPool().WaitIdle();
    Require(completed->calls == 1, "Block verification callback was invoked more than once");
    return std::move(result.block);
}

unique_ptr<VerifiedBlock> Verify(const vector<uint8_t>& bytes, bool expected) {
    auto completed = make_shared<Completion>();
    Start(completed, bytes);
    return Await(completed, expected);
}

vector<uint8_t> Encode(Block& block, const Wallet* producer = nullptr) {
    vector<array<uint8_t, 32>> hashes;
    for (const auto& tx : block.txs) hashes.push_back(GetTransactionHash(tx));
    block.merkleRoot = MerkleCompute(hashes);
    if (block.vdf) block.merkleRoot = consensus::MerkleRoot(block.merkleRoot, *block.vdf);
    auto bytes = SerializeBlockALL(block);
    if (producer) {
        consensus::Sign(*block.vdf, block.hash, producer->private_key);
        bytes = SerializeBlockALL(block);
    }
    return bytes;
}

Block NativeBlock(const Wallet& sender, const Wallet& receiver, uint64_t nonce) {
    Block block;
    block.height = 2; block.previousHash = DBReadCurrentBlock();
    for (size_t i = 0; i < 192; ++i)
        block.txs.push_back(GenerateTx(sender.public_key, receiver.public_key, 1, nonce + i, sender));
    return block;
}

void VerifyTogether(const vector<uint8_t>& first, const vector<uint8_t>& second) {
    auto a = make_shared<Completion>(), b = make_shared<Completion>();
    struct Gate {
        mutex lock;
        condition_variable changed;
        unsigned entered = 0, submitted = 0;
        bool release = false;
    };
    auto gate = make_shared<Gate>();
    const auto submit = [gate](const shared_ptr<Completion>& result, const vector<uint8_t>& bytes) {
        {
            unique_lock lock(gate->lock);
            ++gate->entered; gate->changed.notify_all();
            gate->changed.wait(lock, [&] { return gate->entered == 2 || gate->release; });
        }
        Start(result, bytes);
        unique_lock lock(gate->lock);
        ++gate->submitted; gate->changed.notify_all();
        gate->changed.wait(lock, [&] { return gate->release; });
    };
    auto firstPosted = chain::compute::GetPool().Post(chain::compute::Priority::Transaction,
        [a, first, submit] { submit(a, first); });
    auto secondPosted = chain::compute::GetPool().Post(chain::compute::Priority::Transaction,
        [b, second, submit] { submit(b, second); });
    bool submitted = false, deferred = false;
    {
        unique_lock lock(gate->lock);
        submitted = gate->changed.wait_for(lock, chrono::seconds(10), [&] { return gate->submitted == 2; });
        deferred = a->calls == 0 && b->calls == 0;
        gate->release = true;
    }
    gate->changed.notify_all();
    Require(submitted, "Block verification waited inside the computation workers");
    Require(deferred, "Block verification completed inline while both workers were submitting");
    Require(firstPosted.wait_for(chrono::seconds(10)) == future_status::ready &&
            secondPosted.wait_for(chrono::seconds(10)) == future_status::ready,
            "Submitting block verification occupied the computation workers");
    firstPosted.get(); secondPosted.get();
    (void)Await(a, true); (void)Await(b, true);
}

void NativeChecks(const Wallet& owner, const Wallet& receiver) {
    (void)Verify(DBReadBlockByHeight("1"), true);
    auto first = NativeBlock(owner, receiver, 1), second = NativeBlock(owner, receiver, 193);
    const auto firstBytes = Encode(first), secondBytes = Encode(second);
    VerifyTogether(firstBytes, secondBytes);

    auto checked = Verify(firstBytes, true);
    bool relayReady = false;
    Require(ProcessVerifiedBlock(std::move(checked), &relayReady, false, 0),
            "A verified block could not reach candidate account validation");
    Require(relayReady, "Valid candidate account state was not checked");
    auto invalidNonce = NativeBlock(owner, receiver, 600);
    invalidNonce.txs.push_back(GenerateTx(owner.public_key, receiver.public_key, 1, 792, owner));
    auto invalidNonceBytes = Encode(invalidNonce);
    checked = Verify(invalidNonceBytes, true);
    const auto invalidAccountsBefore = invalidUserBlocks.load();
    Require(!ProcessVerifiedBlock(std::move(checked), nullptr, false, 0),
            "Mathematical verification bypassed account nonce validation");
    Require(invalidUserBlocks == invalidAccountsBefore + 1, "Invalid nonce did not reach account validation");

    // The original signature is cached. A different signature for the same
    // transaction hash must still run verification and fail.
    auto invalidSignature = first;
    invalidSignature.txs[80][112] ^= 1;
    (void)Verify(Encode(invalidSignature), false);
    auto wrongRoot = first;
    wrongRoot.merkleRoot[0] ^= 1;
    (void)Verify(SerializeBlockALL(wrongRoot), false);
    auto wrongHeader = firstBytes; wrongHeader[80] ^= 1;
    (void)Verify(wrongHeader, false);
    (void)Verify(vector<uint8_t>(111), false);
    auto duplicate = first;
    duplicate.txs[1] = duplicate.txs[0];
    (void)Verify(Encode(duplicate), false);
}

void WorkChecks(const Wallet& owner, const Wallet& receiver) {
    consensus::config.enabled = consensus::config.producerRotation = consensus::config.workElection = true;
    consensus::config.epochBlocks = 160; consensus::config.consecutiveBlocks = 32;
    consensus::config.workElectionVersion = 2; consensus::config.workProofVersion = 2;
    consensus::config.workIterations = 4096; // Small deterministic correctness fixture only.
    consensus::config.workGroupSize = 16; consensus::config.workGroups = 1;
    consensus::config.commitStartSlot = 40; consensus::config.commitEndSlot = 50;
    consensus::config.revealEndSlot = 60; consensus::config.ticketEndSlot = 80;
    consensus::config.firstTicketPercent = 99; consensus::config.secondTicketPercent = 100;
    consensus::config.bootstrapProducers = {owner.public_key};

    work::Context context;
    context.chainId = genesisRoot; context.targetEpoch = 18; context.matureRounds = 16;
    context.anchor[0] = 17; context.randomSeed[0] = 29;
    context.iterations = 4096; context.groups = 1; context.groupSize = 16; context.proofVersion = 2;
    chain::work_batch_vdf::Engine engine({context.chainId, owner.public_key, context.iterations, context.groupSize});
    vector<chain::work_batch_vdf::Record> records;
    work::Group group; group.anchors.resize(16); group.outputs.resize(16);
    for (uint64_t i = 0; i < 16; ++i) {
        chain::work_batch_vdf::Input input;
        input.round = i; input.anchor[0] = uint8_t(i + 1);
        if (i) input.previousOutput = records.back().output;
        records.push_back(engine.Eval(input));
        group.anchors[i] = input.anchor; group.outputs[i] = records.back().output;
    }
    group.proof = engine.ProveGroup(0, records);
    const auto ticket = work::CreateTicket(context, owner.private_key, {},
        [&](uint64_t index, work::Group& result) { if (index) return false; result = group; return true; });
    rules::Delta delta; delta.version = 2; delta.tickets.push_back(ticket);
    Block block = NativeBlock(owner, receiver, 1000);
    block.height = consensus::EpochStart(17);
    block.vdf.emplace(); block.vdf->slot = 3000;
    block.vdf->producer = owner.public_key; block.vdf->turn = consensus::ProducerTurn{0, 1};
    block.vdf->work = rules::EncodeDelta(delta);
    const auto bytes = Encode(block, &owner);
    auto other = block; other.previousHash[0] ^= 1;
    rules::proofCache.Clear();
    VerifyTogether(bytes, Encode(other, &owner));
    Require(rules::proofCache.Size() == 1, "Concurrent blocks did not share their complete Work ticket result");

    auto invalid = block;
    invalid.vdf->signature[0] ^= 1;
    (void)Verify(SerializeBlockALL(invalid), false);
    auto badDelta = delta;
    badDelta.tickets[0].groups[0].proof[0] ^= 1;
    work::SignTicket(badDelta.tickets[0], owner.private_key);
    invalid = block; invalid.vdf->work = rules::EncodeDelta(badDelta);
    (void)Verify(Encode(invalid, &owner), false);
    badDelta = delta; badDelta.tickets[0].context.targetEpoch++;
    work::SignTicket(badDelta.tickets[0], owner.private_key);
    invalid = block; invalid.vdf->work = rules::EncodeDelta(badDelta);
    (void)Verify(Encode(invalid, &owner), false);
    invalid = block; invalid.vdf->work = vector<uint8_t>{1, 2, 3};
    (void)Verify(Encode(invalid, &owner), false);
    consensus::config = {};
}
} // namespace

int main(int argc, char** argv) {
    try {
        Require(sodium_init() >= 0, "sodium_init failed");
        sharedComputeEnabled = true;
        chain::compute::GetPool().Configure(2);
        const auto root = filesystem::path(argc > 1 ? argv[1] : "async-block-data") / to_string(GetSteadyTime());
        filesystem::create_directories(root);
        const auto owner = GenerateWallet(), receiver = GenerateWallet();
        SetGenesisUsers({{"base_fee", 0}, {"accounts", nlohmann::json::array({
            {{"public_key", U32ToHex(owner.public_key)}, {"balance", 1000000}}})}});
        InitDB(root.string()); GenerateGenesisBlock();
        NativeChecks(owner, receiver);
        WorkChecks(owner, receiver);
        chain::compute::GetPool().WaitIdle();
        db.reset();
        cout << "Asynchronous block verification passed: " << checks << " checks\n";
        return 0;
    } catch (const exception& error) {
        cerr << error.what() << '\n';
        return 1;
    }
}
