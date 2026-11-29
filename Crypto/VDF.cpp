#include "VDF.h"
#include "WorkBatchVdf.h"
#include "WorkComputeControl.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <mutex>
#include <set>
#include <string_view>

// Upstream defines functions in headers. Keep them in this translation unit.
#include "verifier.h"
#include "prover_slow.h"

namespace chain::vdf {
namespace {

static_assert(kOutputBytes == BQFC_FORM_SIZE);
static_assert(kDiscriminantBits == BQFC_MAX_D_BITS);

struct ScratchForCall {
#if defined(__MINGW32__)
    chiavdf_scratch_scope<qfb_nucomp_ctx> nucomp;
    chiavdf_scratch_scope<qfb_nudupl_ctx> nudupl;
    chiavdf_scratch_scope<chiavdf_xgcd_partial_ctx> xgcd;
#endif
};

bool ValidIterations(std::uint64_t iterations) noexcept {
    return iterations != 0 && iterations <= kMaxIterations;
}

integer Discriminant(const Challenge& challenge) {
    std::vector<std::uint8_t> seed(challenge.begin(), challenge.end());
    return CreateDiscriminant(seed, kDiscriminantBits);
}

} // namespace

Proof Prove(const Challenge& challenge, std::uint64_t iterations) {
    if (!ValidIterations(iterations)) {
        throw std::invalid_argument("VDF iterations must be in [1, 100000000]");
    }
    [[maybe_unused]] ScratchForCall scratch;
    auto discriminant = Discriminant(challenge);
    auto x = DeserializeForm(discriminant, DEFAULT_ELEMENT, kOutputBytes, true);
    // The ordinary prover stores intermediate forms. Above one million
    // squarings, use upstream's checkpoint implementation to bound memory.
    const auto bytes = iterations <= 1'000'000
        ? ProveSlow(discriminant, x, iterations, "")
        : ProveSlowLowMemory(discriminant, x, iterations, "");
    if (bytes.size() != kProofBytes) {
        throw std::runtime_error("VDF prover returned an invalid proof length");
    }
    Proof proof{};
    std::copy(bytes.begin(), bytes.end(), proof.begin());
    return proof;
}

bool Verify(const Challenge& challenge, std::uint64_t iterations,
            std::span<const std::uint8_t> proof) noexcept {
    if (!ValidIterations(iterations) || proof.size() != kProofBytes) {
        return false;
    }
    try {
        [[maybe_unused]] ScratchForCall scratch;
        auto discriminant = Discriminant(challenge);
        auto x = DeserializeForm(discriminant, DEFAULT_ELEMENT, kOutputBytes, true);
        // Strict decoding checks the discriminant, reduced form and canonical
        // serialization, including zero padding for the identity and generator.
        auto y = DeserializeForm(discriminant, proof.data(), kOutputBytes, true);
        auto witness = DeserializeForm(discriminant, proof.data() + kOutputBytes, kOutputBytes, true);
        bool valid = false;
        VerifyWesolowskiProof(discriminant, x, y, witness, iterations, valid);
        return valid;
    } catch (...) {
        return false;
    }
}

} // namespace chain::vdf

