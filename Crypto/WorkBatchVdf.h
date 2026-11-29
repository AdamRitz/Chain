#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace chain::work_batch_vdf {

// Fixed-group Work VDF. Legacy Work uses its existing challenge-specific group.
inline constexpr std::uint32_t kVersion = 1;
inline constexpr std::size_t kElementBytes = 100;
inline constexpr std::size_t kWindowSize = 8;
inline constexpr std::uint32_t kMaxGroupSize = 64;
inline constexpr int kDiscriminantBits = 1024;
using Digest = std::array<std::uint8_t, 32>;
using PublicKey = Digest;
using Element = std::array<std::uint8_t, kElementBytes>;
using Proof = Element;

struct Context {
    Digest chainId{};
    PublicKey publicKey{};
    std::uint64_t iterations = 65536;
    std::uint32_t groupSize = kWindowSize;
    bool operator==(const Context&) const = default;
};
struct Input {
    std::uint64_t round = 0;
    Digest anchor{};
    Element previousOutput{};
    bool operator==(const Input&) const = default;
};
struct Record {
    Input input{};
    Element output{};
    bool operator==(const Record&) const = default;
};

// Accumulated wall-clock milliseconds. Hashing includes the map to the class
// group; aggregation includes transcript/coefficient construction and products.
// Proving excludes Eval: it constructs a new proof for an existing output.
struct Timings {
    double hash_ms = 0;
    double eval_ms = 0;
    double aggregate_ms = 0;
    double proof_ms = 0;
    double verify_ms = 0;
};

// Benchmark the unchanged challenge-specific group without constructing its
// proof. hash_ms includes discriminant generation; eval_ms is squaring only.
[[nodiscard]] Element EvaluateLegacyOutput(const Digest& challenge, std::uint64_t iterations,
                                           Timings* timings = nullptr);

// Rounds are zero-based. A complete group covers [groupSize*g, groupSize*(g+1)-1].
// Invalid sizes return zero/false from the noexcept helpers; the other APIs throw.
[[nodiscard]] std::uint64_t GroupCount(std::uint64_t completedRounds,
                                      std::uint32_t groupSize = kWindowSize) noexcept;
[[nodiscard]] std::uint64_t GroupFirstRound(std::uint64_t group,
                                           std::uint32_t groupSize = kWindowSize);
// Call after completing each round: true at positive multiples of groupSize.
[[nodiscard]] bool IsGroupComplete(std::uint64_t completedRounds,
                                   std::uint32_t groupSize = kWindowSize) noexcept;
// Sorted group indices sampled uniformly without replacement. An unfinished
// tail is excluded; returns every complete group if fewer than requested exist.
[[nodiscard]] std::vector<std::uint64_t> SampleGroups(
    const Context& context, const Digest& seed, std::uint64_t completedRounds,
    std::size_t requestedGroups = 4);

class Engine {
    struct Impl;
    std::shared_ptr<const Impl> impl_;
public:
    // Common parameters are reused by chainId (at most eight chains retained).
    // Each engine owns its copy; the group is independent of key and round.
    explicit Engine(const Context& context);
    [[nodiscard]] const Context& Parameters() const noexcept;
    [[nodiscard]] Element HashToGroup(const Input& input, Timings* timings = nullptr) const;
    [[nodiscard]] Record Eval(const Input& input, Timings* timings = nullptr) const;
    [[nodiscard]] Proof Prove(const Record& record, Timings* timings = nullptr) const;
    [[nodiscard]] bool Verify(const Record& record, const Proof& proof,
                              Timings* timings = nullptr) const noexcept;
    // Exactly context.groupSize consecutive rounds (1..64), with all previous-output
    // links checked. The caller supplies the canonical anchors and first link.
    [[nodiscard]] Proof BatchProve(std::span<const Record> records, Timings* timings = nullptr) const;
    [[nodiscard]] bool BatchVerify(std::span<const Record> records, const Proof& proof,
                                   Timings* timings = nullptr) const noexcept;
    // Fixed groups additionally bind the requested group index to the first
    // round. The group proof uses the same mathematical format as BatchProve.
    [[nodiscard]] Proof ProveGroup(std::uint64_t group, std::span<const Record> records,
                                  Timings* timings = nullptr) const;
    [[nodiscard]] bool VerifyGroup(std::uint64_t group, std::span<const Record> records,
                                  const Proof& proof, Timings* timings = nullptr) const noexcept;
};

namespace testing {
// Deterministic arithmetic checks against independent exponentiations.
[[nodiscard]] bool CheckMultiExponentiation() noexcept;
}

} // namespace chain::work_batch_vdf
