#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace chain::work_batch_vdf {

// Independent benchmark prototype. Production Work VDF keeps its existing API.
inline constexpr std::uint32_t kVersion = 1;
inline constexpr std::size_t kElementBytes = 100;
inline constexpr std::size_t kWindowSize = 8;
inline constexpr int kDiscriminantBits = 1024;
using Digest = std::array<std::uint8_t, 32>;
using PublicKey = Digest;
using Element = std::array<std::uint8_t, kElementBytes>;
using Proof = Element;

struct Context {
    Digest chainId{};
    PublicKey publicKey{};
    std::uint64_t iterations = 65536;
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

class Engine {
    struct Impl;
    std::shared_ptr<const Impl> impl_;
public:
    // Group generation is performed here, once per engine. The group depends
    // on chainId and scheme version, not on the node key or individual round.
    explicit Engine(const Context& context);
    [[nodiscard]] const Context& Parameters() const noexcept;
    [[nodiscard]] Element HashToGroup(const Input& input, Timings* timings = nullptr) const;
    [[nodiscard]] Record Eval(const Input& input, Timings* timings = nullptr) const;
    [[nodiscard]] Proof Prove(const Record& record, Timings* timings = nullptr) const;
    [[nodiscard]] bool Verify(const Record& record, const Proof& proof,
                              Timings* timings = nullptr) const noexcept;
    // Exactly eight consecutive rounds, with all internal previous-output
    // links checked. The caller supplies the canonical anchors and first link.
    [[nodiscard]] Proof BatchProve(std::span<const Record> records, Timings* timings = nullptr) const;
    [[nodiscard]] bool BatchVerify(std::span<const Record> records, const Proof& proof,
                                   Timings* timings = nullptr) const noexcept;
};

namespace testing {
// Deterministic arithmetic checks against eight independent exponentiations.
[[nodiscard]] bool CheckMultiExponentiation() noexcept;
}

} // namespace chain::work_batch_vdf