namespace chain::work_batch_vdf {
namespace {

using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
struct Measure {
    double* value;
    Clock::time_point begin = Clock::now();
    ~Measure() { if (value) *value += std::chrono::duration<double, std::milli>(Clock::now() - begin).count(); }
};

void Append(Bytes& to, std::span<const std::uint8_t> from) {
    to.insert(to.end(), from.begin(), from.end());
}
void U64(Bytes& to, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) to.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}
Bytes Domain(std::string_view label) {
    Bytes result(label.begin(), label.end()); result.push_back(0); return result;
}
Digest Hash(std::span<const std::uint8_t> bytes) {
    Digest result{};
    picosha2::hash256(bytes.begin(), bytes.end(), result.begin(), result.end());
    return result;
}
integer SharedDiscriminant(const Digest& chainId) {
    // Parameters only: no proof or verification result is cached. Hold the
    // lock while creating D so concurrent first tickets use one computation.
    static std::mutex mutex;
    static std::vector<std::pair<Digest, integer>> groups;
    std::lock_guard lock(mutex);
    for (const auto& [chain, discriminant] : groups)
        if (chain == chainId) return discriminant;
    auto seed = Domain("Chain/WorkBatch/Group/v1");
    U64(seed, kVersion); Append(seed, chainId);
    const auto digest = Hash(seed);
    Bytes bytes(digest.begin(), digest.end());
    auto discriminant = CreateDiscriminant(bytes, kDiscriminantBits);
    if (groups.size() == 8) groups.erase(groups.begin());
    groups.emplace_back(chainId, discriminant);
    return discriminant;
}
Bytes GroupBytes(const integer& discriminant) {
    Bytes result(kDiscriminantBits / 8);
    std::size_t count = 0;
    mpz_export(result.data(), &count, 1, 1, 1, 0, discriminant.impl);
    if (count != result.size()) throw std::runtime_error("Unexpected Work batch discriminant size");
    return result; // D is always negative; this is its fixed-width magnitude.
}
Bytes ContextBytes(const Context& context, const integer& discriminant) {
    auto bytes = Domain("Chain/WorkBatch/Context/v1");
    U64(bytes, kVersion); Append(bytes, GroupBytes(discriminant));
    Append(bytes, context.chainId); Append(bytes, context.publicKey); U64(bytes, context.iterations);
    return bytes;
}
void AppendInput(Bytes& bytes, const Input& input) {
    U64(bytes, input.round); Append(bytes, input.anchor); Append(bytes, input.previousOutput);
}
Element Encode(form value, const integer& discriminant) {
    const auto bytes = SerializeForm(value, discriminant.num_bits());
    if (bytes.size() != kElementBytes) throw std::runtime_error("Invalid Work batch element size");
    Element result{}; std::copy(bytes.begin(), bytes.end(), result.begin()); return result;
}
form Decode(const Element& value, const integer& discriminant) {
    return DeserializeForm(discriminant, value.data(), value.size(), true);
}
void CheckInput(const Input& input, const integer& discriminant) {
    if (input.round == 0) {
        if (input.previousOutput != Element{}) throw std::invalid_argument("Round zero requires a zero previous output");
    } else {
        (void)Decode(input.previousOutput, discriminant);
    }
}

struct PreparedParameters {
    Bytes contextBytes;
    integer count, limit;
    unsigned bits = 0, length = 0;
    PreparedParameters() = default;
    PreparedParameters(const Context& context, const integer& discriminant)
        : contextBytes(ContextBytes(context, discriminant)), limit(root(-discriminant, 4)) {
        integer magnitude = -discriminant, upper;
        mpz_sqrt(upper.impl, magnitude.impl); mpz_fdiv_q_2exp(upper.impl, upper.impl, 1);
        count = (upper - integer(2)) / integer(2);
        integer last = count - integer(1);
        bits = static_cast<unsigned>(last.num_bits());
        length = (bits + 7) / 8;
    }
};

// Tonelli-Shanks for an odd prime and a nonzero quadratic residue.
integer SquareRoot(const integer& value, const integer& prime) {
    integer q = prime - integer(1);
    const auto s = mpz_scan1(q.impl, 0);
    mpz_fdiv_q_2exp(q.impl, q.impl, s);
    integer exponent = (q + integer(1)) / integer(2), x, t;
    mpz_powm(x.impl, value.impl, exponent.impl, prime.impl);
    mpz_powm(t.impl, value.impl, q.impl, prime.impl);
    if (t == integer(1)) return x;
    integer z(2), c;
    while (mpz_legendre(z.impl, prime.impl) != -1) z += integer(1);
    mpz_powm(c.impl, z.impl, q.impl, prime.impl);
    auto m = s;
    while (t != integer(1)) {
        integer squared = t;
        mp_bitcnt_t i = 0;
        do {
            mpz_mul(squared.impl, squared.impl, squared.impl);
            mpz_mod(squared.impl, squared.impl, prime.impl); ++i;
        } while (squared != integer(1) && i < m);
        if (i >= m) throw std::runtime_error("Invalid Work batch square root");
        integer b = c;
        for (mp_bitcnt_t n = 0; n < m - i - 1; ++n) {
            mpz_mul(b.impl, b.impl, b.impl); mpz_mod(b.impl, b.impl, prime.impl);
        }
        mpz_mul(x.impl, x.impl, b.impl); mpz_mod(x.impl, x.impl, prime.impl);
        mpz_mul(c.impl, b.impl, b.impl); mpz_mod(c.impl, c.impl, prime.impl);
        mpz_mul(t.impl, t.impl, c.impl); mpz_mod(t.impl, t.impl, prime.impl);
        m = i;
    }
    return x;
}

// Wesolowski's prime-ideal map: sample an odd prime a below sqrt(|D|)/2,
// require (D/a)=1, then construct (a,b,(b*b-D)/(4*a)). This does not publish
// a decomposition over a fixed small factor base. Sampling is uniform over
// the accepted split-prime forms, not over all class-group elements. See
// https://eprint.iacr.org/2024/034, Section 4.2/Figure 5, and
// https://eprint.iacr.org/2024/295, Section 4.1 and Lemma 1.
form MapCheckedInput(const PreparedParameters& parameters, const integer& discriminant, const Input& input) {
    auto seed = Domain("Chain/WorkBatch/HashToClassGroup/v1");
    Append(seed, parameters.contextBytes); AppendInput(seed, input);
    const auto digest = Hash(seed);
    const auto& count = parameters.count; // a=2*j+3, 0<=j<count, hence 3<=a<sqrt(|D|)/2.
    const auto bits = parameters.bits, length = parameters.length;
    for (std::uint64_t attempt = 0;; ++attempt) {
        if (attempt == std::numeric_limits<std::uint64_t>::max())
            throw std::runtime_error("Work batch hash counter exhausted");
        Bytes expanded;
        for (std::uint64_t block = 0; expanded.size() < length; ++block) {
            auto bytes = Domain("Chain/WorkBatch/HashToClassGroup/Expand/v1");
            Append(bytes, digest); U64(bytes, attempt); U64(bytes, block);
            const auto part = Hash(bytes); Append(expanded, part);
        }
        expanded.resize(length);
        if (bits % 8) expanded[0] &= static_cast<std::uint8_t>((1u << (bits % 8)) - 1);
        integer index(expanded.data(), expanded.size());
        if (index >= count) continue;
        integer a = index * integer(2) + integer(3);
        if (mpz_jacobi(discriminant.impl, a.impl) != 1 || !mpz_probab_prime_p(a.impl, 64)) continue;
        integer residue; mpz_mod(residue.impl, discriminant.impl, a.impl);
        integer b = SquareRoot(residue, a);
        if (mpz_even_p(b.impl)) b = a - b;
        auto sign = Domain("Chain/WorkBatch/HashToClassGroup/Sign/v1");
        Append(sign, digest); U64(sign, attempt);
        if (Hash(sign)[0] & 1) b = -b;
        auto result = form::from_abd(a, b, discriminant);
        if (result == form::identity(discriminant)) continue;
        return result;
    }
}

form MapInput(const PreparedParameters& parameters, const integer& discriminant, const Input& input) {
    CheckInput(input, discriminant);
    return MapCheckedInput(parameters, discriminant, input);
}

form Evaluate(form x, integer& discriminant, std::uint64_t iterations, const integer* preparedLimit = nullptr) {
    integer limit = preparedLimit ? *preparedLimit : root(-discriminant, 4);
    PulmarkReducer reducer;
    for (std::uint64_t i = 0; i < iterations; ++i) {
        if ((i & 4095) == 0) work_compute::Checkpoint();
        nudupl_form(x, x, discriminant, limit); reducer.reduce(x);
    }
    return x;
}

struct Statement {
    form x, y;
    Bytes transcript;
};
Statement SingleStatement(const PreparedParameters& parameters, integer& discriminant,
                          const Record& record, Timings* timings) {
    Measure timer{timings ? &timings->hash_ms : nullptr};
    Statement result{MapInput(parameters, discriminant, record.input), Decode(record.output, discriminant),
                     Domain("Chain/WorkBatch/SingleStatement/v1")};
    Append(result.transcript, parameters.contextBytes); AppendInput(result.transcript, record.input);
    Append(result.transcript, Encode(result.x, discriminant)); Append(result.transcript, record.output);
    return result;
}
form MultiExponentiate(std::span<const form> bases,
                       std::span<const integer> coefficients,
                       integer& discriminant, integer& limit, PulmarkReducer& reducer) {
    if (bases.empty() || bases.size() > kMaxGroupSize || bases.size() != coefficients.size())
        throw std::invalid_argument("Work batch requires 1..64 bases and matching coefficients");
    for (const auto& coefficient : coefficients) {
        if (mpz_sgn(coefficient.impl) < 0 || coefficient.num_bits() > 128)
            throw std::invalid_argument("Work batch coefficient must fit 128 bits");
    }
    // Each table contains all subset products of four bases. Across one bit
    // column, square once and multiply at most one entry from each table.
    std::vector<std::array<form, 16>> tables((bases.size() + 3) / 4);
    for (std::size_t group = 0; group < tables.size(); ++group) {
        auto& table = tables[group];
        table[0] = form::identity(discriminant);
        const auto width = std::min<std::size_t>(4, bases.size() - group * 4);
        for (unsigned mask = 1; mask < (1u << width); ++mask) {
            unsigned bit = 0;
            while (!(mask & (1u << bit))) ++bit;
            const auto rest = mask ^ (1u << bit);
            if (!rest) {
                table[mask] = bases[group * 4 + bit];
            } else {
                nucomp_form(table[mask], table[rest], bases[group * 4 + bit], discriminant, limit);
                reducer.reduce(table[mask]);
            }
        }
    }
    auto result = form::identity(discriminant);
    bool started = false;
    std::vector<unsigned> masks(tables.size());
    for (int bit = 127; bit >= 0; --bit) {
        std::fill(masks.begin(), masks.end(), 0);
        bool any = false;
        for (std::size_t group = 0; group < tables.size(); ++group) {
            const auto width = std::min<std::size_t>(4, bases.size() - group * 4);
            for (unsigned offset = 0; offset < width; ++offset) {
                if (mpz_tstbit(coefficients[group * 4 + offset].impl, static_cast<mp_bitcnt_t>(bit)))
                    masks[group] |= 1u << offset;
            }
            any = any || masks[group] != 0;
        }
        if (!started && !any) continue;
        if (started) {
            nudupl_form(result, result, discriminant, limit);
            reducer.reduce(result);
        }
        for (std::size_t group = 0; group < tables.size(); ++group) {
            if (!masks[group]) continue;
            if (!started) {
                result = tables[group][masks[group]];
                started = true;
            } else {
                nucomp_form(result, result, tables[group][masks[group]], discriminant, limit);
                reducer.reduce(result);
            }
        }
    }
    return result;
}
Statement BatchStatement(const Context& context, const PreparedParameters& parameters, integer& discriminant,
                         std::span<const Record> records, Timings* timings) {
    if (!context.groupSize || context.groupSize > kMaxGroupSize || records.size() != context.groupSize)
        throw std::invalid_argument("Work batch length must match the configured group size (1..64)");
    if (records.front().input.round > std::numeric_limits<std::uint64_t>::max() - (context.groupSize - 1))
        throw std::invalid_argument("Work batch round overflow");
    std::vector<form> xs, ys;
    xs.reserve(records.size()); ys.reserve(records.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (records[i].input.round != records.front().input.round + i ||
            (i && records[i].input.previousOutput != records[i - 1].output))
            throw std::invalid_argument("Work batch rounds are not continuous");
        Measure timer{timings ? &timings->hash_ms : nullptr};
        // Subsequent predecessors equal the previous output, already strictly
        // decoded below. Only the group's first predecessor needs its own decode.
        if (i == 0) CheckInput(records[i].input, discriminant);
        xs.push_back(MapCheckedInput(parameters, discriminant, records[i].input));
        ys.push_back(Decode(records[i].output, discriminant));
    }
    Measure timer{timings ? &timings->aggregate_ms : nullptr};
    auto transcript = Domain("Chain/WorkBatch/BatchStatement/v1");
    Append(transcript, parameters.contextBytes);
    U64(transcript, records.front().input.round); U64(transcript, records.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        AppendInput(transcript, records[i].input);
        Append(transcript, Encode(xs[i], discriminant)); Append(transcript, records[i].output);
    }
    const auto digest = Hash(transcript);
    Statement result{form::identity(discriminant), form::identity(discriminant), std::move(transcript)};
    integer limit = parameters.limit;
    PulmarkReducer reducer;
    std::vector<integer> coefficients(records.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        auto seed = Domain("Chain/WorkBatch/RandomExponent/v1");
        Append(seed, digest); U64(seed, i);
        const auto bytes = Hash(seed);
        coefficients[i] = integer(bytes.data(), 16); // 128-bit Random Exponents batching.
    }
    result.x = MultiExponentiate(xs, coefficients, discriminant, limit, reducer);
    result.y = MultiExponentiate(ys, coefficients, discriminant, limit, reducer);
    return result;
}
integer ProofPrime(const Statement& statement, integer& discriminant) {
    auto seed = Domain("Chain/WorkBatch/WesolowskiChallenge/v1");
    Append(seed, statement.transcript);
    Append(seed, Encode(statement.x, discriminant)); Append(seed, Encode(statement.y, discriminant));
    const auto digest = Hash(seed);
    return HashPrime(Bytes(digest.begin(), digest.end()), B_bits, {B_bits - 1});
}
Proof ProveStatement(Statement& statement, integer& discriminant, const PreparedParameters& parameters, std::uint64_t iterations) {
    const auto prime = ProofPrime(statement, discriminant);
    integer exponent(1), quotient;
    mpz_mul_2exp(exponent.impl, exponent.impl, static_cast<mp_bitcnt_t>(iterations));
    mpz_fdiv_q(quotient.impl, exponent.impl, prime.impl);
    integer limit = parameters.limit;
    PulmarkReducer reducer;
    auto proof = FastPowFormNucomp(statement.x, discriminant, quotient, limit, reducer,
                                 work_compute::CurrentCheckpoint() ? &work_compute::Checkpoint : nullptr);
    return Encode(proof, discriminant);
}
bool VerifyStatement(Statement& statement, integer& discriminant,
                     const PreparedParameters& parameters, std::uint64_t iterations, const Proof& proof) {
    auto witness = Decode(proof, discriminant);
    auto prime = ProofPrime(statement, discriminant);
    auto remainder = FastPow(2, iterations, prime);
    integer limit = parameters.limit;
    PulmarkReducer reducer;
    auto left = FastPowFormNucomp(witness, discriminant, prime, limit, reducer);
    auto right = FastPowFormNucomp(statement.x, discriminant, remainder, limit, reducer);
    nucomp_form(left, left, right, discriminant, limit); reducer.reduce(left);
    return left == statement.y;
}

} // namespace

