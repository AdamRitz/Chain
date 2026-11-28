// Standalone eight-round measurement. Link the already validated chain_vdf library.
#include "WorkBatchVdf.h"
#include <nlohmann/json.hpp>
#include <sodium.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

namespace batch = chain::work_batch_vdf;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
double CpuSeconds() {
    rusage value{};
    Require(getrusage(RUSAGE_SELF, &value) == 0, "getrusage failed");
    return value.ru_utime.tv_sec + value.ru_utime.tv_usec / 1e6 +
           value.ru_stime.tv_sec + value.ru_stime.tv_usec / 1e6;
}
struct Timing { double wall = 0, cpu = 0; batch::Timings stages{}; };
template<class F> Timing Measure(F&& action) {
    Timing result;
    const auto cpu = CpuSeconds();
    const auto start = Clock::now();
    action(result.stages);
    result.wall = std::chrono::duration<double>(Clock::now() - start).count();
    result.cpu = CpuSeconds() - cpu;
    return result;
}
Json Timed(const Timing& value) {
    return {{"wall_seconds", value.wall}, {"cpu_seconds", value.cpu},
            {"hash_seconds", value.stages.hash_ms / 1000}, {"eval_seconds", value.stages.eval_ms / 1000},
            {"aggregate_seconds", value.stages.aggregate_ms / 1000}, {"proof_seconds", value.stages.proof_ms / 1000},
            {"verify_seconds", value.stages.verify_ms / 1000}};
}
template<class T> std::string Hex(const T& bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (auto byte : bytes) { result += digits[byte >> 4]; result += digits[byte & 15]; }
    return result;
}
batch::Digest Fixture(std::string_view domain, std::uint64_t number = 0) {
    // Match the public fixtures in WorkBatchVdfBenchmark.cpp exactly.
    std::array<std::uint8_t, 8> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::uint8_t>(number >> (8 * i));
    batch::Digest digest{};
    crypto_generichash_state hash;
    Require(crypto_generichash_init(&hash, nullptr, 0, digest.size()) == 0, "Hash initialization failed");
    crypto_generichash_update(&hash, reinterpret_cast<const unsigned char*>(domain.data()), domain.size());
    crypto_generichash_update(&hash, bytes.data(), bytes.size());
    crypto_generichash_final(&hash, digest.data(), digest.size());
    return digest;
}
batch::Digest Anchor(std::uint64_t round) { return Fixture("Chain/BatchBenchmark/Anchor/v1", round); }
bool Expected(const std::array<batch::Record, 8>& records) {
    for (std::size_t i = 0; i < records.size(); ++i)
        if (records[i].input.round != i || records[i].input.anchor != Anchor(i) ||
            records[i].input.previousOutput != (i ? records[i - 1].output : batch::Element{})) return false;
    return true;
}
Json Summary(const std::vector<double>& values) {
    auto sorted = values;
    std::sort(sorted.begin(), sorted.end());
    const auto n = sorted.size();
    Require(n != 0, "Empty measurement set");
    const auto sum = std::accumulate(sorted.begin(), sorted.end(), 0.0);
    return {{"samples", n}, {"mean", sum / n}, {"median", n % 2 ? sorted[n / 2] : (sorted[n / 2 - 1] + sorted[n / 2]) / 2},
            {"minimum", sorted.front()}, {"maximum", sorted.back()}, {"sum", sum}};
}
void Save(const std::filesystem::path& path, const Json& report) {
    const auto bytes = report.dump(2) + '\n';
    const auto fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    Require(fd >= 0, "Output file exists or cannot be created");
    std::size_t at = 0;
    while (at < bytes.size()) {
        const auto count = ::write(fd, bytes.data() + at, bytes.size() - at);
        if (count <= 0) { ::close(fd); throw std::runtime_error("Cannot write measurement report"); }
        at += static_cast<std::size_t>(count);
    }
    const auto flushed = ::fsync(fd);
    const auto closed = ::close(fd);
    Require(flushed == 0 && closed == 0, "Cannot finish measurement report");
}

