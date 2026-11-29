// Independent comparison; no node, database or production consensus is started.
#include "../Crypto/WorkBatchVdf.h"
#include "../Crypto/WorkElection.h"
#include "../Crypto/WorkComputeControl.h"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <string>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/resource.h>
#endif

namespace {
namespace batch = chain::work_batch_vdf;
namespace work = chain::work_election;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
enum class Grouping { Fixed, Sliding };
const char* GroupingName(Grouping value) { return value == Grouping::Fixed ? "fixed" : "sliding"; }
Grouping ParseGrouping(const std::string& value) {
    if (value == "fixed") return Grouping::Fixed;
    if (value == "sliding") return Grouping::Sliding;
    throw std::invalid_argument("Grouping must be fixed or sliding");
}
std::uint64_t WindowCount(std::uint64_t rounds, Grouping grouping) {
    return grouping == Grouping::Fixed ? batch::GroupCount(rounds) : (rounds >= 8 ? rounds - 7 : 0);
}
std::uint64_t WindowFirst(std::uint64_t index, Grouping grouping) {
    return grouping == Grouping::Fixed ? batch::GroupFirstRound(index) : index;
}
std::uint64_t WindowIndex(std::uint64_t first, Grouping grouping) {
    if (grouping == Grouping::Fixed && first % 8) throw std::invalid_argument("Fixed group is not aligned to eight rounds");
    return grouping == Grouping::Fixed ? first / 8 : first;
}

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}
double CpuSeconds() {
#if defined(_WIN32)
    FILETIME created{}, exited{}, kernel{}, user{};
    Require(GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) != 0,
            "GetProcessTimes failed");
    const auto Number = [](FILETIME value) {
        return (std::uint64_t(value.dwHighDateTime) << 32) | value.dwLowDateTime;
    };
    return double(Number(kernel) + Number(user)) / 1e7;
#elif defined(__linux__)
    rusage usage{};
    Require(getrusage(RUSAGE_SELF, &usage) == 0, "getrusage failed");
    return usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1e6 +
           usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1e6;
#else
    throw std::runtime_error("CPU accounting requires Windows or Linux");
#endif
}
struct Timing {
    double wallMs = 0, cpuMs = 0;
    batch::Timings stages;
};
template<class F> Timing Measure(F&& function) {
    Timing timing;
    const auto cpu = CpuSeconds();
    const auto start = Clock::now();
    function(timing.stages);
    timing.wallMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    timing.cpuMs = (CpuSeconds() - cpu) * 1000;
    return timing;
}
Json TimingJson(const Timing& value) {
    return {{"wall_ms", value.wallMs}, {"cpu_ms", value.cpuMs},
            {"hash_ms", value.stages.hash_ms}, {"eval_ms", value.stages.eval_ms},
            {"aggregate_ms", value.stages.aggregate_ms}, {"proof_ms", value.stages.proof_ms},
            {"verify_ms", value.stages.verify_ms}};
}
template<class T> std::string Hex(const T& bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result; result.reserve(bytes.size() * 2);
    for (auto byte : bytes) { result += digits[byte >> 4]; result += digits[byte & 15]; }
    return result;
}
batch::Digest Fixture(std::string_view domain, std::uint64_t number = 0) {
    std::array<std::uint8_t, 8> bytes{};
    chain::vdf_election::detail::Write64(bytes, number);
    return chain::vdf_election::detail::Hash(domain, {bytes});
}
batch::Digest Anchor(std::uint64_t round) { return Fixture("Chain/BatchBenchmark/Anchor/v1", round); }
batch::Context Context(std::uint64_t iterations) {
    return {Fixture("Chain/BatchBenchmark/Chain/v1"),
            Fixture("Chain/BatchBenchmark/PublicKey/v1"), iterations};
}
Json RecordJson(const batch::Record& record) {
    return {{"round", record.input.round}, {"anchor", Hex(record.input.anchor)},
            {"previous_output", Hex(record.input.previousOutput)}, {"output", Hex(record.output)}};
}
bool ExpectedWindow(std::span<const batch::Record> records, std::uint64_t first,
                    const batch::Element& previous) {
    if (records.size() != batch::kWindowSize || first > UINT64_MAX - (batch::kWindowSize - 1)) return false;
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (records[i].input.round != first + i || records[i].input.anchor != Anchor(first + i) ||
            records[i].input.previousOutput != (i ? records[i - 1].output : previous)) return false;
    }
    return true;
}
bool VerifyExpectedWindow(const batch::Engine& engine, const batch::Context& expected,
                          std::span<const batch::Record> records, const batch::Proof& proof,
                          std::uint64_t first, const batch::Element& previous,
                          Grouping grouping = Grouping::Sliding) {
    return engine.Parameters() == expected && ExpectedWindow(records, first, previous) &&
           (grouping == Grouping::Fixed ? (first % 8 == 0 && engine.VerifyGroup(first / 8, records, proof)) :
                                         engine.BatchVerify(records, proof));
}

std::vector<work::SampleGroup> TicketGroups(const batch::Context& context, std::uint64_t rounds, Grouping grouping) {
    std::vector<work::SampleGroup> groups;
    if (grouping == Grouping::Fixed) {
        for (auto id : batch::SampleGroups(context, Fixture("Chain/BatchBenchmark/ElectionSeed/v1"), rounds, 4))
            groups.push_back({batch::GroupFirstRound(id), 8});
        return groups;
    }
    work::Context selection;
    selection.chainId = context.chainId; selection.matureRounds = rounds; selection.targetEpoch = rounds + 2;
    selection.anchor = Fixture("Chain/BatchBenchmark/ElectionAnchor/v1");
    selection.randomSeed = Fixture("Chain/BatchBenchmark/ElectionSeed/v1"); selection.iterations = context.iterations;
    return work::SampleGroups(selection, context.publicKey);
}