std::uint64_t GroupCount(std::uint64_t completedRounds, std::uint32_t groupSize) noexcept {
    return groupSize && groupSize <= kMaxGroupSize ? completedRounds / groupSize : 0;
}
std::uint64_t GroupFirstRound(std::uint64_t group, std::uint32_t groupSize) {
    if (!groupSize || groupSize > kMaxGroupSize)
        throw std::invalid_argument("Work group size must be in [1, 64]");
    if (group > std::numeric_limits<std::uint64_t>::max() / groupSize)
        throw std::overflow_error("Work group round overflow");
    return group * groupSize;
}
bool IsGroupComplete(std::uint64_t completedRounds, std::uint32_t groupSize) noexcept {
    return groupSize && groupSize <= kMaxGroupSize && completedRounds != 0 && completedRounds % groupSize == 0;
}
std::vector<std::uint64_t> SampleGroups(
    const Context& context, const Digest& seed, std::uint64_t completedRounds,
    std::size_t requestedGroups) {
    if (!vdf::ValidIterations(context.iterations))
        throw std::invalid_argument("Invalid Work batch iterations");
    if (!context.groupSize || context.groupSize > kMaxGroupSize)
        throw std::invalid_argument("Work group size must be in [1, 64]");
    const auto available = GroupCount(completedRounds, context.groupSize);
    const auto count = std::min<std::uint64_t>(available, requestedGroups);
    if (!count) return {};
    if (count == available) {
        std::vector<std::uint64_t> result;
        result.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t group = 0; group < available; ++group) result.push_back(group);
        return result;
    }
    auto transcript = Domain("Chain/WorkBatch/SampleGroups/v1");
    U64(transcript, kVersion); Append(transcript, context.chainId);
    Append(transcript, context.publicKey); U64(transcript, context.iterations);
    Append(transcript, seed); U64(transcript, completedRounds); U64(transcript, requestedGroups);
    // Keep eight-round sampling byte-for-byte compatible with existing chains.
    if (context.groupSize != kWindowSize) U64(transcript, context.groupSize);
    const auto digest = Hash(transcript);
    std::uint64_t counter = 0;
    auto uniform = [&](std::uint64_t bound) {
        // Drop the first 2^64 mod bound values, leaving an exact multiple.
        const auto threshold = (std::uint64_t(0) - bound) % bound;
        for (;;) {
            if (counter == std::numeric_limits<std::uint64_t>::max())
                throw std::runtime_error("Work group sample counter exhausted");
            auto bytes = Domain("Chain/WorkBatch/SampleGroups/Draw/v1");
            Append(bytes, digest); U64(bytes, counter++);
            const auto hash = Hash(bytes);
            std::uint64_t value = 0;
            for (unsigned i = 0; i < 8; ++i) value |= std::uint64_t(hash[i]) << (8 * i);
            if (value >= threshold) return value % bound;
        }
    };
    // Floyd sampling needs one unbiased draw per selected group. The ordered
    // set makes the returned order independent of collisions during sampling.
    std::set<std::uint64_t> groups;
    for (std::uint64_t upper = available - count; upper < available; ++upper) {
        const auto sampled = uniform(upper + 1);
        if (!groups.insert(sampled).second) groups.insert(upper);
    }
    return {groups.begin(), groups.end()};
}