int main(int argc, char** argv) {
    try {
        std::uint64_t iterations = 3'000'000;
        unsigned repeats = 5;
        std::filesystem::path output;
        for (int i = 1; i < argc; ++i) {
            const std::string key = argv[i];
            Require(i + 1 < argc, "Missing option value");
            const std::string value = argv[++i];
            if (key == "--output") output = value;
            else {
                Require(!value.empty() && std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; }), "Expected unsigned decimal value");
                const auto number = std::stoull(value);
                if (key == "--iterations") iterations = number;
                else if (key == "--verify-repeats") { Require(number >= 1 && number <= 1000, "Invalid verification count"); repeats = static_cast<unsigned>(number); }
                else throw std::runtime_error("Unknown option: " + key);
            }
        }
        Require(iterations > 0 && iterations <= 100'000'000, "Iterations outside VDF range");
        Require(!output.empty() && !std::filesystem::exists(output), "Use a new output report path");
        Require(sodium_init() >= 0, "libsodium initialization failed");
        const batch::Context context{Fixture("Chain/BatchBenchmark/Chain/v1"), Fixture("Chain/BatchBenchmark/PublicKey/v1"), iterations};
        Json report{{"schema", 1}, {"kind", "work_fixed_group_generation"}, {"valid", false},
            {"config", {{"iterations", iterations}, {"rounds", 8}, {"groups", 1}, {"group_size", 8},
                        {"grouping", "fixed"}, {"verify_repeats", repeats}, {"period_seconds", 32},
                        {"chain_id", Hex(context.chainId)}, {"public_key", Hex(context.publicKey)},
                        {"discriminant_bits", batch::kDiscriminantBits}}},
            {"measurements", Json::array()}, {"records", Json::array()},
            {"ticket_comparison", {{"measured", false}, {"reason", "Eight distinct rounds and one group were generated"}}}};
        std::unique_ptr<batch::Engine> engine;
        report["initialize_group"] = Timed(Measure([&](batch::Timings&) { engine = std::make_unique<batch::Engine>(context); }));
        std::array<batch::Record, 8> records{};
        std::vector<double> evalWalls, evalCpus, verifyWalls, verifyCpus;
        for (std::size_t round = 0; round < records.size(); ++round) {
            const auto previous = round ? records[round - 1].output : batch::Element{};
            const auto timing = Measure([&](batch::Timings& stages) { records[round] = engine->Eval({round, Anchor(round), previous}, &stages); });
            auto row = Timed(timing);
            row.update({{"operation", "evaluate_output"}, {"round", round}});
            report["measurements"].push_back(row);
            evalWalls.push_back(timing.wall); evalCpus.push_back(timing.cpu);
            const auto& record = records[round];
            report["records"].push_back({{"round", round}, {"anchor", Hex(record.input.anchor)},
                {"previous_output", Hex(record.input.previousOutput)}, {"output", Hex(record.output)}});
            std::cout << row.dump() << '\n' << std::flush;
        }
        Require(Expected(records), "Generated Work context or previous output mismatch");
        batch::Proof proof{};
        const auto proving = Measure([&](batch::Timings& stages) { proof = engine->ProveGroup(0, records, &stages); });
        report["group_proof"] = Timed(proving);
        report["group_proof"].update({{"group", 0}, {"proof", Hex(proof)}});
        std::cout << Json{{"operation", "prove_group"}, {"group", 0}, {"timing", Timed(proving)}}.dump() << '\n' << std::flush;
        for (unsigned repeat = 0; repeat < repeats; ++repeat) {
            const auto timing = Measure([&](batch::Timings& stages) {
                Require(Expected(records) && engine->VerifyGroup(0, records, proof, &stages), "Valid group proof rejected");
            });
            auto row = Timed(timing);
            row.update({{"operation", "verify_group"}, {"repeat", repeat}, {"valid", true}});
            report["measurements"].push_back(row);
            verifyWalls.push_back(timing.wall); verifyCpus.push_back(timing.cpu);
            std::cout << row.dump() << '\n' << std::flush;
        }
        Json checks = Json::object();
        const auto Reject = [&](const char* name, auto&& valid) {
            Require(!valid(), "Modified Work group accepted"); checks[name] = true;
        };
        auto alteredProof = proof; alteredProof[50] ^= 1;
        Reject("changed_proof_rejected", [&] { return engine->VerifyGroup(0, records, alteredProof); });
        auto altered = records; altered.back().output = records[6].output;
        Reject("changed_canonical_output_rejected", [&] { return engine->VerifyGroup(0, altered, proof); });
        altered = records; altered[3].input.anchor[0] ^= 1;
        Reject("changed_anchor_rejected", [&] { return engine->VerifyGroup(0, altered, proof); });
        altered = records; std::swap(altered[0], altered[1]);
        Reject("changed_order_rejected", [&] { return engine->VerifyGroup(0, altered, proof); });
        Reject("changed_group_index_rejected", [&] { return engine->VerifyGroup(1, records, proof); });
        auto changedContext = context; changedContext.publicKey[0] ^= 1;
        const batch::Engine otherIdentity(changedContext);
        Reject("changed_identity_rejected", [&] { return otherIdentity.VerifyGroup(0, records, proof); });
        report["checks"] = std::move(checks);
        report["summary_seconds"] = {{"output_wall", Summary(evalWalls)}, {"output_cpu", Summary(evalCpus)},
            {"group_verification_wall", Summary(verifyWalls)}, {"group_verification_cpu", Summary(verifyCpus)}};
        const auto totalEval = std::accumulate(evalWalls.begin(), evalWalls.end(), 0.0);
        const auto totalCpu = std::accumulate(evalCpus.begin(), evalCpus.end(), 0.0);
        const auto averageEval = totalEval / records.size();
        const auto boundary = evalWalls.back() + proving.wall;
        const auto average = (totalEval + proving.wall) / records.size();
        const auto late = std::max(0.0, boundary - 32.0);
        report["generation"] = {{"measured_output_count", 8}, {"measured_group_proof_count", 1},
            {"total_wall_seconds", totalEval + proving.wall}, {"total_cpu_seconds", totalCpu + proving.cpu},
            {"last_round_output_plus_proof_seconds", boundary}};
        report["period_schedule_estimate"] = {{"period_seconds", 32}, {"average_service_seconds", average},
            {"average_below_period", average < 32.0}, {"group_boundary_exceeds_period", boundary > 32.0},
            {"boundary_delay_to_next_round_seconds", late},
            {"following_rounds_to_catch_up", averageEval < 32.0 ? Json(static_cast<std::uint64_t>(std::ceil(late / (32.0 - averageEval)))) : Json(nullptr)},
            {"basis", "Mean output time and one group proof; later rounds and periodic arrivals were not run"}};
        report["valid"] = true;
        Save(output, report);
        std::cout << Json{{"operation", "completed"}, {"valid", true}, {"output", output.string()},
            {"generation", report["generation"]}, {"period_schedule_estimate", report["period_schedule_estimate"]}}.dump() << '\n' << std::flush;
        return 0;
    } catch (const std::exception& error) {
        std::cerr << Json{{"valid", false}, {"error", error.what()}}.dump() << '\n';
        return 1;
    }
}
