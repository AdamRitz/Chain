#pragma once

#include "VdfRules.h"
#include <utility>

namespace chain::work_consensus {

// An existing chain activates at a legacy round boundary. The wall-clock slot
// is persisted separately, so its old genesis and saved Work remain unchanged.
struct FixedScheduleActivation {
    std::uint64_t startEpoch = UINT64_MAX;
    std::uint64_t startSlot = 0;
    bool operator==(const FixedScheduleActivation&) const = default;
};
inline FixedScheduleActivation fixedSchedule;

[[nodiscard]] inline bool FixedEnabledForEpoch(std::uint64_t epoch) noexcept {
    return fixedSchedule.startEpoch != UINT64_MAX && epoch >= fixedSchedule.startEpoch;
}
[[nodiscard]] inline std::uint64_t FixedActivationHeight(const vdf_consensus::Config& config) {
    return vdf_consensus::EpochStart(fixedSchedule.startEpoch, config);
}
[[nodiscard]] inline bool FixedEnabledForHeight(std::uint64_t height,
    const vdf_consensus::Config& config) noexcept {
    return fixedSchedule.startEpoch != UINT64_MAX && config.workElection && config.epochBlocks && height >= 2 &&
        (height - 2) / config.epochBlocks >= fixedSchedule.startEpoch;
}
[[nodiscard]] inline std::uint64_t FixedEpochAtSlot(std::uint64_t slot,
    const vdf_consensus::Config& config) {
    if (fixedSchedule.startEpoch == UINT64_MAX || !config.epochBlocks ||
        fixedSchedule.startSlot < vdf_consensus::StartSlot(config) || slot < fixedSchedule.startSlot)
        throw std::invalid_argument("Slot precedes fixed schedule activation");
    const auto elapsed = (slot - fixedSchedule.startSlot) / config.epochBlocks;
    if (elapsed > UINT64_MAX - fixedSchedule.startEpoch)
        throw std::invalid_argument("Fixed schedule round overflow");
    return fixedSchedule.startEpoch + elapsed;
}
[[nodiscard]] inline std::uint64_t FixedEpoch(std::uint64_t height, std::uint64_t slot,
    const vdf_consensus::Config& config) {
    return FixedEnabledForHeight(height, config) ? FixedEpochAtSlot(slot, config) : vdf_consensus::Epoch(height, config);
}
[[nodiscard]] inline std::uint64_t FixedEpochStartSlot(std::uint64_t epoch,
    const vdf_consensus::Config& config) {
    if (!FixedEnabledForEpoch(epoch) || !config.epochBlocks ||
        epoch - fixedSchedule.startEpoch > (UINT64_MAX - fixedSchedule.startSlot) / config.epochBlocks)
        throw std::invalid_argument("Invalid fixed schedule round");
    return fixedSchedule.startSlot + (epoch - fixedSchedule.startEpoch) * config.epochBlocks;
}

// The caller supplies only blocks on the selected parent branch, in slot order.
// Empty positions are derived from that branch, never from arrival timestamps.
[[nodiscard]] inline vdf_consensus::Digest FixedRoundAnchor(const vdf_consensus::Digest& chainId,
    std::uint64_t epoch,
    std::span<const std::pair<std::uint64_t, vdf_consensus::Digest>> blocks,
    const vdf_consensus::Config& config) {
    const auto start = FixedEpochStartSlot(epoch, config);
    if (config.epochBlocks - 1 > UINT64_MAX - start)
        throw std::invalid_argument("Fixed round slot overflow");
    std::vector<std::uint8_t> bytes(24 + config.epochBlocks * 33, 0);
    vdf_consensus::detail::Write64(bytes.data(), epoch);
    vdf_consensus::detail::Write64(bytes.data() + 8, start);
    vdf_consensus::detail::Write64(bytes.data() + 16, config.epochBlocks);
    std::optional<std::uint64_t> previous;
    for (const auto& [slot, hash] : blocks) {
        if (slot < start || slot - start >= config.epochBlocks || (previous && slot <= *previous))
            throw std::invalid_argument("Invalid block in fixed round anchor");
        const auto offset = 24 + (slot - start) * 33;
        bytes[offset] = 1;
        std::copy(hash.begin(), hash.end(), bytes.begin() + offset + 1);
        previous = slot;
    }
    return vdf_election::detail::Hash("Chain/WorkElection/FixedSlotAnchor/v1", {chainId, bytes});
}

} // namespace chain::work_consensus