struct Engine::Impl {
    Context context;
    integer discriminant;
    PreparedParameters parameters;
    explicit Impl(const Context& value) : context(value) {
        if (!vdf::ValidIterations(context.iterations)) throw std::invalid_argument("Invalid Work batch iterations");
        if (!context.groupSize || context.groupSize > kMaxGroupSize)
            throw std::invalid_argument("Work group size must be in [1, 64]");
        discriminant = SharedDiscriminant(context.chainId);
        parameters = PreparedParameters(context, discriminant);
    }
};

Element EvaluateLegacyOutput(const Digest& challenge, std::uint64_t iterations, Timings* timings) {
    if (!vdf::ValidIterations(iterations)) throw std::invalid_argument("Invalid legacy VDF iterations");
    [[maybe_unused]] vdf::ScratchForCall scratch;
    integer discriminant;
    form x;
    {
        Measure timer{timings ? &timings->hash_ms : nullptr};
        discriminant = vdf::Discriminant(challenge);
        x = DeserializeForm(discriminant, DEFAULT_ELEMENT, kElementBytes, true);
    }
    Measure timer{timings ? &timings->eval_ms : nullptr};
    return Encode(Evaluate(x, discriminant, iterations), discriminant);
}
Engine::Engine(const Context& context) : impl_(std::make_shared<Impl>(context)) {}
const Context& Engine::Parameters() const noexcept { return impl_->context; }
Element Engine::HashToGroup(const Input& input, Timings* timings) const {
    [[maybe_unused]] vdf::ScratchForCall scratch;
    Measure timer{timings ? &timings->hash_ms : nullptr};
    return Encode(MapInput(impl_->parameters, impl_->discriminant, input), impl_->discriminant);
}
Record Engine::Eval(const Input& input, Timings* timings) const {
    [[maybe_unused]] vdf::ScratchForCall scratch;
    integer discriminant = impl_->discriminant;
    form x;
    {
        Measure timer{timings ? &timings->hash_ms : nullptr};
        x = MapInput(impl_->parameters, discriminant, input);
    }
    Measure timer{timings ? &timings->eval_ms : nullptr};
    return {input, Encode(Evaluate(x, discriminant, impl_->context.iterations, &impl_->parameters.limit), discriminant)};
}
Proof Engine::Prove(const Record& record, Timings* timings) const {
    [[maybe_unused]] vdf::ScratchForCall scratch;
    integer discriminant = impl_->discriminant;
    auto statement = SingleStatement(impl_->parameters, discriminant, record, timings);
    Measure timer{timings ? &timings->proof_ms : nullptr};
    return ProveStatement(statement, discriminant, impl_->parameters, impl_->context.iterations);
}
bool Engine::Verify(const Record& record, const Proof& proof, Timings* timings) const noexcept {
    try {
        [[maybe_unused]] vdf::ScratchForCall scratch;
        integer discriminant = impl_->discriminant;
        auto statement = SingleStatement(impl_->parameters, discriminant, record, timings);
        Measure timer{timings ? &timings->verify_ms : nullptr};
        return VerifyStatement(statement, discriminant, impl_->parameters, impl_->context.iterations, proof);
    } catch (...) { return false; }
}
Proof Engine::BatchProve(std::span<const Record> records, Timings* timings) const {
    [[maybe_unused]] vdf::ScratchForCall scratch;
    integer discriminant = impl_->discriminant;
    auto statement = BatchStatement(impl_->context, impl_->parameters, discriminant, records, timings);
    Measure timer{timings ? &timings->proof_ms : nullptr};
    return ProveStatement(statement, discriminant, impl_->parameters, impl_->context.iterations);
}
bool Engine::BatchVerify(std::span<const Record> records, const Proof& proof, Timings* timings) const noexcept {
    try {
        [[maybe_unused]] vdf::ScratchForCall scratch;
        integer discriminant = impl_->discriminant;
        auto statement = BatchStatement(impl_->context, impl_->parameters, discriminant, records, timings);
        Measure timer{timings ? &timings->verify_ms : nullptr};
        return VerifyStatement(statement, discriminant, impl_->parameters, impl_->context.iterations, proof);
    } catch (...) { return false; }
}
Proof Engine::ProveGroup(std::uint64_t group, std::span<const Record> records, Timings* timings) const {
    if (records.size() != impl_->context.groupSize ||
        records.front().input.round != GroupFirstRound(group, impl_->context.groupSize))
        throw std::invalid_argument("Work records do not match the fixed group");
    return BatchProve(records, timings);
}
bool Engine::VerifyGroup(std::uint64_t group, std::span<const Record> records,
                        const Proof& proof, Timings* timings) const noexcept {
    try {
        if (records.size() != impl_->context.groupSize ||
            records.front().input.round != GroupFirstRound(group, impl_->context.groupSize))
            return false;
        return BatchVerify(records, proof, timings);
    } catch (...) { return false; }
}

