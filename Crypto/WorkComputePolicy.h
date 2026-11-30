#pragma once

#include "WorkBatchVdf.h"
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace chain::work_compute {

// Local scheduling only. A decision applies to one complete, aligned proof
// group and is saved before Eval starts, including decisions to skip a group.
struct GroupDecision {
    std::uint64_t group = 0;
    std::uint8_t percent = 100;
    std::uint8_t draw = 0;
    [[nodiscard]] bool Compute() const noexcept { return draw < percent; }
};

[[nodiscard]] inline GroupDecision ChooseGroup(std::uint64_t group, unsigned percent, unsigned draw) {
    if (percent > 100 || draw >= 100) throw std::invalid_argument("Work compute percent must be 0..100 and draw 0..99");
    return {group, static_cast<std::uint8_t>(percent), static_cast<std::uint8_t>(draw)};
}

[[nodiscard]] inline std::array<std::uint8_t,16> EncodeDecision(const GroupDecision& decision) {
    (void)ChooseGroup(decision.group,decision.percent,decision.draw);
    std::array<std::uint8_t,16> bytes{'W','C','M','P',1,decision.percent,decision.draw,0};
    for (unsigned i=0;i<8;++i) bytes[8+i]=static_cast<std::uint8_t>(decision.group>>(i*8));
    return bytes;
}

[[nodiscard]] inline GroupDecision DecodeDecision(std::span<const std::uint8_t> bytes,std::uint64_t group) {
    if (bytes.size()!=16 || bytes[0]!='W' || bytes[1]!='C' || bytes[2]!='M' || bytes[3]!='P' || bytes[4]!=1 || bytes[7]!=0)
        throw std::invalid_argument("Invalid saved Work compute decision");
    std::uint64_t savedGroup=0;
    for (unsigned i=0;i<8;++i) savedGroup|=std::uint64_t(bytes[8+i])<<(i*8);
    if (savedGroup!=group) throw std::invalid_argument("Saved Work compute group changed");
    return ChooseGroup(savedGroup,bytes[5],bytes[6]);
}

// If the first computed group starts after round zero, initialize its first
// predecessor with a canonical group element. No missing historical Eval is
// performed. Subsequent computed groups continue from our last stored output.
[[nodiscard]] inline work_batch_vdf::Element InitialPrevious(
        const work_batch_vdf::Context& context,std::uint64_t firstRound,const work_batch_vdf::Digest& anchor) {
    if (!firstRound) return {};
    return work_batch_vdf::Engine(context).HashToGroup({0,anchor,{}});
}

} // namespace chain::work_compute