Json SelfTest() {
    const auto context = Context(4096);
    batch::Engine engine(context);
    std::vector<batch::Record> records;
    std::vector<batch::Proof> proofs;
    batch::Element previous{};
    std::size_t assertions = 0;
    const auto Check = [&](bool condition, const std::string& message) {
        ++assertions; Require(condition, message);
    };
    Check(batch::testing::CheckMultiExponentiation(), "Multi-exponentiation differs from independent powers");
    {
        // Fixed vectors from the implementation before parameter precomputation
        // and the Jacobi prefilter. These bind the complete prime-ideal map.
        batch::Context fixed;
        fixed.chainId[0] = 51; fixed.publicKey[0] = 86;
        fixed.iterations = 3'000'000; fixed.groupSize = 16;
        batch::Engine mapping(fixed);
        const auto predecessor = mapping.HashToGroup({0, {}, {}});
        batch::Input first{1, {}, predecessor}, last{256, {}, predecessor};
        first.anchor[0] = 1; last.anchor[1] = 1;
        Check(Hex(mapping.HashToGroup(first)) ==
              "010047e2f3b76cfaaf2e68e28da09ff8e4dedd04c6c56f24d7a9b19e67c08aa2644a929440cd178baec1d3a7a650ca51d887cf932278071575b62bef817ee90ca91f25f62c53ec9a55d61d591eb415209dfd07fda958edc00737092e341d04a1c00b0100",
              "First fixed HashToGroup vector changed");
        Check(Hex(mapping.HashToGroup(last)) ==
              "00004b4d34e4c1915f328a00135ccc170b8bacaf5cc5908296d2da479a2056f682631d213df77c1d3cf4873630dd4f05aea65f0c96e1256ad2b97d864a61bb3b0406c339729d40ba794a11ccd4407f5d3f38a40b1344061ca1ca7ac352f1a0c398140100",
              "Last fixed HashToGroup vector changed");
    }
    const auto seed = Fixture("Chain/BatchBenchmark/ElectionSeed/v1");
    for (const auto rounds : {std::uint64_t(0), std::uint64_t(7), std::uint64_t(8), std::uint64_t(9),
                             std::uint64_t(15), std::uint64_t(16), std::uint64_t(31), std::uint64_t(32), std::uint64_t(100)}) {
        Check(batch::GroupCount(rounds) == rounds / 8, "Fixed group count mismatch");
        Check(batch::IsGroupComplete(rounds) == (rounds != 0 && rounds % 8 == 0), "Proof generated outside group boundary");
        const auto groups = batch::SampleGroups(context, seed, rounds, 4);
        Check(groups.size() == std::min<std::uint64_t>(4, rounds / 8), "Fixed sample count mismatch");
        Check(std::is_sorted(groups.begin(), groups.end()) && std::adjacent_find(groups.begin(), groups.end()) == groups.end(),
              "Fixed sample groups repeated or unordered");
        Check(std::all_of(groups.begin(), groups.end(), [&](auto id) { return id < rounds / 8 && batch::GroupFirstRound(id) + 8 <= rounds; }),
              "Fixed sample includes incomplete trailing rounds");
        Check(groups == batch::SampleGroups(context, seed, rounds, 4), "Fixed group sampling is nondeterministic");
    }
    Check(batch::SampleGroups(context, seed, 100, 0).empty(), "Zero requested groups is not empty");
    Check(batch::SampleGroups(context, seed, 100, 99).size() == 12, "Sampling all completed groups failed");
    bool overflow = false;
    try { (void)batch::GroupFirstRound(UINT64_MAX / 8 + 1); } catch (const std::exception&) { overflow = true; }
    Check(overflow, "Group multiplication overflow accepted");
    for (std::uint64_t round = 0; round < 32; ++round) {
        const batch::Input input{round, Anchor(round), previous};
        auto record = engine.Eval(input);
        auto proof = engine.Prove(record);
        Check(record.input == input && engine.Verify(record, proof), "Valid individual proof rejected");
        previous = record.output; records.push_back(record); proofs.push_back(proof);
    }
    const auto Window = [&](std::size_t first) { return std::span<const batch::Record>(records).subspan(first, 8); };
    {
        auto wideContext = context; wideContext.groupSize = 16;
        batch::Engine wide(wideContext);
        const auto group = std::span<const batch::Record>(records).first(16);
        const auto proof = wide.ProveGroup(0, group);
        Check(wide.VerifyGroup(0, group, proof), "Valid sixteen-round group rejected");
        auto changed = std::vector<batch::Record>(group.begin(), group.end());
        changed[7].output.fill(0xff);
        changed[8].input.previousOutput = changed[7].output;
        Check(!wide.VerifyGroup(0, changed, proof), "Malformed shared predecessor bypassed strict decoding");
        const auto second = std::span<const batch::Record>(records).subspan(16, 16);
        const auto secondProof = wide.ProveGroup(1, second);
        Check(wide.VerifyGroup(1, second, secondProof), "Valid second sixteen-round group rejected");
        changed.assign(second.begin(), second.end()); changed.front().input.previousOutput.fill(0xff);
        Check(!wide.VerifyGroup(1, changed, secondProof), "Malformed first predecessor accepted");
        std::size_t checkpoints = 0;
        {
            chain::work_compute::ScopedCheckpoint checkpoint([&] { ++checkpoints; });
            Check(engine.Eval(records[0].input) == records[0], "Checkpoint changed VDF output");
            Check(checkpoints > 0, "VDF evaluation skipped computation checkpoint");
            checkpoints = 0;
            Check(wide.ProveGroup(0, group) == proof, "Checkpoint changed aggregate proof");
            Check(checkpoints > 0, "Aggregate proof skipped computation checkpoint");
            checkpoints = 0;
            Check(wide.VerifyGroup(0, group, proof) && checkpoints == 0,
                  "Proof verification invoked generator checkpoint");
        }
        for (bool aggregate : {false, true}) {
            bool cancelled = false;
            chain::work_compute::ScopedCheckpoint checkpoint([] { throw chain::work_compute::Cancelled(); });
            try {
                if (aggregate) (void)wide.ProveGroup(0, group);
                else (void)engine.Eval(records[0].input);
            } catch (const chain::work_compute::Cancelled&) { cancelled = true; }
            Check(cancelled, "Generator checkpoint cancellation was not propagated");
        }
        auto checkpointContext = context; checkpointContext.iterations = 8192;
        batch::Engine cooperative(checkpointContext);
        const auto output = cooperative.Eval(records[0].input);
        const auto witness = cooperative.Prove(output);
        {
            checkpoints = 0;
            chain::work_compute::ScopedCheckpoint checkpoint([&] {
                ++checkpoints; std::this_thread::sleep_for(std::chrono::milliseconds(1));
            });
            Check(cooperative.Eval(output.input) == output && checkpoints >= 2,
                  "Evaluation did not resume unchanged after multiple checkpoints");
            checkpoints = 0;
            Check(cooperative.Prove(output) == witness && checkpoints >= 2,
                  "Proof construction did not resume unchanged after multiple checkpoints");
        }
    }
    const auto valid = engine.BatchProve(Window(0));
    Check(engine.BatchVerify(Window(0), valid), "Valid batch rejected");
    const auto fixedProof = engine.ProveGroup(0, Window(0));
    Check(fixedProof == valid && engine.VerifyGroup(0, Window(0), fixedProof), "Fixed group changed proof or rejected valid group");
    Check(!engine.VerifyGroup(1, Window(0), fixedProof), "Proof for a different fixed group accepted");
    Check(!engine.VerifyGroup(0, std::span<const batch::Record>(records).subspan(1, 8), fixedProof), "Unaligned fixed group accepted");
    const auto unaligned = std::span<const batch::Record>(records).subspan(1, 8);
    const auto unalignedProof = engine.BatchProve(unaligned);
    Check(engine.BatchVerify(unaligned, unalignedProof) && !engine.VerifyGroup(0, unaligned, unalignedProof),
          "Valid sliding proof accepted as an unaligned fixed group");
    Check(!engine.VerifyGroup(0, Window(0).first(7), fixedProof), "Seven records accepted as fixed group");
    Check(!engine.VerifyGroup(0, std::span<const batch::Record>(records).first(9), fixedProof), "Nine records accepted as fixed group");
    Check(!engine.VerifyGroup(UINT64_MAX / 8 + 1, Window(0), fixedProof), "Overflowed fixed group verified");
    const auto RejectGroup = [&](std::uint64_t group, std::span<const batch::Record> input) {
        bool rejected = false;
        try { (void)engine.ProveGroup(group, input); } catch (const std::exception&) { rejected = true; }
        Check(rejected, "Invalid fixed group proved");
    };
    RejectGroup(1, Window(0));
    RejectGroup(0, std::span<const batch::Record>(records).subspan(1, 8));
    RejectGroup(0, Window(0).first(7));
    RejectGroup(0, std::span<const batch::Record>(records).first(9));
    RejectGroup(UINT64_MAX / 8 + 1, Window(0));
    Check(VerifyExpectedWindow(engine, context, Window(0), valid, 0, {}), "Expected window rejected");
    auto wrongStatement = std::vector<batch::Record>(Window(0).begin(), Window(0).end());
    wrongStatement.back().output = records[8].output;
    const auto wrongWitness = engine.BatchProve(wrongStatement);
    Check(!engine.BatchVerify(wrongStatement, wrongWitness), "Fresh proof accepted a false batch equation with canonical output");
    auto wrongSingle = records[0]; wrongSingle.output = records[1].output;
    const auto wrongSingleWitness = engine.Prove(wrongSingle);
    Check(!engine.Verify(wrongSingle, wrongSingleWitness), "Fresh proof accepted a false individual equation with canonical output");
    for (std::size_t index = 0; index < 8; ++index) {
        auto changed = std::vector<batch::Record>(Window(0).begin(), Window(0).end());
        changed[index].output[0] ^= 1;
        Check(!engine.BatchVerify(changed, valid), "Changed output accepted in batch");
        auto record = records[index]; record.output[0] ^= 1;
        Check(!engine.Verify(record, proofs[index]), "Changed individual output accepted");
        changed.assign(Window(0).begin(), Window(0).end()); changed[index].input.anchor[0] ^= 1;
        Check(!engine.BatchVerify(changed, valid), "Changed anchor accepted in batch");
        record = records[index]; record.input.anchor[0] ^= 1;
        Check(!engine.Verify(record, proofs[index]), "Changed individual anchor accepted");
        changed.assign(Window(0).begin(), Window(0).end()); changed[index].input.previousOutput[0] ^= 1;
        Check(!engine.BatchVerify(changed, valid), "Changed predecessor accepted in batch");
        record = records[index]; record.input.previousOutput[0] ^= 1;
        Check(!engine.Verify(record, proofs[index]), "Changed individual predecessor accepted");
        changed.assign(Window(0).begin(), Window(0).end()); ++changed[index].input.round;
        Check(!engine.BatchVerify(changed, valid), "Changed round accepted in batch");
        record = records[index]; ++record.input.round;
        Check(!engine.Verify(record, proofs[index]), "Changed individual round accepted");
        auto proof = proofs[index]; proof[index] ^= 1;
        Check(!engine.Verify(records[index], proof), "Changed individual witness accepted");
    }
    for (auto index : {std::size_t(0), std::size_t(50), std::size_t(99)}) {
        auto proof = valid; proof[index] ^= 1;
        Check(!engine.BatchVerify(Window(0), proof), "Changed batch witness accepted");
    }
    auto changed = std::vector<batch::Record>(Window(0).begin(), Window(0).end());
    std::swap(changed[0], changed[1]);
    Check(!engine.BatchVerify(changed, valid), "Reordered window accepted");
    changed.assign(Window(0).begin(), Window(0).end()); changed[4] = changed[3];
    Check(!engine.BatchVerify(changed, valid), "Duplicate round accepted");
    Check(!engine.BatchVerify(Window(0).first(7), valid), "Seven-round window accepted");
    Check(!engine.BatchVerify(std::span<const batch::Record>(records).first(9), valid), "Nine-round window accepted");
    Check(!engine.BatchVerify({}, valid), "Empty window accepted");
    for (unsigned change = 0; change < 3; ++change) {
        auto other = context;
        if (change == 0) other.chainId[0] ^= 1;
        if (change == 1) other.publicKey[0] ^= 1;
        if (change == 2) ++other.iterations;
        batch::Engine different(other);
        Check(!different.Verify(records[0], proofs[0]), "Changed individual context accepted");
        Check(!different.BatchVerify(Window(0), valid), "Changed batch context accepted");
        Check(!VerifyExpectedWindow(different, context, Window(0), valid, 0, {}), "Unexpected parameters accepted");
    }
    for (auto iterations : {std::uint64_t(0), chain::vdf::kMaxIterations + 1}) {
        auto other = context; other.iterations = iterations; bool rejected = false;
        try { batch::Engine invalid(other); } catch (const std::exception&) { rejected = true; }
        Check(rejected, "Invalid iteration parameter accepted");
    }
    const auto otherProof = engine.BatchProve(Window(8));
    Check(engine.BatchVerify(Window(8), otherProof), "Second valid window rejected");
    Check(!engine.BatchVerify(Window(0), otherProof), "Proof from another window accepted");
    Check(!VerifyExpectedWindow(engine, context, Window(8), otherProof, 0, {}), "Valid wrong window satisfies requested rounds");
    auto wrongPrevious = records[7].output; wrongPrevious[0] ^= 1;
    Check(!VerifyExpectedWindow(engine, context, Window(8), otherProof, 8, wrongPrevious), "Wrong expected first predecessor accepted");
    auto unrelated = records[0].input; unrelated.anchor[0] ^= 1;
    Check(engine.HashToGroup(unrelated) != engine.HashToGroup(records[0].input), "Anchor did not change group input");
    chain::work_election::ProofVerifier parallel;
    std::array<batch::Proof, 4> windowProofs;
    for (std::size_t i = 0; i < 4; ++i) windowProofs[i] = engine.BatchProve(Window(i * 8));
    Check(parallel.VerifyGroups(4, [&](std::size_t i) {
        return VerifyExpectedWindow(engine, context, Window(i * 8), windowProofs[i], i * 8,
                                    i ? records[i * 8 - 1].output : batch::Element{});
    }), "Parallel four-window verification failed");
    windowProofs[2][0] ^= 1;
    Check(!parallel.VerifyGroups(4, [&](std::size_t i) { return engine.BatchVerify(Window(i * 8), windowProofs[i]); }),
          "Parallel ticket accepted a changed witness");
    Check(parallel.VerifyGroups(4, [&](std::size_t group) {
        for (std::size_t i = group * 8; i < group * 8 + 8; ++i)
            if (!engine.Verify(records[i], proofs[i])) return false;
        return true;
    }), "Parallel individual verification failed");
    const auto challenge = Fixture("Chain/BatchBenchmark/LegacyCheck/v1");
    const auto legacy = chain::vdf::Prove(challenge, context.iterations);
    const auto output = batch::EvaluateLegacyOutput(challenge, context.iterations);
    Check(std::equal(output.begin(), output.end(), chain::vdf::Output(legacy).begin()), "Legacy evaluation differs from production output");
    return {{"self_test", "passed"}, {"assertions", assertions}, {"iterations", context.iterations},
            {"rounds", records.size()}, {"witness_bytes", batch::kElementBytes}};
}

