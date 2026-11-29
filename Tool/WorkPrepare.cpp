// Prepare real historical Work from public chain anchors and node public keys.
// This executable does not open a ledger, read a signing key or start a node.
#include "../Crypto/WorkElection.h"
#include "Path.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

namespace {
namespace work = chain::work_election;
namespace fs = std::filesystem;
using Json = nlohmann::json;

struct Options {
    fs::path anchors, identities, output;
    unsigned threads = 2;
};

std::uint64_t Number(const std::string& value) {
    if (value.empty() || !std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; }))
        throw std::invalid_argument("Expected an unsigned decimal number");
    std::size_t used = 0;
    const auto number = std::stoull(value, &used);
    if (used != value.size()) throw std::invalid_argument("Invalid number");
    return number;
}

Options Parse(int argc, char** argv) {
    Options result;
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--help") {
            std::cout << "work_prepare --anchors anchors.json [--identities identities.json] --out ROOT [--threads 2]\n";
            std::exit(0);
        }
        if (i + 1 == argc) throw std::invalid_argument("Missing option value");
        const std::string value = argv[++i];
        if (option == "--anchors") result.anchors = Utf8Path(value);
        else if (option == "--identities") result.identities = Utf8Path(value);
        else if (option == "--out") result.output = Utf8Path(value);
        else if (option == "--threads") {
            const auto threads = Number(value);
            if (!threads || threads > 32) throw std::invalid_argument("threads must be in 1..32");
            result.threads = static_cast<unsigned>(threads);
        } else throw std::invalid_argument("Unknown option");
    }
    if (result.anchors.empty() || result.output.empty()) throw std::invalid_argument("--anchors and --out are required");
    return result;
}

fs::path NativePath(fs::path path) {
    path = fs::absolute(path).lexically_normal();
#ifdef _WIN32
    auto native = path.make_preferred().wstring();
    if (!native.starts_with(L"\\\\?\\"))
        native = native.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + native.substr(2) : L"\\\\?\\" + native;
    return fs::path(native);
#else
    return path;
#endif
}

Json ReadJson(const fs::path& path) {
    if (!fs::is_regular_file(path) || fs::file_size(path) > 64 * 1024 * 1024)
        throw std::invalid_argument("Input JSON must be a regular file no larger than 64 MiB");
    std::ifstream input(path);
    if (!input) throw std::runtime_error("Cannot open input JSON");
    // Do not echo malformed input: identities may include unrelated private fields.
    try {
        Json result;
        input >> result;
        if (input.bad()) throw std::runtime_error("Cannot read input JSON");
        return result;
    } catch (const Json::exception&) { throw std::invalid_argument("Invalid input JSON"); }
}

template<std::size_t N> std::string Hex(const std::array<std::uint8_t, N>& bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text(N * 2, '0');
    for (std::size_t i = 0; i < N; ++i) { text[2 * i] = digits[bytes[i] >> 4]; text[2 * i + 1] = digits[bytes[i] & 15]; }
    return text;
}

work::Digest Digest(const Json& value) {
    if (!value.is_string()) throw std::invalid_argument("Hash and public key fields must be hexadecimal strings");
    const auto& text = value.get_ref<const std::string&>();
    if (text.size() != 64) throw std::invalid_argument("Hash and public key fields require 64 hexadecimal characters");
    const auto digit = [](char c) -> unsigned {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        throw std::invalid_argument("Invalid hexadecimal hash or public key");
    };
    work::Digest result{};
    for (std::size_t i = 0; i < result.size(); ++i) result[i] = static_cast<std::uint8_t>((digit(text[2 * i]) << 4) | digit(text[2 * i + 1]));
    if (result == work::Digest{}) throw std::invalid_argument("Hash and public key fields must be nonzero");
    return result;
}

struct Inputs {
    work::Digest chain{};
    std::uint64_t iterations = 65536;
    std::uint16_t proofVersion = work::kVersion;
    std::uint32_t groups = 4, groupSize = 8;
    std::vector<work::Digest> anchors;
    std::vector<work::PublicKey> identities;
};

