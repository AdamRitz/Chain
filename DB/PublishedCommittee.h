#pragma once

// Reads only immutable committed state and completed election results.
// It never starts proof verification or waits for the database commit lock.
struct PublishedCommittee {
    uint64_t epoch=0;
    bool ready=false;
    vector<array<uint8_t,32>> current,next;
};
optional<vector<array<uint8_t,32>>> ReadyWorkCommittee(
        const shared_ptr<const chain::work_consensus::DeferredElection>& election,
        const vector<array<uint8_t,32>>& fallback) {
    if(!election)return fallback;
    const auto ready=chain::work_consensus::deferredElections.Ready(*election);
    if(!ready)return nullopt;
    return ready->members.size()==5?ready->members:fallback;
}
optional<chain::work_consensus::State> ReadPublishedWorkState(const ChainHead& head,uint64_t slot) {
    namespace rules=chain::work_consensus;
    namespace vdf=chain::vdf_consensus;
    if(!vdf::config.workElection||!head.producers||head.height==UINT64_MAX)return nullopt;
    const auto& parent=head.producers->work;
    const auto lastSlot=parent?parent->lastSlot:vdf::StartSlot()-1;
    if(lastSlot==UINT64_MAX)return nullopt;
    slot=max(max(slot,vdf::StartSlot()),lastSlot+1);
    try {
        if(rules::FixedEnabledForHeight(head.height+1,vdf::config)) {
            slot=max(slot,rules::fixedSchedule.startSlot);
            if(parent)return rules::ForFixedSlot(*parent,slot,head.hash,vdf::config,false);
            if(head.height!=1||rules::fixedSchedule.startEpoch!=0)return nullopt;
            const auto epoch=rules::FixedEpochAtSlot(slot,vdf::config);
            return rules::ForSlot(rules::Initialize(vdf::config,genesisRoot,epoch,
                rules::FixedEpochStartSlot(epoch,vdf::config),head.hash,vdf::config.bootstrapProducers,lastSlot),slot,vdf::config);
        }
        if(!parent) {
            if(head.height!=1)return nullopt;
            return rules::ForSlot(rules::Initialize(vdf::config,genesisRoot,0,slot,head.hash,
                vdf::config.bootstrapProducers,lastSlot),slot,vdf::config);
        }
        if(vdf::Epoch(head.height+1)==parent->epoch)return rules::ForSlot(*parent,slot,vdf::config);
        if(!parent->frozen||parent->blocksProduced!=vdf::config.epochBlocks)return nullopt;
        const auto committee=parent->electionVersion>=3?ReadyWorkCommittee(parent->pendingElection,parent->committee):
            optional(parent->nextCommittee);
        if(!committee)return nullopt;
        auto state=rules::Initialize(vdf::config,parent->chainId,parent->epoch+1,slot,head.hash,*committee,lastSlot);
        if(parent->electionVersion>=3)state.pendingElection=parent->submittedElection;
        return rules::ForSlot(state,slot,vdf::config);
    } catch(const exception&) {
        return nullopt;
    }
}
PublishedCommittee ReadPublishedCommittee(const ChainHead& head,uint64_t slot=chain::vdf_consensus::CurrentSlot()) {
    namespace rules=chain::work_consensus;
    namespace vdf=chain::vdf_consensus;
    PublishedCommittee result;
    if(!head.producers||head.height==UINT64_MAX)return result;
    if(!vdf::config.workElection) {
        result.epoch=vdf::Epoch(head.height+1);
        for(const auto& item:head.producers->active)result.current.push_back(item.publicKey);
        for(const auto& item:head.producers->candidates)result.next.push_back(item.publicKey);
        result.ready=true;return result;
    }
    const auto& parent=head.producers->work;
    if(parent)result.current=parent->committee;
    const auto state=ReadPublishedWorkState(head,slot);
    if(!state)return result;
    result.epoch=state->epoch;result.current=state->committee;result.ready=true;
    const auto next=state->electionVersion>=3?ReadyWorkCommittee(state->pendingElection,state->committee):
        (state->frozen?optional(state->nextCommittee):nullopt);
    if(next)result.next=*next;
    if(!rules::FixedEnabledForHeight(head.height+1,vdf::config)&&parent&&state->epoch!=parent->epoch&&
            parent->electionVersion>=3) {
        if(const auto following=ReadyWorkCommittee(parent->submittedElection,state->committee))result.next=*following;
    }
    return result;
}
optional<chain::work_consensus::Schedule> PublishedWorkSchedule(const ChainHead& head,uint64_t slot) {
    namespace rules=chain::work_consensus;
    namespace vdf=chain::vdf_consensus;
    if(!vdf::config.enabled||!vdf::config.workElection)return nullopt;
    const auto state=ReadPublishedWorkState(head,slot);
    return state?rules::Preview(*state,slot,vdf::config):nullopt;
}
