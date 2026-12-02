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
PublishedCommittee ReadPublishedCommittee(const ChainHead& head) {
    namespace rules=chain::work_consensus;
    namespace vdf=chain::vdf_consensus;
    PublishedCommittee result;
    if(!head.producers||head.height==UINT64_MAX)return result;
    result.epoch=vdf::Epoch(head.height+1);
    if(!vdf::config.workElection) {
        for(const auto& item:head.producers->active)result.current.push_back(item.publicKey);
        for(const auto& item:head.producers->candidates)result.next.push_back(item.publicKey);
        result.ready=true;return result;
    }
    const auto& parent=head.producers->work;
    if(!parent){result.current=vdf::config.bootstrapProducers;result.ready=head.height==1;return result;}
    result.current=parent->committee;result.ready=true;
    const auto next=parent->electionVersion>=3?ReadyWorkCommittee(parent->pendingElection,parent->committee):
        (parent->frozen?optional(parent->nextCommittee):nullopt);
    if(result.epoch==parent->epoch) {
        if(next)result.next=*next;
    } else {
        result.ready=next.has_value();
        if(next)result.current=*next;
        if(parent->electionVersion>=3&&next)
            if(const auto following=ReadyWorkCommittee(parent->submittedElection,*next))result.next=*following;
    }
    return result;
}
optional<chain::work_consensus::State> ReadPublishedWorkState(const ChainHead& head,uint64_t slot) {
    namespace rules=chain::work_consensus;
    namespace vdf=chain::vdf_consensus;
    if(!vdf::config.workElection||!head.producers||head.height==UINT64_MAX)return nullopt;
    const auto& parent=head.producers->work;
    const auto lastSlot=parent?parent->lastSlot:vdf::StartSlot()-1;
    if(lastSlot==UINT64_MAX)return nullopt;
    slot=max(max(slot,vdf::StartSlot()),lastSlot+1);
    if(!parent) {
        if(head.height!=1)return nullopt;
        return rules::ForSlot(rules::Initialize(vdf::config,genesisRoot,0,slot,head.hash,
            vdf::config.bootstrapProducers,lastSlot),slot,vdf::config);
    }
    if(vdf::Epoch(head.height+1)==parent->epoch)return rules::ForSlot(*parent,slot,vdf::config);
    const auto committee=ReadPublishedCommittee(head);
    if(!committee.ready||!parent->frozen||parent->blocksProduced!=vdf::config.epochBlocks)return nullopt;
    auto state=rules::Initialize(vdf::config,parent->chainId,parent->epoch+1,slot,head.hash,committee.current,lastSlot);
    if(parent->electionVersion>=3)state.pendingElection=parent->submittedElection;
    return rules::ForSlot(state,slot,vdf::config);
}
optional<chain::work_consensus::Schedule> PublishedWorkSchedule(const ChainHead& head,uint64_t slot) {
    namespace rules=chain::work_consensus;
    namespace vdf=chain::vdf_consensus;
    if(!vdf::config.enabled||!vdf::config.workElection)return nullopt;
    const auto committee=ReadPublishedCommittee(head);
    if(!committee.ready)return nullopt;
    rules::State state;
    state.epoch=committee.epoch;state.committee=committee.current;
    const auto& parent=head.producers->work;
    state.startSlot=parent?slot:vdf::StartSlot();
    state.lastSlot=parent?parent->lastSlot:vdf::StartSlot()-1;
    if(parent&&parent->epoch==state.epoch) {
        state.startSlot=parent->startSlot;state.turn=parent->turn;
        state.blocksProduced=parent->blocksProduced;state.disqualifiedMask=parent->disqualifiedMask;
    }
    return rules::Preview(state,slot,vdf::config);
}