Inputs Load(const Options& options) {
    const auto manifest = ReadJson(NativePath(options.anchors));
    if (!manifest.is_object() || !manifest.contains("chain_id") || !manifest.contains("iterations") ||
        !manifest.contains("anchors")) throw std::invalid_argument("Anchor JSON requires chain_id, iterations and anchors");
    Inputs result;
    result.chain = Digest(manifest.at("chain_id"));
    if (!manifest.at("iterations").is_number_unsigned()) throw std::invalid_argument("iterations must be an unsigned integer");
    result.iterations = manifest.at("iterations").get<std::uint64_t>();
    if (!work::detail::ValidIterations(result.iterations)) throw std::invalid_argument("iterations must be in 4096..100000000");
    if (manifest.contains("proof_version")) {
        const auto& version = manifest.at("proof_version");
        if (!version.is_number_unsigned() || (version != work::kVersion && version != work::kGroupVersion))
            throw std::invalid_argument("proof_version must be 1 or 2");
        result.proofVersion = version.get<std::uint16_t>();
    }
    const auto readParameter = [&](const char* name, std::uint32_t fallback, std::size_t maximum) {
        if (!manifest.contains(name)) return fallback;
        const auto& value = manifest.at(name);
        if (!value.is_number_unsigned() || value.get<std::uint64_t>() == 0 || value.get<std::uint64_t>() > maximum)
            throw std::invalid_argument(std::string(name) + " is outside its supported range");
        return value.get<std::uint32_t>();
    };
    result.groups = readParameter("work_groups", result.groups, work::kMaxGroups);
    result.groupSize = readParameter("work_group_size", result.groupSize, work::kMaxGroupSize);
    if (std::uint64_t(result.groups) * result.groupSize > work::kMaxWorks)
        throw std::invalid_argument("work_groups * work_group_size must not exceed 256");
    const auto& anchors = manifest.at("anchors");
    if (!anchors.is_array() || anchors.empty() || anchors.size() > 100000)
        throw std::invalid_argument("anchors must contain 1..100000 consecutive rounds");
    for (std::size_t i = 0; i < anchors.size(); ++i) {
        const auto& entry = anchors[i];
        if (!entry.is_object() || !entry.contains("round") || !entry.at("round").is_number_unsigned() ||
            entry.at("round").get<std::uint64_t>() != i || !entry.contains("anchor"))
            throw std::invalid_argument("anchors must list every round in order starting at zero");
        result.anchors.push_back(Digest(entry.at("anchor")));
    }
    const auto identities = options.identities.empty() ? manifest.value("identities", Json{}) : ReadJson(NativePath(options.identities));
    if (!identities.is_array() || identities.empty() || identities.size() > 100000)
        throw std::invalid_argument("identities must contain 1..100000 public keys");
    std::unordered_set<std::string> seen;
    for (const auto& entry : identities) {
        if (!entry.is_string() && (!entry.is_object() || !entry.contains("public_key")))
            throw std::invalid_argument("An identity requires public_key");
        const auto key = Digest(entry.is_string() ? entry : entry.at("public_key"));
        if (!seen.insert(Hex(key)).second) throw std::invalid_argument("Identity public keys must be unique");
        result.identities.push_back(key);
    }
    return result;
}