bool testing::CheckMultiExponentiation() noexcept {
    try {
        [[maybe_unused]] vdf::ScratchForCall scratch;
        Context context;
        context.chainId[0] = 0x5b;
        context.publicKey[0] = 0x71;
        auto seed = Domain("Chain/WorkBatch/Group/v1");
        U64(seed, kVersion); Append(seed, context.chainId);
        const auto digest = Hash(seed);
        Bytes groupSeed(digest.begin(), digest.end());
        auto discriminant = CreateDiscriminant(groupSeed, kDiscriminantBits);
        const PreparedParameters parameters(context, discriminant);
        integer limit = root(-discriminant, 4);
        PulmarkReducer reducer;
        std::array<form, kWindowSize> bases;
        for (std::size_t i = 0; i < bases.size(); ++i) {
            Input input;
            input.anchor[0] = static_cast<std::uint8_t>(i + 1);
            bases[i] = MapInput(parameters, discriminant, input);
        }
        std::array<integer, kWindowSize> coefficients;
        auto check = [&](const auto& values) {
            auto actual = MultiExponentiate(values, coefficients, discriminant, limit, reducer);
            auto expected = form::identity(discriminant);
            for (std::size_t i = 0; i < kWindowSize; ++i) {
                auto power = FastPowFormNucomp(values[i], discriminant, coefficients[i], limit, reducer);
                nucomp_form(expected, expected, power, discriminant, limit);
                reducer.reduce(expected);
            }
            return Encode(actual, discriminant) == Encode(expected, discriminant);
        };
        if (!check(bases)) return false; // All coefficients zero.
        for (std::size_t i = 0; i < kWindowSize; ++i) {
            coefficients.fill(integer(0));
            coefficients[i] = integer(1);
            if (!check(bases)) return false; // Both tables, all single entries.
        }
        for (std::size_t i : {std::size_t(0), kWindowSize - 1}) {
            coefficients.fill(integer(0));
            mpz_setbit(coefficients[i].impl, 127);
            if (!check(bases)) return false;
        }
        for (std::size_t i = 0; i < kWindowSize; ++i) {
            std::array<std::uint8_t, 16> bytes{};
            for (std::size_t j = 1; j < bytes.size(); ++j)
                bytes[j] = static_cast<std::uint8_t>(i * 29 + j * 17);
            coefficients[i] = integer(bytes.data(), bytes.size());
        }
        if (!check(bases)) return false; // Mixed coefficients with leading zero bytes.
        std::array<std::uint8_t, 16> maximum;
        maximum.fill(0xff);
        coefficients.fill(integer(maximum.data(), maximum.size()));
        if (!check(bases)) return false;
        auto identities = bases;
        for (std::size_t i = 0; i < kWindowSize; i += 2)
            identities[i] = form::identity(discriminant);
        if (!check(identities)) return false;
        identities.fill(form::identity(discriminant));
        if (!check(identities)) return false;
        auto repeated = bases;
        repeated.fill(bases.front());
        if (!check(repeated)) return false;
        // Exercise partial final tables and the largest supported group. The
        // base values may repeat: this compares arithmetic with separate powers.
        for (std::size_t count : {1u, 3u, 4u, 7u, 9u, 32u, 64u}) {
            std::vector<form> values;
            std::vector<integer> powers;
            values.reserve(count); powers.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                values.push_back(i % 5 != 4 ? bases[i % bases.size()] : form::identity(discriminant));
                std::array<std::uint8_t, 16> bytes{};
                for (std::size_t j = 0; j < bytes.size(); ++j)
                    bytes[j] = static_cast<std::uint8_t>(i * 29 + j * 17);
                powers.emplace_back(bytes.data(), bytes.size());
            }
            auto actual = MultiExponentiate(values, powers, discriminant, limit, reducer);
            auto expected = form::identity(discriminant);
            for (std::size_t i = 0; i < count; ++i) {
                auto power = FastPowFormNucomp(values[i], discriminant, powers[i], limit, reducer);
                nucomp_form(expected, expected, power, discriminant, limit);
                reducer.reduce(expected);
            }
            if (Encode(actual, discriminant) != Encode(expected, discriminant)) return false;
        }
        return true;
    } catch (...) { return false; }
}

} // namespace chain::work_batch_vdf