struct Options {
    std::uint64_t iterations = 65536, rounds = 100, repeats = 5;
    bool selfTest = false;
    Grouping grouping = Grouping::Fixed;
    std::filesystem::path output, replay;
};
std::uint64_t Number(const std::string& text) {
    Require(!text.empty() && std::all_of(text.begin(), text.end(), [](char ch) { return ch >= '0' && ch <= '9'; }),
            "Expected unsigned decimal number");
    return std::stoull(text);
}
Options Parse(int argc, char** argv) {
    Options options;
    bool setHistoryParameters = false;
    for (int i = 1; i < argc; ++i) {
        const std::string key = argv[i];
        if (key == "--self-test") { options.selfTest = true; continue; }
        Require(i + 1 < argc, "Missing argument value"); const std::string value = argv[++i];
        if (key == "--iterations") { options.iterations = Number(value); setHistoryParameters = true; }
        else if (key == "--rounds") { options.rounds = Number(value); setHistoryParameters = true; }
        else if (key == "--verify-repeats") options.repeats = Number(value);
        else if (key == "--output") options.output = value;
        else if (key == "--replay") options.replay = value;
        else if (key == "--grouping") { options.grouping = ParseGrouping(value); setHistoryParameters = true; }
        else throw std::invalid_argument("Unknown argument: " + key);
    }
    Require(options.iterations > 0 && options.iterations <= chain::vdf::kMaxIterations, "Iterations out of range");
    Require(options.rounds >= 1 && options.rounds <= 10000 && options.repeats >= 1 && options.repeats <= 1000,
            "Use rounds 1..10000 and verify-repeats 1..1000");
    Require(options.selfTest || !options.output.empty(), "Benchmark requires --output PATH");
    Require(options.replay.empty() || (!options.selfTest && !setHistoryParameters),
            "Replay reads iterations, rounds and grouping from its source; do not combine with --self-test/--iterations/--rounds/--grouping");
    if (!options.output.empty()) Require(!std::filesystem::exists(options.output), "Output file already exists");
    return options;
}
Json Distribution(std::vector<double> values) {
    std::sort(values.begin(), values.end()); const auto n = values.size();
    Require(n != 0, "Cannot summarize empty samples");
    return {{"samples", n}, {"min", values.front()}, {"max", values.back()},
            {"median", n % 2 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2},
            {"p95", values[std::size_t(std::ceil(n * .95)) - 1]},
            {"sum", std::accumulate(values.begin(), values.end(), 0.0)},
            {"mean", std::accumulate(values.begin(), values.end(), 0.0) / n}};
}
Json Summaries(const Json& measurements) {
    std::map<std::string, std::map<std::string, std::vector<double>>> groups;
    for (const auto& row : measurements) {
        const auto key = row.at("case").get<std::string>() + "/" + row.at("operation").get<std::string>();
        for (const auto& field : {"wall_ms", "cpu_ms", "hash_ms", "eval_ms", "aggregate_ms", "proof_ms", "verify_ms"})
            groups[key][field].push_back(row.at(field).get<double>());
    }
    Json summaries = Json::object();
    for (auto& [key, fields] : groups) for (auto& [field, values] : fields) summaries[key][field] = Distribution(values);
    return summaries;
}
std::uint64_t JsonNumber(const Json& value) {
    Require(value.is_number_unsigned(), "Replay requires an unsigned integer parameter");
    return value.get<std::uint64_t>();
}
template<std::size_t N> std::array<std::uint8_t, N> ParseHex(const Json& value) {
    Require(value.is_string(), "Replay requires hexadecimal strings");
    const auto text = value.get<std::string>();
    Require(text.size() == 2 * N, "Replay hexadecimal field has an invalid length");
    const auto Nibble = [](char ch) -> std::uint8_t {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        throw std::invalid_argument("Replay hexadecimal field is not canonical lowercase hex");
    };
    std::array<std::uint8_t, N> bytes{};
    for (std::size_t i = 0; i < N; ++i) bytes[i] = (Nibble(text[2 * i]) << 4) | Nibble(text[2 * i + 1]);
    return bytes;
}
struct Corpus {
    batch::Context context;
    std::uint64_t rounds = 0;
    Grouping grouping = Grouping::Sliding;
    std::vector<work::Work> legacy;
    std::vector<batch::Record> records;
    std::vector<batch::Proof> proofs, windows;
};
Corpus ParseCorpus(const Json& source) {
    const auto schema = JsonNumber(source.at("schema"));
    Require((schema == 1 || schema == 2) && source.at("prototype") == "common_class_group_eight_round_batch" &&
            source.at("valid").is_boolean() && source.at("valid").get<bool>(), "Unsupported or unsuccessful replay source");
    const auto& config = source.at("config");
    Corpus corpus;
    corpus.rounds = JsonNumber(config.at("rounds"));
    corpus.grouping = schema == 1 ? Grouping::Sliding : ParseGrouping(config.at("grouping").get<std::string>());
    if (schema == 1 && config.contains("grouping")) Require(config.at("grouping") == "sliding", "Schema 1 uses sliding windows");
    corpus.context = {ParseHex<32>(config.at("chain_id")), ParseHex<32>(config.at("public_key")), JsonNumber(config.at("iterations"))};
    Require(corpus.rounds >= (schema == 1 ? 8 : 1) && corpus.rounds <= 10000 && corpus.context.iterations > 0 &&
            corpus.context.iterations <= chain::vdf::kMaxIterations, "Replay parameters out of range");
    Require(corpus.context == Context(corpus.context.iterations), "Replay context differs from the public benchmark fixture");
    Require(JsonNumber(config.at("windows")) == WindowCount(corpus.rounds, corpus.grouping) && JsonNumber(config.at("window_rounds")) == 8 &&
            JsonNumber(config.at("ticket_windows")) == 4 && JsonNumber(config.at("period_seconds")) == 32 &&
            JsonNumber(config.at("class_group_discriminant_bits")) == batch::kDiscriminantBits &&
            JsonNumber(config.at("element_bytes")) == batch::kElementBytes &&
            config.at("public_test_fixture").is_boolean() && config.at("public_test_fixture").get<bool>(),
            "Replay algorithm parameters differ");
    if (schema == 2)
        Require(JsonNumber(config.at("completed_groups")) == batch::GroupCount(corpus.rounds) &&
                JsonNumber(config.at("trailing_rounds")) == corpus.rounds % 8, "Replay completed-group or tail count differs");
    const auto& a = source.at("A_records"); const auto& b = source.at("B_records"); const auto& c = source.at("C_windows");
    Require(a.is_array() && b.is_array() && c.is_array() && a.size() == corpus.rounds && b.size() == corpus.rounds &&
            c.size() == WindowCount(corpus.rounds, corpus.grouping), "Replay record/window count mismatch");
    work::Output oldPrevious{}; batch::Element previous{};
    for (std::uint64_t round = 0; round < corpus.rounds; ++round) {
        work::Work old{JsonNumber(a[round].at("round")), ParseHex<32>(a[round].at("anchor")),
                       ParseHex<100>(a[round].at("previous_output")), ParseHex<200>(a[round].at("output_and_proof"))};
        batch::Record record{{JsonNumber(b[round].at("round")), ParseHex<32>(b[round].at("anchor")),
                              ParseHex<100>(b[round].at("previous_output"))}, ParseHex<100>(b[round].at("output"))};
        Require(old.round == round && old.anchor == Anchor(round) && old.previousOutput == oldPrevious &&
                record.input.round == round && record.input.anchor == Anchor(round) && record.input.previousOutput == previous,
                "Replay round, anchor or predecessor mismatch");
        oldPrevious = work::WorkOutput(old); previous = record.output;
        corpus.legacy.push_back(old); corpus.records.push_back(record);
        corpus.proofs.push_back(ParseHex<100>(b[round].at("proof")));
    }
    for (std::uint64_t index = 0; index < c.size(); ++index) {
        const auto first = WindowFirst(index, corpus.grouping);
        Require(JsonNumber(c[index].at("first_round")) == first && JsonNumber(c[index].at("last_round")) == first + 7,
                "Replay window indices mismatch");
        if (corpus.grouping == Grouping::Fixed)
            Require(JsonNumber(c[index].at("group")) == index, "Replay fixed group identifier mismatch");
        corpus.windows.push_back(ParseHex<100>(c[index].at("proof")));
    }
    Require(source.at("ticket_comparison").at("measured").is_boolean() &&
            source.at("ticket_comparison").at("measured").get<bool>() == (corpus.rounds >= 32),
            "Replay ticket measurement status mismatch");
    if (corpus.rounds >= 32) {
        const auto groups = TicketGroups(corpus.context, corpus.rounds, corpus.grouping);
        const auto& recorded = source.at("ticket_groups");
        Require(recorded.is_array() && recorded.size() == 4 && groups.size() == 4, "Replay ticket group count mismatch");
        for (std::size_t i = 0; i < groups.size(); ++i)
            Require(JsonNumber(recorded[i].at("first_round")) == groups[i].start &&
                    JsonNumber(recorded[i].at("count")) == groups[i].count && groups[i].count == 8,
                    "Replay selected different ticket groups");
    }
    return corpus;
}
Json ReplayParsingSelfTest() {
    // Parsing checks only the schema. Mathematical validity is checked by Replay.
    const auto context = Context(4096);
    Json source{{"schema", std::uint64_t(1)}, {"prototype", "common_class_group_eight_round_batch"}, {"valid", true},
        {"config", {{"rounds", std::uint64_t(8)}, {"windows", std::uint64_t(1)}, {"iterations", context.iterations},
            {"window_rounds", std::uint64_t(8)}, {"ticket_windows", std::uint64_t(4)}, {"period_seconds", std::uint64_t(32)},
            {"class_group_discriminant_bits", std::uint64_t(batch::kDiscriminantBits)}, {"element_bytes", std::uint64_t(100)},
            {"chain_id", Hex(context.chainId)}, {"public_key", Hex(context.publicKey)}, {"public_test_fixture", true}}},
        {"A_records", Json::array()}, {"B_records", Json::array()}, {"C_windows", Json::array()},
        {"ticket_comparison", {{"measured", false}}}};
    for (std::uint64_t round = 0; round < 8; ++round) {
        source["A_records"].push_back({{"round", round}, {"anchor", Hex(Anchor(round))},
            {"previous_output", Hex(batch::Element{})}, {"output_and_proof", Hex(chain::vdf::Proof{})}});
        auto record = RecordJson({{round, Anchor(round), {}}, {}}); record["proof"] = Hex(batch::Proof{});
        source["B_records"].push_back(record);
    }
    source["C_windows"].push_back({{"first_round", std::uint64_t(0)}, {"last_round", std::uint64_t(7)}, {"proof", Hex(batch::Proof{})}});
    Require(ParseCorpus(source).rounds == 8, "Valid replay schema rejected");
    unsigned rejected = 0;
    const auto Reject = [&](Json changed) {
        bool failed = false;
        try { (void)ParseCorpus(changed); } catch (const std::exception&) { failed = true; }
        Require(failed, "Malformed replay corpus accepted"); ++rejected;
    };
    auto changed = source; changed["B_records"][0]["proof"] = "00"; Reject(changed);
    changed = source; changed["B_records"][0]["proof"] = std::string(200, 'z'); Reject(changed);
    changed = source; changed["B_records"].erase(changed["B_records"].end() - 1); Reject(changed);
    changed = source; changed["config"]["rounds"] = 8.0; Reject(changed);
    changed = source; changed["config"]["iterations"] = 0; Reject(changed);
    changed = source; changed["config"]["element_bytes"] = 99; Reject(changed);
    changed = source; changed["config"]["chain_id"] = Hex(batch::Digest{}); Reject(changed);
    changed = source; changed["A_records"][2]["round"] = 3; Reject(changed);
    changed = source; changed["B_records"][3]["previous_output"] = std::string(200, '1'); Reject(changed);
    changed = source; changed["B_records"][4]["anchor"] = Hex(Anchor(5)); Reject(changed);
    changed = source; changed["C_windows"][0]["last_round"] = 8; Reject(changed);
    changed = source; changed["valid"] = false; Reject(changed);
    changed = source; changed["ticket_comparison"]["measured"] = true; Reject(changed);
    const auto FixedSource = [&](std::uint64_t rounds) {
        auto fixed = source;
        fixed["schema"] = std::uint64_t(2);
        fixed["config"]["rounds"] = rounds;
        fixed["config"]["grouping"] = "fixed";
        fixed["config"]["completed_groups"] = rounds / 8;
        fixed["config"]["trailing_rounds"] = rounds % 8;
        fixed["config"]["windows"] = rounds / 8;
        fixed["A_records"] = Json::array(); fixed["B_records"] = Json::array(); fixed["C_windows"] = Json::array();
        for (std::uint64_t round = 0; round < rounds; ++round) {
            auto old = source["A_records"][0]; old["round"] = round; old["anchor"] = Hex(Anchor(round));
            auto current = source["B_records"][0]; current["round"] = round; current["anchor"] = Hex(Anchor(round));
            fixed["A_records"].push_back(old); fixed["B_records"].push_back(current);
        }
        for (std::uint64_t group = 0; group < rounds / 8; ++group)
            fixed["C_windows"].push_back({{"group", group}, {"first_round", group * 8}, {"last_round", group * 8 + 7},
                                         {"proof", Hex(batch::Proof{})}});
        fixed["ticket_comparison"]["measured"] = rounds >= 32;
        if (rounds >= 32) {
            fixed["ticket_groups"] = Json::array();
            for (const auto& group : TicketGroups(context, rounds, Grouping::Fixed))
                fixed["ticket_groups"].push_back({{"first_round", group.start}, {"count", group.count}});
        }
        return fixed;
    };
    for (const auto rounds : {std::uint64_t(1), std::uint64_t(7), std::uint64_t(8), std::uint64_t(9), std::uint64_t(15),
                             std::uint64_t(16), std::uint64_t(31), std::uint64_t(32), std::uint64_t(100)}) {
        const auto parsed = ParseCorpus(FixedSource(rounds));
        Require(parsed.grouping == Grouping::Fixed && parsed.records.size() == rounds && parsed.windows.size() == rounds / 8,
                "Fixed replay boundary rejected");
    }
    const auto fixed = FixedSource(100);
    changed = fixed; changed["config"]["windows"] = std::uint64_t(93); Reject(changed);
    changed = fixed; changed["config"]["grouping"] = "sliding"; Reject(changed);
    changed = fixed; changed["config"]["completed_groups"] = std::uint64_t(13); Reject(changed);
    changed = fixed; changed["config"]["trailing_rounds"] = std::uint64_t(0); Reject(changed);
    changed = fixed; changed["C_windows"][1]["first_round"] = std::uint64_t(9); Reject(changed);
    changed = fixed; changed["C_windows"][1]["group"] = std::uint64_t(0); Reject(changed);
    changed = fixed; changed["C_windows"].push_back(changed["C_windows"].back()); Reject(changed);
    changed = fixed; changed["ticket_groups"][1] = changed["ticket_groups"][0]; Reject(changed);
    changed = fixed; changed["ticket_groups"][0]["first_round"] = std::uint64_t(96); Reject(changed);
    changed = fixed; changed["schema"] = std::uint64_t(1); Reject(changed);
    return {{"valid_schema", true}, {"malformed_corpora_rejected", rejected}};
}
void MeasureTickets(Json& report, const Options& options, const batch::Context& context,
                    const std::vector<work::Work>& legacy, const batch::Engine& engine,
                    const std::vector<batch::Record>& records, const std::vector<batch::Proof>& proofs,
                    const std::vector<batch::Proof>& windows) {
    const auto Add = [&](const char* scheme, const char* operation, std::uint64_t index, unsigned repeat, const Timing& timing) {
        auto row = TimingJson(timing);
        row.update({{"case", scheme}, {"operation", operation}, {"round_or_window_start", index}, {"repeat", repeat}});
        report["measurements"].push_back(std::move(row));
    };
    report["ticket_comparison"] = {{"measured", options.rounds >= 32},
        {"reason", options.rounds >= 32 ? "Four groups of eight rounds are available" : "Fewer than 32 rounds; full ticket comparison skipped"}};
    if (options.rounds >= 32) {
    const auto groups = TicketGroups(context, options.rounds, options.grouping);
    Require(groups.size() == 4 && std::all_of(groups.begin(), groups.end(), [](const auto& group) { return group.count == 8; }),
            "Ticket must sample four nonoverlapping groups of eight");
    report["ticket_groups"] = Json::array();
    for (const auto& group : groups) report["ticket_groups"].push_back({{"first_round", group.start}, {"count", group.count}});
    work::ProofVerifier parallel;
    for (unsigned repeat = 0; repeat < options.repeats; ++repeat) {
        Add("A", "verify_32_proofs_2_threads", options.rounds, repeat, Measure([&](batch::Timings&) {
            Require(parallel.VerifyGroups(4, [&](std::size_t group) {
                for (auto index = groups[group].start; index < groups[group].start + 8; ++index) {
                    const auto& record = legacy[index];
                    if (record.round != index || record.previousOutput != (index ? work::WorkOutput(legacy[index - 1]) : work::Output{}) ||
                        !work::VerifyWork(record, context.chainId, context.publicKey, Anchor(index), options.iterations)) return false;
                }
                return true;
            }), "A parallel ticket verification failed");
        }));
        Add("B", "verify_32_proofs_2_threads", options.rounds, repeat, Measure([&](batch::Timings&) {
            Require(parallel.VerifyGroups(4, [&](std::size_t group) {
                const auto first = groups[group].start;
                if (!ExpectedWindow(std::span<const batch::Record>(records).subspan(first, 8), first,
                                    first ? records[first - 1].output : batch::Element{})) return false;
                for (auto index = first; index < first + 8; ++index)
                    if (!engine.Verify(records[index], proofs[index])) return false;
                return true;
            }), "B parallel ticket verification failed");
        }));
        Add("C", "verify_4_windows_2_threads", options.rounds, repeat, Measure([&](batch::Timings&) {
            Require(parallel.VerifyGroups(4, [&](std::size_t group) {
                const auto first = groups[group].start;
                return VerifyExpectedWindow(engine, context, std::span<const batch::Record>(records).subspan(first, 8),
                                            windows.at(WindowIndex(first, options.grouping)), first,
                                            first ? records[first - 1].output : batch::Element{}, options.grouping);
            }), "C parallel ticket verification failed");
        }));
    }
    }
}
Json Benchmark(const Options& options) {
    const auto context = Context(options.iterations);
    Json report{{"schema", 2}, {"prototype", "common_class_group_eight_round_batch"},
        {"config", {{"iterations", options.iterations}, {"rounds", options.rounds},
                    {"windows", WindowCount(options.rounds, options.grouping)}, {"window_rounds", 8}, {"ticket_windows", 4},
                    {"grouping", GroupingName(options.grouping)}, {"completed_groups", batch::GroupCount(options.rounds)},
                    {"trailing_rounds", options.rounds % 8},
                    {"verify_repeats", options.repeats}, {"period_seconds", 32},
                    {"chain_id", Hex(context.chainId)}, {"public_key", Hex(context.publicKey)},
                    {"class_group_discriminant_bits", batch::kDiscriminantBits},
                    {"element_bytes", batch::kElementBytes}, {"public_test_fixture", true}}},
        {"measurements", Json::array()}, {"A_records", Json::array()}, {"B_records", Json::array()},
        {"C_windows", Json::array()}};
    auto& measurements = report["measurements"];
    const auto Add = [&](const char* scheme, const char* operation, std::uint64_t index, unsigned repeat, const Timing& timing) {
        auto row = TimingJson(timing);
        row.update({{"case", scheme}, {"operation", operation}, {"round_or_window_start", index}, {"repeat", repeat}});
        measurements.push_back(std::move(row));
    };
    const auto Progress = [&](const char* scheme, std::uint64_t round) {
        std::cout << Json{{"case", scheme}, {"completed", round + 1}, {"total", options.rounds}}.dump() << '\n' << std::flush;
    };
    std::vector<work::Work> legacy; legacy.reserve(options.rounds);
    work::Output previous{};
    for (std::uint64_t round = 0; round < options.rounds; ++round) {
        work::Work record{round, Anchor(round), previous, {}};
        batch::Element evaluated{};
        const auto eval = Measure([&](batch::Timings& stages) {
            evaluated = batch::EvaluateLegacyOutput(work::DeriveWorkChallenge(context.chainId, context.publicKey, record, options.iterations),
                                                    options.iterations, &stages);
        });
        const auto prove = Measure([&](batch::Timings&) {
            record = work::CreateWork(context.chainId, context.publicKey, round, record.anchor, previous, options.iterations);
        });
        Require(evaluated == work::WorkOutput(record), "A output mismatch");
        Add("A", "evaluate_output", round, 0, eval);
        Add("A", "create_work_including_eval", round, 0, prove);
        for (unsigned repeat = 0; repeat < options.repeats; ++repeat) {
            const auto verify = Measure([&](batch::Timings&) {
                Require(work::VerifyWork(record, context.chainId, context.publicKey, Anchor(round), options.iterations), "A verification failed");
            });
            Add("A", "verify_individual", round, repeat, verify);
        }
        report["A_records"].push_back({{"round", round}, {"anchor", Hex(record.anchor)},
            {"previous_output", Hex(record.previousOutput)}, {"output_and_proof", Hex(record.proof)}});
        previous = work::WorkOutput(record); legacy.push_back(record); Progress("A", round);
    }
    std::unique_ptr<batch::Engine> engine;
    Add("B", "initialize_group", 0, 0, Measure([&](batch::Timings&) { engine = std::make_unique<batch::Engine>(context); }));
    std::vector<batch::Record> records; records.reserve(options.rounds);
    std::vector<batch::Proof> proofs; proofs.reserve(options.rounds);
    batch::Element prior{};
    for (std::uint64_t round = 0; round < options.rounds; ++round) {
        batch::Record record; batch::Proof proof{};
        Add("B", "evaluate_output", round, 0, Measure([&](batch::Timings& stages) { record = engine->Eval({round, Anchor(round), prior}, &stages); }));
        Add("B", "prove_existing_output", round, 0, Measure([&](batch::Timings& stages) { proof = engine->Prove(record, &stages); }));
        for (unsigned repeat = 0; repeat < options.repeats; ++repeat)
            Add("B", "verify_individual", round, repeat, Measure([&](batch::Timings& stages) {
                Require(engine->Verify(record, proof, &stages), "B verification failed");
            }));
        auto encoded = RecordJson(record); encoded["proof"] = Hex(proof); report["B_records"].push_back(std::move(encoded));
        prior = record.output; records.push_back(record); proofs.push_back(proof); Progress("B", round);
    }
    // Run C's complete generation schedule independently: one Eval each round,
    // with a proof only when the selected grouping completes. Verification is
    // performed after the stream so that it never enters generation timings.
    std::vector<batch::Proof> windows; windows.reserve(WindowCount(options.rounds, options.grouping));
    std::vector<batch::Record> streamRecords; streamRecords.reserve(options.rounds);
    batch::Element streamPrevious{};
    for (std::uint64_t round = 0; round < options.rounds; ++round) {
        Timing eval, prove;
        batch::Record record;
        bool generated = false;
        const auto total = Measure([&](batch::Timings& stages) {
            eval = Measure([&](batch::Timings& part) { record = engine->Eval({round, Anchor(round), streamPrevious}, &part); });
            streamRecords.push_back(record);
            generated = options.grouping == Grouping::Fixed ? batch::IsGroupComplete(round + 1) : round >= 7;
            if (generated) {
                const auto first = round - 7;
                const auto window = std::span<const batch::Record>(streamRecords).subspan(first, 8);
                batch::Proof proof{};
                prove = Measure([&](batch::Timings& part) {
                    proof = options.grouping == Grouping::Fixed ? engine->ProveGroup(first / 8, window, &part) :
                                                                  engine->BatchProve(window, &part);
                });
                windows.push_back(proof);
            }
            streamPrevious = record.output;
            stages.hash_ms = eval.stages.hash_ms + prove.stages.hash_ms;
            stages.eval_ms = eval.stages.eval_ms;
            stages.aggregate_ms = prove.stages.aggregate_ms;
            stages.proof_ms = prove.stages.proof_ms;
        });
        Require(record == records[round], "C sequential output differs from B");
        Add("C", "evaluate_output", round, 0, eval);
        if (generated) {
            const auto first = round - 7;
            Add("C", "prove_window", first, 0, prove);
            Json encoded{{"first_round", first}, {"last_round", round}, {"proof", Hex(windows.back())}};
            if (options.grouping == Grouping::Fixed) encoded["group"] = first / 8;
            report["C_windows"].push_back(std::move(encoded));
        }
        Add("C", "generate_round", round, 0, total);
        measurements.back()["proof_generated"] = generated;
        Progress("C", round);
    }
    Require(windows.size() == WindowCount(options.rounds, options.grouping), "C generated the wrong number of proofs");
    report["C_outputs_match_B"] = true;
    for (std::uint64_t index = 0; index < windows.size(); ++index) {
        const auto first = WindowFirst(index, options.grouping);
        const auto window = std::span<const batch::Record>(streamRecords).subspan(first, 8);
        for (unsigned repeat = 0; repeat < options.repeats; ++repeat)
            Add("C", "verify_window", first, repeat, Measure([&](batch::Timings& stages) {
                Require(ExpectedWindow(window, first, first ? records[first - 1].output : batch::Element{}) &&
                        (options.grouping == Grouping::Fixed ? engine->VerifyGroup(index, window, windows[index], &stages) :
                                                              engine->BatchVerify(window, windows[index], &stages)), "C verification failed");
            }));
    }
    MeasureTickets(report, options, context, legacy, *engine, records, proofs, windows);
    report["summaries"] = Summaries(measurements);
    const auto MeanCpu = [&](const char* name) { return report["summaries"][name]["cpu_ms"]["mean"].get<double>(); };
    const auto evalCpu = MeanCpu("B/evaluate_output"), singleCpu = MeanCpu("B/prove_existing_output");
    const auto cEvalCpu = MeanCpu("C/evaluate_output");
    const auto windowCpu = windows.empty() ? 0 : MeanCpu("C/prove_window");
    const auto steadyCpu = cEvalCpu + windowCpu / (options.grouping == Grouping::Fixed ? 8 : 1);
    report["generation_cpu_per_32_second_period"] = {
        {"A", {{"cpu_ms", MeanCpu("A/create_work_including_eval")}, {"average_cores", MeanCpu("A/create_work_including_eval") / 32000}}},
        {"B", {{"cpu_ms", evalCpu + singleCpu}, {"average_cores", (evalCpu + singleCpu) / 32000}}},
        {"C_measured_stream", {{"cpu_ms", MeanCpu("C/generate_round")}, {"average_cores", MeanCpu("C/generate_round") / 32000}}}};
    report["C_stream_generation"] = {{"rounds", options.rounds}, {"proofs", windows.size()},
        {"rounds_without_proof", options.rounds - windows.size()}, {"trailing_rounds", options.rounds % 8},
        {"total_cpu_ms", report["summaries"]["C/generate_round"]["cpu_ms"]["sum"]},
        {"mean_cpu_ms_per_round", MeanCpu("C/generate_round")},
        {"steady_cpu_ms_per_round_estimate", windows.empty() ? Json(nullptr) : Json(steadyCpu)},
        {"steady_average_cores_estimate", windows.empty() ? Json(nullptr) : Json(steadyCpu / 32000)}};
    Json boundary = Json::array(), ordinary = Json::array();
    for (const auto& row : measurements) if (row.at("case") == "C" && row.at("operation") == "generate_round")
        (row.at("proof_generated").get<bool>() ? boundary : ordinary).push_back(row);
    report["C_stream_generation"]["proof_rounds"] = boundary.empty() ? Json(nullptr) : Summaries(boundary)["C/generate_round"];
    report["C_stream_generation"]["rounds_without_proof_summary"] = ordinary.empty() ? Json(nullptr) : Summaries(ordinary)["C/generate_round"];
    report["sizes"] = {{"element_bytes", 100}, {"individual_witness_bytes", 100}, {"batch_witness_bytes", 100},
        {"record_without_witness_bytes", 8 + 32 + 100 + 100}, {"individual_record_bytes_without_framing", 340},
        {"eight_individual_records_bytes_without_framing", 2720}, {"eight_records_one_batch_witness_bytes_without_framing", 2020},
        {"four_windows_individual_witness_bytes", 3200}, {"four_windows_batch_witness_bytes", 400},
        {"four_windows_records_and_individual_witnesses_bytes_without_framing", 10880},
        {"four_windows_records_and_batch_witnesses_bytes_without_framing", 8080},
        {"production_work_record_encoded_bytes", work::kEncodedWorkBytes},
        {"prototype_encoding_defined", false}};
    report["timing_notes"] = {
        "A create_work_including_eval includes output evaluation and proof construction; evaluate_output is a separate execution and is not added to it.",
        "B prove_existing_output and C prove_window use precomputed output records; their wall and CPU include mapping inputs and proof construction.",
        "C independently evaluates every sequential output and checks it against B. Fixed grouping generates a proof only after rounds 7,15,23,...; sliding grouping generates one after every round from 7 onward. C does not create individual proofs.",
        "C generate_round directly times Eval and any proof triggered by that round. C verification runs after the generation stream. The measured per-period cost is total stream CPU divided by all rounds, including incomplete trailing groups.",
        "Each full verification includes input hashing/HashToGroup, decoding, aggregate construction where applicable, and the proof check; application proof caches are not used.",
        "Two proof workers are created before timing and shared by all three ticket comparisons. The four selected groups are identical across A/B/C.",
        "Ticket timing measures proof and expected-history checks; it excludes ticket signatures, network transport and database access.",
        "The C steady estimate uses the same stream's mean Eval CPU plus mean proof CPU divided by eight for fixed groups, or plus one proof for sliding windows. Boundary-round summaries show the measured proof-generation bursts.",
        "1024-bit discriminant and 100-byte element encoding match the prototype parameters; encoding length is not a security-bit claim."};
    report["valid"] = true;
    return report;
}
Json Replay(const Options& requested) {
    const auto path = std::filesystem::canonical(requested.replay);
    Require(std::filesystem::is_regular_file(path), "Replay source must be a regular JSON file");
    const auto size = std::filesystem::file_size(path);
    Require(size > 0 && size <= 512ull * 1024 * 1024, "Replay source size must be 1..512 MiB");
    std::ifstream stream(path, std::ios::binary);
    Require(bool(stream), "Cannot open replay source");
    std::string bytes(static_cast<std::size_t>(size), '\0');
    stream.read(bytes.data(), static_cast<std::streamsize>(size));
    Require(stream.gcount() == static_cast<std::streamsize>(size) && stream.peek() == std::char_traits<char>::eof(),
            "Replay source changed size or could not be read completely");
    batch::Digest sourceHash{};
    Require(crypto_hash_sha256(sourceHash.data(), reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()) == 0,
            "Cannot hash replay source");
    const auto source = Json::parse(bytes);
    const auto corpus = ParseCorpus(source);
    auto options = requested; options.rounds = corpus.rounds; options.iterations = corpus.context.iterations;
    options.grouping = corpus.grouping;
    Json baseline = Json::object();
    for (const auto* operation : {"A/evaluate_output", "A/create_work_including_eval", "B/evaluate_output", "B/prove_existing_output"}) {
        const auto& summary = source.at("summaries").at(operation);
        for (const auto* field : {"wall_ms", "cpu_ms"}) {
            const auto mean = summary.at(field).at("mean").get<double>();
            Require(std::isfinite(mean) && mean >= 0 && JsonNumber(summary.at(field).at("samples")) == corpus.rounds,
                    "Replay baseline generation summary is invalid");
        }
        baseline[operation] = summary;
    }
    Json report{{"schema", 2}, {"prototype", "common_class_group_eight_round_batch"}, {"mode", "replay"},
        {"contains_corpus", false}, {"config", source.at("config")}, {"measurements", Json::array()},
        {"source", {{"path", path.string()}, {"sha256", Hex(sourceHash)}, {"bytes", size}}},
        {"baseline_generation_costs", {{"measured_in_source_file", true}, {"summaries", baseline}}}};
    report["config"]["verify_repeats"] = options.repeats;
    report["config"]["grouping"] = GroupingName(corpus.grouping);
    report["config"]["completed_groups"] = batch::GroupCount(corpus.rounds);
    report["config"]["trailing_rounds"] = corpus.rounds % 8;
    const auto Add = [&](const char* scheme, const char* operation, std::uint64_t index, unsigned repeat, const Timing& timing) {
        auto row = TimingJson(timing);
        row.update({{"case", scheme}, {"operation", operation}, {"round_or_window_start", index}, {"repeat", repeat}});
        report["measurements"].push_back(std::move(row));
    };
    std::unique_ptr<batch::Engine> engine;
    Add("B", "initialize_group", 0, 0, Measure([&](batch::Timings&) {
        engine = std::make_unique<batch::Engine>(corpus.context);
    }));
    for (std::uint64_t round = 0; round < corpus.rounds; ++round) {
        for (unsigned repeat = 0; repeat < options.repeats; ++repeat) {
            Add("A", "verify_individual", round, repeat, Measure([&](batch::Timings&) {
                Require(work::VerifyWork(corpus.legacy[round], corpus.context.chainId, corpus.context.publicKey,
                                        Anchor(round), corpus.context.iterations), "Replay A verification failed");
            }));
            Add("B", "verify_individual", round, repeat, Measure([&](batch::Timings& stages) {
                Require(engine->Verify(corpus.records[round], corpus.proofs[round], &stages), "Replay B verification failed");
            }));
        }
        std::cout << Json{{"case", "replay_AB"}, {"completed", round + 1}, {"total", corpus.rounds}}.dump() << '\n' << std::flush;
    }
    std::uint64_t equalProofs = 0;
    for (std::uint64_t index = 0; index < corpus.windows.size(); ++index) {
        const auto first = WindowFirst(index, corpus.grouping);
        const auto window = std::span<const batch::Record>(corpus.records).subspan(first, 8);
        batch::Proof regenerated{};
        Add("C", "prove_window", first, 0, Measure([&](batch::Timings& stages) {
            regenerated = corpus.grouping == Grouping::Fixed ? engine->ProveGroup(index, window, &stages) :
                                                              engine->BatchProve(window, &stages);
        }));
        Require(regenerated == corpus.windows[index], "Regenerated window proof differs from source at round " + std::to_string(first));
        ++equalProofs;
        for (unsigned repeat = 0; repeat < options.repeats; ++repeat)
            Add("C", "verify_window", first, repeat, Measure([&](batch::Timings& stages) {
                Require(ExpectedWindow(window, first, first ? corpus.records[first - 1].output : batch::Element{}) &&
                        (corpus.grouping == Grouping::Fixed ? engine->VerifyGroup(index, window, corpus.windows[index], &stages) :
                                                            engine->BatchVerify(window, corpus.windows[index], &stages)), "Replay C verification failed");
            }));
        std::cout << Json{{"case", "replay_C"}, {"completed", index + 1}, {"total", corpus.windows.size()}}.dump() << '\n' << std::flush;
    }
    MeasureTickets(report, options, corpus.context, corpus.legacy, *engine, corpus.records, corpus.proofs, corpus.windows);
    if (options.rounds >= 32)
        Require(report.at("ticket_groups") == source.at("ticket_groups"), "Replay changed full-ticket groups");
    report["window_proof_comparison"] = {{"compared", equalProofs}, {"byte_identical", equalProofs},
        {"all_match", equalProofs == corpus.windows.size()}};
    report["summaries"] = Summaries(report.at("measurements"));
    const auto sourceEvalCpu = baseline.at("B/evaluate_output").at("cpu_ms").at("mean").get<double>();
    const auto windowCpu = corpus.windows.empty() ? 0 : report.at("summaries").at("C/prove_window").at("cpu_ms").at("mean").get<double>();
    const auto steadyCpu = sourceEvalCpu + windowCpu / (corpus.grouping == Grouping::Fixed ? 8 : 1);
    report["C_generation_estimate_using_source_eval"] = {
        {"source_eval_cpu_ms", sourceEvalCpu}, {"current_window_proof_cpu_ms", windowCpu},
        {"steady_cpu_ms_per_32_second_period", corpus.windows.empty() ? Json(nullptr) : Json(steadyCpu)},
        {"steady_average_cores", corpus.windows.empty() ? Json(nullptr) : Json(steadyCpu / 32000)},
        {"amortized_cpu_ms_per_32_second_period", sourceEvalCpu + windowCpu * double(corpus.windows.size()) / options.rounds},
        {"amortized_average_cores", (sourceEvalCpu + windowCpu * double(corpus.windows.size()) / options.rounds) / 32000}};
    report["sizes"] = source.at("sizes");
    report["timing_notes"] = {
        "Replay verifies every source A/B/C proof, regenerates every C window proof, and compares regenerated and source witnesses byte for byte.",
        "Replay does not evaluate A/B outputs or create A/B individual proofs. Their generation summaries are copied only into baseline_generation_costs, with the input path and SHA-256 in source.",
        "C_generation_estimate_using_source_eval adds the source B output-evaluation CPU cost to the newly measured C window-proof CPU cost; it is a mixed estimate, not a new full-generation measurement.",
        "New measurements contain full A/B/C verification, C proof generation, group initialization and the same four groups on two persistent proof workers.",
        "Full verification includes HashToGroup and aggregate construction. Ticket timing excludes signatures, network and database access.",
        "The output omits the source corpus; retain the original JSON identified by source.sha256."};
    report["valid"] = true;
    return report;
}
} // namespace

int main(int argc, char** argv) {
    try {
        const auto options = Parse(argc, argv);
        Require(sodium_init() >= 0, "sodium_init failed");
        auto report = options.selfTest ? SelfTest() : (options.replay.empty() ? Benchmark(options) : Replay(options));
        if (options.selfTest) report["replay_parsing"] = ReplayParsingSelfTest();
        if (!options.output.empty()) {
            if (!options.output.parent_path().empty()) std::filesystem::create_directories(options.output.parent_path());
            std::ofstream stream(options.output, std::ios::binary);
            stream << report.dump(2) << '\n'; stream.close();
            Require(bool(stream), "Cannot save benchmark JSON");
        }
        std::cout << (options.selfTest ? report : Json{{"valid", true}, {"output", options.output.string()},
            {"rounds", report.at("config").at("rounds")}, {"windows", report.at("config").at("windows")}}).dump() << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n'; return 1;
    }
}