work::Work ReadWork(const fs::path& path, const Inputs& input, const work::PublicKey& key,
                    std::size_t round, const work::Output& previous) {
    if (fs::is_symlink(path) || !fs::is_regular_file(path) || fs::file_size(path) != work::kEncodedWorkBytes)
        throw std::runtime_error("Existing Work is not a regular 346-byte record");
    std::ifstream stream(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(work::kEncodedWorkBytes);
    stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    work::Work result;
    if (!stream || stream.peek() != std::char_traits<char>::eof() || !work::DecodeWork(bytes, result) ||
        result.round != round || result.anchor != input.anchors[round] || result.previousOutput != previous ||
        !work::VerifyWork(result, input.chain, key, input.anchors[round], input.iterations))
        throw std::runtime_error("Existing Work failed context, previous output or VDF verification; file preserved");
    return result;
}

void WriteRecord(const fs::path& path, std::span<const std::uint8_t> bytes) {
    std::array<std::uint8_t, 8> random{};
    randombytes_buf(random.data(), random.size());
    auto temporary = path;
    temporary += ".tmp-" + Hex(random);
    struct Cleanup {
        const fs::path& path;
        ~Cleanup() { std::error_code ignored; fs::remove(path, ignored); }
    } cleanup{temporary};
    if (fs::exists(temporary) || fs::is_symlink(temporary)) throw std::runtime_error("Work temporary filename already exists");
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("Cannot create temporary Work file");
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    if (!output) throw std::runtime_error("Cannot write temporary Work file");
    // Linking a completed file publishes it atomically and never replaces an
    // existing destination. Both paths are on the same filesystem.
    std::error_code error;
    fs::create_hard_link(temporary, path, error);
    if (error) throw std::runtime_error("Cannot publish Work file without replacing an existing destination");
}

std::vector<std::uint8_t> ReadRecord(const fs::path& path, std::size_t size) {
    if (fs::is_symlink(path) || !fs::is_regular_file(path) || fs::file_size(path) != size)
        throw std::runtime_error("Existing Work data has an invalid file type or length; file preserved");
    std::ifstream stream(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(size);
    stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!stream || stream.peek() != std::char_traits<char>::eof()) throw std::runtime_error("Cannot read complete Work data");
    return bytes;
}

// Existing outputs are compared with a verified group or a freshly computed
// output. An output without its complete group never skips VDF evaluation.
bool StoreOutput(const fs::path& directory, const work::OutputRecord& record) {
    const auto path = directory / (std::to_string(record.input.round) + "-" + Hex(record.input.anchor) + ".output");
    const auto bytes = work::EncodeOutputRecord(record);
    if (fs::exists(path) || fs::is_symlink(path)) {
        if (ReadRecord(path, work::kEncodedOutputRecordBytes) != bytes)
            throw std::runtime_error("Existing Work output differs from verified or computed output; file preserved");
        return false;
    }
    WriteRecord(path, bytes);
    return true;
}

struct Counts {
    std::atomic<std::uint64_t> generated{0}, reused{0}, generatedOutputs{0}, reusedOutputs{0}, generatedGroups{0}, reusedGroups{0};
};

void PrepareGroups(const fs::path& base, const Inputs& input, const work::PublicKey& key,
                   std::size_t& round, Counts& counts, const std::atomic<bool>& stop) {
    const auto outputs = base / "outputs-v2", groups = base / "groups-v2";
    fs::create_directories(outputs);fs::create_directories(groups);
    const auto groupSize = std::size_t(input.groupSize);
    work::Output previous{};
    while (round < input.anchors.size() && !stop.load()) {
        const auto index = round / groupSize, count = std::min(groupSize, input.anchors.size() - round);
        const auto path = groups / (std::to_string(index) + "-" + Hex(input.anchors[round + count - 1]) + ".group");
        if (count == groupSize && (fs::exists(path) || fs::is_symlink(path))) {
            work::Group group;
            const auto bytes = ReadRecord(path, work::EncodedGroupSize(groupSize));
            if (!work::DecodeGroup(bytes, group) || group.index != index || group.previousOutput != previous ||
                group.anchors.size() != groupSize || group.outputs.size() != groupSize ||
                !std::equal(group.anchors.begin(), group.anchors.end(), input.anchors.begin() + round) ||
                !work::VerifyGroup(group, input.chain, key, input.iterations))
                throw std::runtime_error("Existing Work group failed context, previous output or VDF verification; file preserved");
            ++counts.reused;++counts.reusedGroups;
            for (std::size_t i = 0; i < groupSize; ++i, ++round) {
                work::OutputRecord record{{round, group.anchors[i], previous}, group.outputs[i]};
                if (StoreOutput(outputs, record)) ++counts.generated;else ++counts.reused;
                ++counts.reusedOutputs;previous = record.output;
            }
            continue;
        }
        std::vector<work::OutputRecord> records;records.reserve(count);
        for (std::size_t i = 0; i < count; ++i, ++round) {
            if (stop.load()) return;
            auto record = work::CreateOutput(input.chain, key, round, input.anchors[round], previous, input.iterations);
            if (StoreOutput(outputs, record)) ++counts.generated;else ++counts.reused;
            ++counts.generatedOutputs;previous = record.output;records.push_back(std::move(record));
        }
        if (count == groupSize) {
            auto group = work::CreateGroup(input.chain, key, index, records, input.iterations);
            if (!work::VerifyGroup(group, input.chain, key, input.iterations))
                throw std::runtime_error("Generated Work group failed VDF verification");
            WriteRecord(path, work::EncodeGroup(group));++counts.generated;++counts.generatedGroups;
        }
    }
}

Json Prepare(const Options& options, const Inputs& input) {
    const auto started = std::chrono::steady_clock::now();
    const auto root = NativePath(options.output) / "work-vdf" / Hex(input.chain);
    fs::create_directories(root);
    const auto count = std::min<std::size_t>(options.threads, input.identities.size());
    std::atomic<std::size_t> next{0};
    Counts counts;
    std::atomic<std::uint64_t> completed{0};
    std::atomic<bool> stop{false};
    std::mutex errorMutex;
    std::string firstError;
    const auto fail = [&](std::string message) {
        stop.store(true);
        std::lock_guard lock(errorMutex);
        if (firstError.empty()) firstError = std::move(message);
    };
    const auto run = [&] {
        while (!stop.load()) {
            const auto index = next.fetch_add(1);
            if (index >= input.identities.size()) return;
            std::size_t round = 0;
            try {
                const auto& key = input.identities[index];
                const auto base = root / Hex(key) / std::to_string(input.iterations);
                if (input.proofVersion == work::kGroupVersion) {
                    PrepareGroups(base, input, key, round, counts, stop);
                    if (stop.load()) return;
                    ++completed;continue;
                }
                const auto directory = base / "proofs";
                fs::create_directories(directory);
                work::Output previous{};
                for (; round < input.anchors.size(); ++round) {
                    if (stop.load()) return;
                    const auto path = directory / (std::to_string(round) + "-" + Hex(input.anchors[round]) + ".work");
                    work::Work record;
                    if (fs::exists(path) || fs::is_symlink(path)) {
                        record = ReadWork(path, input, key, round, previous);
                        ++counts.reused;
                    } else {
                        record = work::CreateWork(input.chain, key, round, input.anchors[round], previous, input.iterations);
                        if (!work::VerifyWork(record, input.chain, key, input.anchors[round], input.iterations))
                            throw std::runtime_error("Generated Work failed VDF verification");
                        WriteRecord(path, work::EncodeWork(record));
                        ++counts.generated;
                    }
                    previous = work::WorkOutput(record);
                }
                ++completed;
            } catch (const std::exception& error) {
                fail("Identity index " + std::to_string(index) + ", round " + std::to_string(round) + ": " + error.what());
            } catch (...) { fail("Work preparation failed with an unknown exception"); }
        }
    };
    std::vector<std::thread> workers;
    try {
        workers.reserve(count);
        for (std::size_t i = 0; i < count; ++i) workers.emplace_back(run);
    } catch (...) {
        stop.store(true);
        for (auto& worker : workers) worker.join();
        throw;
    }
    for (auto& worker : workers) worker.join();
    if (!firstError.empty()) throw std::runtime_error(firstError);
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    Json result = { {"status", "prepared"}, {"chain_id", Hex(input.chain)}, {"iterations", input.iterations},
             {"proof_version", input.proofVersion}, {"work_groups", input.groups}, {"work_group_size", input.groupSize},
             {"identities", completed.load()}, {"rounds_per_identity", input.anchors.size()},
             {"files", counts.generated.load() + counts.reused.load()}, {"generated", counts.generated.load()}, {"reused", counts.reused.load()},
             {"record_bytes", input.proofVersion == work::kGroupVersion ? work::kEncodedOutputRecordBytes : work::kEncodedWorkBytes},
             {"threads", count}, {"elapsed_seconds", elapsed} };
    if (input.proofVersion == work::kGroupVersion) {
        result.update({{"output_records", completed.load() * input.anchors.size()},
            {"group_proofs", completed.load() * (input.anchors.size() / input.groupSize)},
            {"group_record_bytes", work::EncodedGroupSize(input.groupSize)},
            {"generated_outputs", counts.generatedOutputs.load()}, {"reused_outputs", counts.reusedOutputs.load()},
            {"generated_groups", counts.generatedGroups.load()}, {"reused_groups", counts.reusedGroups.load()},
            {"tail_rounds", input.anchors.size() % input.groupSize}});
    }
    return result;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (sodium_init() < 0) throw std::runtime_error("Cannot initialize libsodium");
        const auto options = Parse(argc, argv);
        const auto input = Load(options);
        std::cout << Prepare(options, input).dump() << '\n';
        return 0;
    } catch (const nlohmann::json::exception&) {
        std::cerr << "Work preparation failed: invalid JSON field type\n";
    } catch (const std::exception& error) {
        std::cerr << "Work preparation failed: " << error.what() << '\n';
    }
    return 1;
}
