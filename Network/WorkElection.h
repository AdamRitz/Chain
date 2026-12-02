#pragma once

// Included after the node identity and send functions in Vdf.h. One event
// thread coordinates election messages; mathematical work uses ComputePool.
#include "../Consensus/WorkRules.h"
#include "../Crypto/WorkComputeControl.h"
#include "../Crypto/WorkComputePolicy.h"
#include "WorkTicketQueue.h"
#include "WorkTicketRelay.h"
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <type_traits>

namespace WorkElection=chain::work_election;
namespace WorkRules=chain::work_consensus;

struct WorkRuntimeSet {
    WorkElection::BeaconContext context;
    vector<WorkElection::Commit> commits;
    vector<WorkElection::Reveal> reveals;
    vector<shared_ptr<const WorkElection::Ticket>> tickets;
    optional<WorkElection::Context> announcementContext;
    map<WorkElection::PublicKey,WorkRules::Announcement> announcements;
};
mutex workRuntimeMutex,workDiskMutex,workQueueMutex;
deque<WorkRuntimeSet> workRuntimeSets;
map<pair<uint64_t,array<uint8_t,32>>,WorkElection::Work> workLocalCache;
struct VerifiedLocalWorkGroup {WorkElection::Group group;array<uint8_t,32> encodedHash;};
map<pair<uint64_t,array<uint8_t,32>>,VerifiedLocalWorkGroup> workLocalGroups;
filesystem::path workCacheDirectory,workOutputDirectory,workGroupDirectory,workSecretDirectory,workDecisionDirectory;
unsigned workComputePercent=100;
bool workPauseWhileProducing=true;
thread workControlThread;
chain::work_queue::TicketQueue workTicketQueue;
bool workTicketStopping=false;
mutex workEventMutex;
condition_variable workEventReady;
deque<function<void()>> workEvents;
atomic<bool> workEventAccepting{false};
atomic<uint64_t> workWakeVersion{0};
// Accessed only on the election event thread. Completion callbacks return to
// that thread before changing election state or releasing ingress reservations.
size_t workAsyncTasks=0;
bool workTicketVerifying=false;
void WakeWorkControl() { ++workWakeVersion;workEventReady.notify_one(); }
bool PostWorkEvent(function<void()> action,bool completion=false) {
    {
        lock_guard lock(workEventMutex);
        if (!completion&&!workEventAccepting) return false;
        workEvents.push_back(std::move(action));
    }
    WakeWorkControl();return true;
}
void DrainWorkEvents() {
    // A busy receive queue must still allow phase transitions and broadcasts.
    const auto until=std::chrono::steady_clock::now()+milliseconds(10);
    do {
        function<void()> action;
        {lock_guard lock(workEventMutex);if(workEvents.empty()) break;action=std::move(workEvents.front());workEvents.pop_front();}
        action();
    } while (std::chrono::steady_clock::now()<until);
}
set<array<uint8_t,32>> workActiveMessages,workVerifiedMessages;
deque<array<uint8_t,32>> workVerifiedOrder;
size_t workPendingBytes=0,workPendingTickets=0,workPendingBeacons=0;
size_t workParsingTickets=0,workPendingTicketBytes=0,workPendingBeaconBytes=0;
uint64_t workCollectionStartSlot=0;
uint64_t workCollectionPhase=0;
uint8_t workCollectionStage=0;
atomic<uint64_t> workQueueRejected{0},workDuplicateMessages{0},workVerifiedTickets{0},workInvalidMessages{0};
atomic<uint64_t> workSkippedTickets{0};
atomic<uint64_t> workCollectedTickets{0},workTicketVerifyAttempts{0};
atomic<uint64_t> workDiskHits{0},workComputedRounds{0},workComputeNs{0};
atomic<uint64_t> workProofVerifyNs{0},workProofChecks{0};
atomic<uint64_t> workLocalCompleted{0};
atomic<uint64_t> workStoredProofs{0};
atomic<uint64_t> workStoredOutputs{0},workComputedGroups{0};
atomic<uint64_t> workAvailableVersion{1},workSkippedGroups{0},workScanRound{0},workOwnMissingGroups{0};
atomic<uint64_t> workOwnTicketEpoch{0};
atomic<bool> workOwnTicketReady{false};
constexpr size_t workQueueTicketLimit=chain::work_queue::kCollectionCapacity,workQueueBeaconLimit=64;
constexpr size_t workQueueTicketByteLimit=chain::work_queue::kCollectionByteLimit,workQueueBeaconByteLimit=2*1024*1024;
mutex workRelayMutex;
chain::work_relay::State workRelay;
atomic<uint64_t> workInventorySent{0},workInventoryReceived{0},workRequestsSent{0},workBodiesSent{0},workRelayRetries{0};

array<uint8_t,32> WorkMessageHash(uint8_t type,span<const uint8_t> data) {
    array<uint8_t,32> hash{};crypto_generichash_state state;
    crypto_generichash_init(&state,nullptr,0,hash.size());
    crypto_generichash_update(&state,&type,1);
    crypto_generichash_update(&state,data.data(),data.size());
    crypto_generichash_final(&state,hash.data(),hash.size());return hash;
}
WorkRuntimeSet& WorkSetLocked(const WorkElection::BeaconContext& context) {
    auto it=find_if(workRuntimeSets.begin(),workRuntimeSets.end(),[&](const auto& item){return item.context==context;});
    if (it!=workRuntimeSets.end()) return *it;
    if (workRuntimeSets.size()>=8) {
        workRuntimeSets.pop_front();
        // A returning branch must be able to refill its evicted record set.
        lock_guard queueLock(workQueueMutex);workVerifiedMessages.clear();workVerifiedOrder.clear();
    }
    workRuntimeSets.push_back({context,{},{},{}});return workRuntimeSets.back();
}
WorkRuntimeSet ReadWorkSet(const WorkElection::BeaconContext& context) {
    lock_guard lock(workRuntimeMutex);
    for (const auto& item:workRuntimeSets) if (item.context==context) return item;
    return {context,{},{},{}};
}
void StoreWorkAnnouncement(const WorkElection::Context& context,const WorkRules::Announcement& announcement,
        const WorkRules::State& state) {
    lock_guard lock(workRuntimeMutex);auto& records=WorkSetLocked(WorkRules::BeaconContextFor(state));
    if (!records.announcementContext||*records.announcementContext!=context) {
        records.announcements.clear();records.announcementContext=context;
    }
    if (records.announcements.size()<chain::work_queue::kCollectionCapacity)
        records.announcements.emplace(announcement.publicKey,announcement);
}
vector<uint8_t> EncodeWorkTicketMessage(const WorkElection::Ticket& ticket,const WorkRules::Announcement* announcement) {
    if (VdfConsensus::config.workElectionVersion>=2) {
        if (!announcement||announcement->publicKey!=ticket.publicKey)
            throw runtime_error("Work ticket announcement signature is missing");
        return chain::work_queue::EncodeMessage(ticket,&announcement->signature);
    }
    return chain::work_queue::EncodeMessage(ticket);
}
bool WorkTicketLess(const WorkElection::Ticket& left,const WorkElection::Ticket& right) {
    return chain::work_queue::TicketLess(left,right);
}
vector<shared_ptr<const WorkElection::Ticket>> MergeWorkTickets(
        vector<shared_ptr<const WorkElection::Ticket>> records) {
    sort(records.begin(),records.end(),[](const auto& a,const auto& b){return WorkTicketLess(*a,*b);});
    vector<shared_ptr<const WorkElection::Ticket>> result;result.reserve(chain::work_queue::kSelectionSize);
    for (auto& record:records) {
        if (any_of(result.begin(),result.end(),[&](const auto& item){return item->publicKey==record->publicKey;})) continue;
        result.push_back(std::move(record));if (result.size()==chain::work_queue::kSelectionSize) break;
    }
    return result;
}
// The caller holds dbCommitMutex. A head can be committed before its slot
// ends, and the logical clock can move back during synchronization. Reading
// the upcoming round therefore previews at least the slot after that head.
// The producing path below always checks and signs the actual current slot.
WorkRules::State ReadWorkStateLocked(uint64_t slot,uint64_t* previewSlot=nullptr) {
    const auto parentSlot=DBVdfParentSlot();
    if (parentSlot==UINT64_MAX) throw runtime_error("Work parent slot overflow");
    slot=max(max(slot,VdfConsensus::StartSlot()),parentSlot+1);
    const auto height=DBReadBlockHeight()+1;
    if(WorkRules::FixedEnabledForHeight(height,VdfConsensus::config))slot=max(slot,WorkRules::fixedSchedule.startSlot);
    if (previewSlot) *previewSlot=slot;
    return WorkRules::ForSlot(DBWorkStateForNextBlock(height,slot),slot,VdfConsensus::config);
}
WorkRules::State ReadWorkState(uint64_t slot,uint64_t* previewSlot=nullptr) {
    shared_lock lock(dbCommitMutex);
    return ReadWorkStateLocked(slot,previewSlot);
}
bool WorkMember(const WorkRules::State& state,const WorkElection::PublicKey& key) {
    return find(state.committee.begin(),state.committee.end(),key)!=state.committee.end();
}
void UpdateWorkProductionPause(const WorkRules::State& state,uint64_t slot) {
    // With one member there is nobody to hand over to; keep accumulating Work.
    const auto nextSlot=state.lastSlot==UINT64_MAX?slot:max(slot,state.lastSlot+1);
    const auto schedule=WorkRules::Preview(state,nextSlot,VdfConsensus::config);
    const bool producing=workPauseWhileProducing&&produceBlocks&&vdfIdentityReady&&
        state.committee.size()>1&&schedule&&schedule->producer==vdfPublicKey;
    chain::work_compute::GetControl().SetProducing(producing);
    WorkElection::GetProofPool().SetElectionPaused(state.electionVersion>=3&&producing);
}
uint64_t WorkPhase(const WorkRules::State& state,uint64_t slot) {
    return slot>=state.startSlot?slot-state.startSlot:0;
}
bool WorkTicketCurrent(const WorkElection::Ticket& ticket,const WorkRules::State& state,uint64_t slot) {
    const auto phase=WorkPhase(state,slot);
    return state.seedReady&&!state.frozen&&phase>=VdfConsensus::config.revealEndSlot&&phase<VdfConsensus::config.proofEndSlot&&
        ticket.context==WorkRules::TicketContextFor(state,VdfConsensus::config);
}
bool WorkTicketCollecting(const WorkElection::Ticket& ticket,const WorkRules::State& state,uint64_t slot) {
    if (!WorkTicketCurrent(ticket,state,slot)) return false;
    if (VdfConsensus::config.workElectionVersion==1) return WorkPhase(state,slot)<VdfConsensus::config.ticketEndSlot;
    const auto stage=WorkRules::CollectionStage(state,slot,VdfConsensus::config);
    return stage&&WorkRules::ScoreAllowed(ticket.context,ticket.publicKey,stage==1?
        VdfConsensus::config.firstTicketPercent:VdfConsensus::config.secondTicketPercent);
}
bool WorkBroadcastScore(const WorkElection::Ticket& ticket,const WorkRules::State& state,uint64_t slot) {
    return WorkTicketCollecting(ticket,state,slot);
}
bool WorkTicketVerificationAllowed(const WorkElection::Ticket& ticket,const WorkRules::State& state,uint64_t slot,uint64_t) {
    if (!WorkTicketCurrent(ticket,state,slot)) return false;
    if (VdfConsensus::config.workElectionVersion==1) return WorkPhase(state,slot)>=VdfConsensus::config.ticketEndSlot;
    const auto stage=WorkRules::VerificationStage(state,slot,VdfConsensus::config);
    return stage&&WorkRules::AnnouncementAllowsTicket(state,ticket,stage,VdfConsensus::config);
}
vector<shared_ptr<const WorkElection::Ticket>> VerifiedWorkTickets(const WorkElection::Context& context,const WorkRules::State& state) {
    auto records=ReadWorkSet(WorkRules::BeaconContextFor(state)).tickets;
    erase_if(records,[&](const auto& item){return item->context!=context||
        (VdfConsensus::config.workElectionVersion>=2&&!WorkRules::AnnouncementAllowsTicket(state,*item,2,VdfConsensus::config));});
    records.insert(records.end(),state.pool.begin(),state.pool.end());records=MergeWorkTickets(std::move(records));
    return records;
}
bool WorkTicketCompetitive(const WorkElection::Ticket& ticket,const WorkRules::State& state) {
    const auto records=VerifiedWorkTickets(ticket.context,state);
    return chain::work_queue::IsCompetitive(ticket,records,chain::work_queue::kSelectionSize);
}
bool StoreWorkTicket(shared_ptr<const WorkElection::Ticket> record,const WorkRules::State& state) {
    lock_guard lock(workRuntimeMutex);auto& set=WorkSetLocked(WorkRules::BeaconContextFor(state));
    if (erase_if(set.tickets,[&](const auto& item){return item->context!=record->context;})) {
        lock_guard queueLock(workQueueMutex);workVerifiedMessages.clear();workVerifiedOrder.clear();
    }
    if (any_of(set.tickets.begin(),set.tickets.end(),[&](const auto& item){return item->publicKey==record->publicKey;})) return false;
    set.tickets.push_back(record);set.tickets=MergeWorkTickets(std::move(set.tickets));
    const bool kept=find(set.tickets.begin(),set.tickets.end(),record)!=set.tickets.end();
    if (kept) vdfOwnProofVersion++;return kept;
}
template<class Record> bool StoreWorkBeacon(const Record& record) {
    lock_guard lock(workRuntimeMutex);auto& set=WorkSetLocked(record.context);
    auto& records=[&]() -> auto& {
        if constexpr(is_same_v<Record,WorkElection::Commit>) return set.commits;
        else return set.reveals;
    }();
    const auto found=find_if(records.begin(),records.end(),[&](const auto& item){return item.publicKey==record.publicKey;});
    if (found!=records.end()) {
        if constexpr(is_same_v<Record,WorkElection::Reveal>) {
            if (*found!=record) {*found=record;vdfOwnProofVersion++;return true;}
        }
        return false;
    }
    records.push_back(record);vdfOwnProofVersion++;return true;
}
void PublishWorkMessage(uint8_t type,const vector<uint8_t>& encoded,uint64_t source=0) {
    BroadcastData(GenerateMessage(type,encoded),source);
}

optional<array<uint8_t,32>> WorkRelayContext() {
    lock_guard lock(workQueueMutex);
    if(!workTicketQueue.Context()||workTicketQueue.Closed()) return {};
    const auto slot=VdfConsensus::CurrentSlot();
    if(slot<workCollectionStartSlot) return {};
    const auto phase=slot-workCollectionStartSlot;
    if(!((phase>=VdfConsensus::config.revealEndSlot&&phase<VdfConsensus::config.ticketEndSlot)||
            (VdfConsensus::config.workElectionVersion>=2&&phase>=VdfConsensus::config.firstProofEndSlot&&
                phase<VdfConsensus::config.secondTicketEndSlot))) return {};
    return chain::work_relay::ContextHash(*workTicketQueue.Context());
}
// The caller is on the connection strand. Return success only after the frame
// and its byte reservation enter the actual per-connection send queue.
bool QueueWorkRelayFrame(const shared_ptr<Peer>& peer,uint8_t type,span<const uint8_t> payload) {
    if(peer->closed||peer->closePosted||peer->blockOnly) return false;
    auto frame=make_shared<const vector<uint8_t>>(GenerateMessage(type,payload));
    auto reservation=sendQueueBudget.TryReserve(peer->sendBudget,frame->size(),maxSendBytes,false,true);
    if(!reservation) {gossipDropped++;return false;}
    QueueData(peer,PendingSend{std::move(frame),std::move(reservation)});return !peer->closed;
}
void SendWorkInventory(const shared_ptr<Peer>& peer,const array<uint8_t,32>& context,vector<array<uint8_t,32>> hashes) {
    post(peer->strand,[peer,context,hashes=std::move(hashes)]() mutable {
        if(!peer->workTicketInventory||WorkRelayContext()!=optional(context)) return;
        const auto now=GetSteadyTime();peer->workTicketRelay.SetContext(context);
        erase_if(hashes,[&](const auto& hash){return !peer->workTicketRelay.Due(hash,now,false);});
        for(size_t at=0;at<hashes.size();at+=chain::work_relay::kInventoryLimit) {
            const auto chunk=span<const array<uint8_t,32>>(hashes).subspan(at,min(chain::work_relay::kInventoryLimit,hashes.size()-at));
            const auto bytes=chain::work_relay::Encode(context,chunk,chain::work_relay::kInventoryLimit);
            if(!QueueWorkRelayFrame(peer,63,bytes)) break;
            for(const auto& hash:chunk) peer->workTicketRelay.Mark(hash,now,false);
            workInventorySent+=chunk.size();
        }
    });
}
void SendWorkTicketBody(const shared_ptr<Peer>& peer,const array<uint8_t,32>& context,const array<uint8_t,32>& hash,
        shared_ptr<const vector<uint8_t>> bytes) {
    post(peer->strand,[peer,context,hash,bytes=std::move(bytes)] {
        if(WorkRelayContext()!=optional(context)) return;
        const auto now=GetSteadyTime();peer->workTicketRelay.SetContext(context);
        if(!peer->workTicketRelay.Due(hash,now,true)||!QueueWorkRelayFrame(peer,62,*bytes)) return;
        peer->workTicketRelay.Mark(hash,now,true);workBodiesSent++;
    });
}
void PublishWorkTicket(const WorkElection::Context& ticketContext,const vector<uint8_t>& bytes,uint64_t source=0) {
    const auto context=chain::work_relay::ContextHash(ticketContext),hash=WorkMessageHash(62,bytes);
    auto body=make_shared<const vector<uint8_t>>(bytes);
    {lock_guard lock(workRelayMutex);if(!workRelay.Store(context,hash,body)) return;}
    auto peers=SelectBroadcastPeers(source,hash,0,true);
    for(const auto& peer:peers) {
        if(peer->workTicketInventory) SendWorkInventory(peer,context,{hash});
        else SendWorkTicketBody(peer,context,hash,body);
    }
}
void RetryWorkTicketRequests() {
    const auto context=WorkRelayContext();if(!context) return;
    map<uint64_t,shared_ptr<Peer>> peers;set<uint64_t> live;
    {lock_guard lock(peerMutex);for(const auto& [key,peer]:peerPool)
        if(!peer->closePosted&&peer->port&&!peer->blockOnly&&peer->workTicketInventory) {peers.emplace(key,peer);live.insert(key);}}
    vector<chain::work_relay::Request> requests;
    {
        lock_guard queueLock(workQueueMutex);lock_guard relayLock(workRelayMutex);
        requests=workRelay.Requests(*context,GetSteadyTime(),live,[](const auto& hash) {
            return workActiveMessages.contains(hash)||workVerifiedMessages.contains(hash);
        });
    }
    map<uint64_t,vector<chain::work_relay::Request>> grouped;
    for(const auto& request:requests) grouped[request.peer].push_back(request);
    for(auto& [key,items]:grouped) {
        const auto peer=peers.at(key);
        post(peer->strand,[peer,context=*context,items=std::move(items)] {
            vector<array<uint8_t,32>> hashes;
            {lock_guard lock(workRelayMutex);for(const auto& item:items) if(workRelay.Current(context,item)) hashes.push_back(item.hash);}
            if(hashes.empty()) return;
            const bool sent=peer->workTicketInventory&&WorkRelayContext()==optional(context)&&
                QueueWorkRelayFrame(peer,64,chain::work_relay::Encode(context,hashes,chain::work_relay::kRequestLimit));
            if(sent) workRequestsSent+=hashes.size();
            else {lock_guard lock(workRelayMutex);for(const auto& item:items) workRelay.Failed(context,item);workRelayRetries+=hashes.size();}
        });
    }
}
void ReceiveWorkTicketRelay(const shared_ptr<Peer>& peer,uint8_t type,span<const uint8_t> bytes) {
    array<uint8_t,32> context{};vector<array<uint8_t,32>> hashes;
    if(!chain::work_relay::Decode(bytes,type==63?chain::work_relay::kInventoryLimit:chain::work_relay::kRequestLimit,context,hashes))
        {ClosePeer(peer);return;}
    if(WorkRelayContext()!=optional(context)) return;
    if(type==63) {
        {lock_guard lock(workRelayMutex);for(const auto& hash:hashes) workRelay.Observe(context,hash,PeerId(peer),GetSteadyTime());}
        workInventoryReceived+=hashes.size();RetryWorkTicketRequests();
    } else {
        vector<pair<array<uint8_t,32>,shared_ptr<const vector<uint8_t>>>> bodies;
        {lock_guard lock(workRelayMutex);for(const auto& hash:hashes) if(auto body=workRelay.Body(context,hash)) bodies.emplace_back(hash,std::move(body));}
        for(auto& [hash,body]:bodies) SendWorkTicketBody(peer,context,hash,std::move(body));
    }
}

// A seed is written before publishing its commitment. Restarting an epoch
// cannot cause this node to sign a different commitment for the same anchor.
void WriteWorkFile(const filesystem::path& path,span<const uint8_t> bytes,bool secret) {
    if (filesystem::is_symlink(path)) throw runtime_error("Work cache path is a symbolic link");
    auto temporary=path;temporary+=".tmp";
    if (filesystem::is_symlink(temporary)) throw runtime_error("Work temporary path is a symbolic link");
    ofstream output(temporary,ios::binary|ios::trunc);
    if (!output) throw runtime_error("Cannot create Work cache file");
    if (secret) filesystem::permissions(temporary,filesystem::perms::owner_read|filesystem::perms::owner_write,filesystem::perm_options::replace);
    output.write(reinterpret_cast<const char*>(bytes.data()),streamsize(bytes.size()));output.close();
    if (!output) throw runtime_error("Cannot write Work cache file");
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
        throw runtime_error("Cannot replace Work cache file");
#else
    filesystem::rename(temporary,path);
#endif
}
vector<uint8_t> ReadWorkFile(const filesystem::path& path,size_t maximum) {
    if (!filesystem::exists(path)) return {};
    if (filesystem::is_symlink(path)||!filesystem::is_regular_file(path)||filesystem::file_size(path)>maximum)
        throw runtime_error("Invalid Work cache file");
    ifstream input(path,ios::binary);if (!input) throw runtime_error("Cannot read Work cache file");
    return vector<uint8_t>((istreambuf_iterator<char>(input)),istreambuf_iterator<char>());
}
filesystem::path WorkProofPath(uint64_t round,const WorkElection::Digest& anchor) {
    return workCacheDirectory/(to_string(round)+"-"+U32ToHex(anchor)+".work");
}
bool ReadLocalWork(uint64_t round,const WorkElection::Digest& anchor,WorkElection::Work& work) {
    lock_guard lock(workDiskMutex);const auto key=make_pair(round,anchor);
    if (auto item=workLocalCache.find(key);item!=workLocalCache.end()) {work=item->second;return true;}
    auto bytes=ReadWorkFile(WorkProofPath(round,anchor),4096);if (bytes.empty()) return false;
    if (!WorkElection::DecodeWork(bytes,work)||work.round!=round||work.anchor!=anchor) throw runtime_error("Invalid cached Work record");
    const auto started=GetSteadyTime();
    const bool valid=WorkElection::VerifyWork(genesisRoot,vdfPublicKey,work,VdfConsensus::config.workIterations);
    workProofVerifyNs+=GetSteadyTime()-started;workProofChecks++;
    if (!valid) throw runtime_error("Cached Work proof failed verification");
    if (workLocalCache.size()>=256) workLocalCache.erase(workLocalCache.begin());
    workLocalCache.emplace(key,work);workDiskHits++;return true;
}
void SaveLocalWork(const WorkElection::Work& work) {
    lock_guard lock(workDiskMutex);const auto path=WorkProofPath(work.round,work.anchor);
    const bool existing=filesystem::exists(path);
    WriteWorkFile(path,WorkElection::EncodeWork(work),false);if (!existing) workStoredProofs++;
    if (workLocalCache.size()>=256) workLocalCache.erase(workLocalCache.begin());
    workLocalCache[{work.round,work.anchor}]=work;
}
filesystem::path WorkOutputPath(uint64_t round,const WorkElection::Digest& anchor) {
    return workOutputDirectory/(to_string(round)+"-"+U32ToHex(anchor)+".output");
}
filesystem::path WorkGroupPath(uint64_t group,const WorkElection::Digest& lastAnchor) {
    return workGroupDirectory/(to_string(group)+"-"+U32ToHex(lastAnchor)+".group");
}
bool ReadLocalWorkGroup(uint64_t index,const vector<WorkElection::Digest>& anchors,WorkElection::Group& group) {
    if (anchors.size()!=VdfConsensus::config.workGroupSize) throw runtime_error("Invalid Work group length");
    lock_guard lock(workDiskMutex);const auto key=make_pair(index,anchors.back());
    const auto bytes=ReadWorkFile(WorkGroupPath(index,anchors.back()),WorkElection::EncodedGroupSize(anchors.size()));
    if (bytes.empty()) {workLocalGroups.erase(key);return false;}
    const auto encodedHash=WorkMessageHash(0,bytes);
    if (auto item=workLocalGroups.find(key);item!=workLocalGroups.end()) {
        if (item->second.encodedHash==encodedHash) {group=item->second.group;return group.anchors==anchors;}
        workLocalGroups.erase(item);
    }
    if (!WorkElection::DecodeGroup(bytes,group)||group.index!=index||group.outputs.size()!=anchors.size())
        throw runtime_error("Invalid cached Work group");
    if (group.anchors!=anchors) return false;
    const auto started=GetSteadyTime();
    const bool valid=WorkElection::VerifyGroup(group,genesisRoot,vdfPublicKey,VdfConsensus::config.workIterations);
    workProofVerifyNs+=GetSteadyTime()-started;workProofChecks++;
    if (!valid) throw runtime_error("Cached Work group failed verification");
    if (workLocalGroups.size()>=64) workLocalGroups.erase(workLocalGroups.begin());
    workLocalGroups.emplace(key,VerifiedLocalWorkGroup{group,encodedHash});workDiskHits+=anchors.size();return true;
}
void SaveLocalWorkOutput(const WorkElection::OutputRecord& record) {
    lock_guard lock(workDiskMutex);const auto path=WorkOutputPath(record.input.round,record.input.anchor);
    const bool existing=filesystem::exists(path);
    WriteWorkFile(path,WorkElection::EncodeOutputRecord(record),false);
    if (!existing) workStoredOutputs++;
}
void SaveLocalWorkGroup(const WorkElection::Group& group) {
    if (group.anchors.size()!=VdfConsensus::config.workGroupSize||group.outputs.size()!=group.anchors.size())
        throw runtime_error("Invalid Work group length");
    lock_guard lock(workDiskMutex);const auto path=WorkGroupPath(group.index,group.anchors.back());
    const bool existing=filesystem::exists(path);
    const auto bytes=WorkElection::EncodeGroup(group);
    WriteWorkFile(path,bytes,false);if (!existing) workStoredProofs++;
    if (workLocalGroups.size()>=64) workLocalGroups.erase(workLocalGroups.begin());
    workLocalGroups[{group.index,group.anchors.back()}]={group,WorkMessageHash(0,bytes)};
}
WorkElection::Digest LoadWorkSecret(const WorkElection::BeaconContext& context) {
    lock_guard lock(workDiskMutex);
    const auto path=workSecretDirectory/(to_string(context.targetEpoch)+"-"+U32ToHex(context.anchor)+".seed");
    auto bytes=ReadWorkFile(path,32);WorkElection::Digest secret{};
    if (bytes.empty()) {
        if (filesystem::exists(path)) throw runtime_error("Empty Work election secret");
        randombytes_buf(secret.data(),secret.size());WriteWorkFile(path,secret,true);
    }
    else {
        if (bytes.size()!=secret.size()) throw runtime_error("Invalid Work election secret");
        copy(bytes.begin(),bytes.end(),secret.begin());sodium_memzero(bytes.data(),bytes.size());
    }
    return secret;
}

// The caller holds dbCommitMutex so these anchors belong to one branch.
map<uint64_t,WorkElection::Digest> ReadWorkAnchorsLocked(const WorkElection::Context& context,const WorkElection::PublicKey& key) {
    const auto samples=WorkElection::SampleGroups(context,key);
    map<uint64_t,WorkElection::Digest> result;
    for (const auto& group:samples) for (uint64_t n=0;n<group.count;++n) {
        const auto round=group.start+n;
        if (!result.count(round)) result.emplace(round,DBWorkAnchor(round));
    }
    return result;
}
map<uint64_t,WorkElection::Digest> ReadWorkAnchors(const WorkElection::Context& context,const WorkElection::PublicKey& key) {
    shared_lock lock(dbCommitMutex);
    return ReadWorkAnchorsLocked(context,key);
}
// workQueueMutex protects both the collection and ingress reservations.
void FinishWorkMessageLocked(const array<uint8_t,32>& hash,size_t bytes,bool ticket,bool valid,bool parsing=false) {
    workActiveMessages.erase(hash);workPendingBytes-=bytes;
    if (ticket) {--workPendingTickets;workPendingTicketBytes-=bytes;if(parsing)--workParsingTickets;}
    else {--workPendingBeacons;workPendingBeaconBytes-=bytes;}
    if (valid&&workVerifiedMessages.insert(hash).second) {
        workVerifiedOrder.push_back(hash);
        if (workVerifiedOrder.size()>4096) {workVerifiedMessages.erase(workVerifiedOrder.front());workVerifiedOrder.pop_front();}
    }
}
void FinishWorkMessage(const array<uint8_t,32>& hash,size_t bytes,bool ticket,bool valid,bool parsing=false) {
    lock_guard lock(workQueueMutex);FinishWorkMessageLocked(hash,bytes,ticket,valid,parsing);
    WakeWorkControl();
}
void ReleaseCollectedWorkLocked(vector<chain::work_queue::PendingTicket> records) {
    for (const auto& item:records) FinishWorkMessageLocked(item.hash,item.bytes.size(),true,false);
}
// Called while holding dbCommitMutex, before workQueueMutex. This prevents an
// older branch snapshot from resetting a collection after a newer head commits.
void UpdateWorkCollectionLocked(const WorkRules::State& state,uint64_t slot) {
    lock_guard lock(workQueueMutex);
    if (!state.seedReady||state.frozen||WorkPhase(state,slot)>=VdfConsensus::config.proofEndSlot||
            WorkRules::CanFinalize(state,max(slot,state.startSlot),VdfConsensus::config)) {
        ReleaseCollectedWorkLocked(workTicketQueue.Drain());{lock_guard relayLock(workRelayMutex);workRelay.Reset({});}workCollectionStartSlot=0;workCollectionStage=0;workCollectionPhase=0;return;
    }
    const auto context=WorkRules::TicketContextFor(state,VdfConsensus::config);
    const auto phase=WorkPhase(state,slot);
    const auto collection=VdfConsensus::config.workElectionVersion>=2?
        WorkRules::CollectionStage(state,slot,VdfConsensus::config):uint8_t(phase<VdfConsensus::config.ticketEndSlot?1:0);
    const auto verification=VdfConsensus::config.workElectionVersion>=2?
        WorkRules::VerificationStage(state,slot,VdfConsensus::config):uint8_t(phase>=VdfConsensus::config.ticketEndSlot?1:0);
    if (!workTicketQueue.Matches(context)||state.startSlot!=workCollectionStartSlot||
            (phase<workCollectionPhase&&collection&&workTicketQueue.Closed())) {
        ReleaseCollectedWorkLocked(workTicketQueue.Reset(context));
        {lock_guard relayLock(workRelayMutex);workRelay.Reset({});workRelay.Reset(chain::work_relay::ContextHash(context));}
        workVerifiedMessages.clear();workVerifiedOrder.clear();
        workCollectionStage=0;
    }
    workCollectionStartSlot=state.startSlot;workCollectionPhase=phase;
    if (collection) {
        if (collection!=workCollectionStage) workTicketQueue.Reopen();
        workCollectionStage=collection;
    }
    // Version 2 closes at the exact phase boundary. A delayed signature task
    // cannot add a ticket to a stage that has already finished collecting.
    if (verification&&(VdfConsensus::config.workElectionVersion>=2||!workParsingTickets)) workTicketQueue.Close();
}
void CompletePendingWorkTicket(shared_ptr<chain::work_queue::PendingTicket> pending,
        map<uint64_t,WorkElection::Digest> anchors,uint64_t started,bool verified) {
    bool valid=false;
    struct Release { const chain::work_queue::PendingTicket& pending;bool& valid;
        ~Release(){FinishWorkMessage(pending.hash,pending.bytes.size(),true,valid);
            workTicketVerifying=false;--workAsyncTasks;} } release{*pending,valid};
    workProofVerifyNs+=GetSteadyTime()-started;workProofChecks+=WorkElection::TicketProofCount(pending->record);
    try {
        if (!verified) {if(nodeRunning)workInvalidMessages++;return;}
        auto& record=pending->record;
        // Proof checking can span slots or a reorganization. Recheck the
        // current branch, time and selection before publishing this result.
        {
            shared_lock lock(dbCommitMutex);
            const auto slot=VdfConsensus::CurrentSlot();auto current=ReadWorkStateLocked(slot);
            if (!nodeRunning||!WorkTicketCurrent(record,current,slot)) return;
            if (VdfConsensus::config.workElectionVersion>=2) {
                if (!WorkRules::AnnouncementAllowsTicket(current,record,2,VdfConsensus::config)) return;
            } else if (!WorkTicketVerificationAllowed(record,current,slot,pending->source)) return;
            if (anchors!=ReadWorkAnchorsLocked(record.context,record.publicKey)) return;
            if (!WorkTicketCompetitive(record,current)) {workSkippedTickets++;return;}
            valid=true;workVerifiedTickets++;
            StoreWorkTicket(make_shared<const WorkElection::Ticket>(std::move(record)),current);
        }
        WakeMainLoop();
    } catch (const exception& error) {workInvalidMessages++;spdlog::warn("Work ticket verification: {}",error.what());}
}
void VerifyPendingWorkTicket(chain::work_queue::PendingTicket pending) {
    auto item=make_shared<chain::work_queue::PendingTicket>(std::move(pending));
    bool submitted=false;
    try {
        auto& record=item->record;
        const auto slot=VdfConsensus::CurrentSlot();const auto state=ReadWorkState(slot);
        if (!nodeRunning||!WorkTicketVerificationAllowed(record,state,slot,item->source)) {
            FinishWorkMessage(item->hash,item->bytes.size(),true,false);return;
        }
        if (!WorkTicketCompetitive(record,state)) {
            workSkippedTickets++;FinishWorkMessage(item->hash,item->bytes.size(),true,false);return;
        }
        auto anchors=ReadWorkAnchors(record.context,record.publicKey);
        const auto started=GetSteadyTime();
        workTicketVerifying=true;++workAsyncTasks;workTicketVerifyAttempts++;submitted=true;
        auto ticket=shared_ptr<const WorkElection::Ticket>(item,&item->record);
        auto lookup=[anchors](uint64_t round,WorkElection::Digest& anchor) {
                auto found=anchors.find(round);if(found==anchors.end())return false;anchor=found->second;return true;
            };
        WorkElection::VerifyTicketAsync(ticket,record.context,std::move(lookup),[item,anchors=std::move(anchors),started](bool verified) mutable {
                PostWorkEvent([item,anchors=std::move(anchors),started,verified]() mutable {
                    CompletePendingWorkTicket(item,std::move(anchors),started,verified);
                },true);
            },&WorkRules::proofCache,&WorkRules::GetProofVerifier());
    } catch (const exception& error) {
        if (submitted) {workTicketVerifying=false;--workAsyncTasks;}
        FinishWorkMessage(item->hash,item->bytes.size(),true,false);
        workInvalidMessages++;spdlog::warn("Work ticket verification: {}",error.what());
    }
}
void ScheduleWorkTicketVerification() {
    if (!nodeRunning||workTicketVerifying) return;
    optional<chain::work_queue::PendingTicket> pending;
    try {
        shared_lock dbLock(dbCommitMutex);
        const auto slot=VdfConsensus::CurrentSlot();const auto state=ReadWorkStateLocked(slot);
        UpdateWorkCollectionLocked(state,slot);
        if (state.electionVersion>=3) return;
        if (!state.seedReady||state.frozen) return;
        const auto stage=VdfConsensus::config.workElectionVersion>=2?
            WorkRules::VerificationStage(state,slot,VdfConsensus::config):
            uint8_t(state.seedReady&&!state.frozen&&WorkPhase(state,slot)>=VdfConsensus::config.ticketEndSlot&&
                WorkPhase(state,slot)<VdfConsensus::config.proofEndSlot?1:0);
        if (!stage) return;
        const auto context=WorkRules::TicketContextFor(state,VdfConsensus::config);
        const auto verified=VerifiedWorkTickets(context,state);
        lock_guard lock(workQueueMutex);
        if (!workTicketQueue.Matches(context)||!workTicketQueue.Closed()) return;
        auto eligible=[&](const auto& item) {
            if (VdfConsensus::config.workElectionVersion==1) return true;
            const auto announced=WorkRules::FindAnnouncement(state,item.record.publicKey);
            return announced&&announced->stage<=stage&&announced->ticketHash==item.announcementHash;
        };
        if (verified.size()>=chain::work_queue::kSelectionSize&&
                none_of(workTicketQueue.Records().begin(),workTicketQueue.Records().end(),[&](const auto& item){
                    return eligible(item)&&chain::work_queue::IsCompetitive(item.record,verified,chain::work_queue::kSelectionSize);
                })) {
            if (VdfConsensus::config.workElectionVersion==1) {
                workSkippedTickets+=workTicketQueue.Size();
                ReleaseCollectedWorkLocked(workTicketQueue.ClearPending());
            }
        } else pending=workTicketQueue.TakeBestIf(eligible);
    } catch (const exception& error) {spdlog::warn("Work ticket collection: {}",error.what());}
    if (pending) VerifyPendingWorkTicket(std::move(*pending));
}
bool QueueWorkMessage(uint8_t type,vector<uint8_t> bytes,uint64_t source) {
    if (!VdfConsensus::config.workElection||!workEventAccepting) return true;
    const bool ticket=type==62;const auto hash=WorkMessageHash(type,bytes);const auto size=bytes.size();
    if (ticket&&size>chain::work_queue::kMaxTicketMessageBytes) {workQueueRejected++;return false;}
    const auto receivedSlot=VdfConsensus::CurrentSlot();
    optional<WorkElection::Context> receivedContext;
    uint8_t receivedStage=0;
    {
        // Socket readers use the collection snapshot maintained by the worker.
        // Database lookups and branch checks stay off the connection coroutine.
        lock_guard lock(workQueueMutex);
        if (ticket) {
            if (!workTicketQueue.Context()||workTicketQueue.Closed()||receivedSlot<workCollectionStartSlot) return true;
            const auto phase=receivedSlot-workCollectionStartSlot;
            if (phase>=VdfConsensus::config.revealEndSlot&&phase<VdfConsensus::config.ticketEndSlot) receivedStage=1;
            else if (VdfConsensus::config.workElectionVersion>=2&&phase>=VdfConsensus::config.firstProofEndSlot&&
                    phase<VdfConsensus::config.secondTicketEndSlot) receivedStage=2;
            if (!receivedStage) return true;
            receivedContext=workTicketQueue.Context();
        }
        if (workActiveMessages.count(hash)||workVerifiedMessages.count(hash)) {workDuplicateMessages++;return true;}
        if ((ticket?workPendingTickets>=workQueueTicketLimit:workPendingBeacons>=workQueueBeaconLimit)||
                size>(ticket?workQueueTicketByteLimit-workPendingTicketBytes:workQueueBeaconByteLimit-workPendingBeaconBytes))
            {workQueueRejected++;return false;}
        workActiveMessages.insert(hash);workPendingBytes+=size;
        if (ticket) {++workPendingTickets;++workParsingTickets;workPendingTicketBytes+=size;}
        else {++workPendingBeacons;workPendingBeaconBytes+=size;}
    }
    try {
        if (!PostWorkEvent([type,source,hash,size,ticket,receivedSlot,receivedStage,receivedContext,bytes=std::move(bytes)]() mutable {
            bool valid=false,transferred=false;
            struct Release { const array<uint8_t,32>& hash;size_t size;bool ticket;bool& valid;bool& transferred;
                ~Release(){if (!transferred) FinishWorkMessage(hash,size,ticket,valid,ticket);} } release{hash,size,ticket,valid,transferred};
            try {
                if (!nodeRunning) return;
                auto slot=VdfConsensus::CurrentSlot();auto state=ReadWorkState(slot);
                const auto beacon=WorkRules::BeaconContextFor(state);const auto phase=WorkPhase(state,slot);
                if (type==60) {
                    WorkElection::Commit record;
                    if (!WorkElection::DecodeCommit(bytes,record)||!WorkMember(state,record.publicKey)||
                            !WorkElection::VerifyCommit(record,beacon)) {workInvalidMessages++;return;}
                    if (phase<VdfConsensus::config.commitStartSlot||phase>=VdfConsensus::config.commitEndSlot) return;
                    valid=true;if (StoreWorkBeacon(record)) PublishWorkMessage(type,bytes,source);
                } else if (type==61) {
                    WorkElection::Reveal record;
                    if (!WorkElection::DecodeReveal(bytes,record)||!WorkMember(state,record.publicKey)) {workInvalidMessages++;return;}
                    auto commitment=find_if(state.commits.begin(),state.commits.end(),[&](const auto& item){return item.publicKey==record.publicKey;});
                    if (commitment==state.commits.end()) return;
                    if (!WorkElection::VerifyReveal(record,beacon,*commitment)) {workInvalidMessages++;return;}
                    if (phase<VdfConsensus::config.commitEndSlot||phase>=VdfConsensus::config.revealEndSlot) return;
                    valid=true;if (StoreWorkBeacon(record)) PublishWorkMessage(type,bytes,source);
                } else if (type==62) {
                    WorkElection::Ticket record;
                    WorkRules::Announcement announcement;
                    if (!chain::work_queue::DecodeMessage(bytes,VdfConsensus::config.workElectionVersion>=2,record,announcement.signature))
                        {workInvalidMessages++;return;}
                    if (!receivedContext||record.context!=*receivedContext||!WorkTicketCollecting(record,state,receivedSlot)) return;
                    if (!WorkElection::VerifyTicketSignature(record)) {workInvalidMessages++;return;}
                    const auto announcementHash=VdfConsensus::config.workElectionVersion>=2?WorkRules::HashTicket(record):WorkElection::Digest{};
                    announcement.publicKey=record.publicKey;announcement.ticketHash=announcementHash;
                    if (VdfConsensus::config.workElectionVersion>=2&&!WorkRules::VerifyAnnouncement(record.context,announcement))
                        {workInvalidMessages++;return;}
                    // Relay signed candidates during collection. Version 3
                    // records the submitted data before checking VDF equations;
                    // only verified candidates can become producers.
                    auto relay=bytes;const auto relayContext=record.context;bool publish=false;
                    {
                        shared_lock dbLock(dbCommitMutex);
                        slot=VdfConsensus::CurrentSlot();const auto current=ReadWorkStateLocked(slot);
                        if (!WorkTicketCurrent(record,current,slot)) return;
                        if (VdfConsensus::config.workElectionVersion>=2&&
                                WorkRules::CollectionStage(current,slot,VdfConsensus::config)!=receivedStage) return;
                        UpdateWorkCollectionLocked(current,slot);
                        const auto context=record.context;
                        {
                            lock_guard lock(workQueueMutex);
                            chain::work_queue::PendingTicket pending(std::move(record),std::move(bytes),hash,source);
                            pending.announcementHash=announcementHash;pending.announcementSignature=announcement.signature;pending.stage=receivedStage;
                            if (workTicketStopping||!workTicketQueue.Push(std::move(pending))) return;
                            --workParsingTickets;transferred=true;workCollectedTickets++;
                        }
                        if (VdfConsensus::config.workElectionVersion>=2) StoreWorkAnnouncement(context,announcement,current);
                        publish=VdfConsensus::config.workElectionVersion>=2||WorkPhase(current,slot)<VdfConsensus::config.ticketEndSlot;
                    }
                    if (publish) PublishWorkTicket(relayContext,relay,source);
                    WakeWorkControl();
                    WakeMainLoop();
                }
                if (valid) WakeMainLoop();
            } catch (const exception& error) {workInvalidMessages++;spdlog::warn("Work election message: {}",error.what());}
        })) FinishWorkMessage(hash,size,ticket,false,ticket);
    } catch (...) {FinishWorkMessage(hash,size,ticket,false,ticket);throw;}
    return true;
}

void SendWorkRecords(const shared_ptr<Peer>& peer) {
    const auto now=GetSteadyTime();if (now-peer->workRecordsSentAt<500'000'000ULL) return;
    peer->workRecordsSentAt=now;
    const auto slot=VdfConsensus::CurrentSlot();
    const auto published=ReadPublishedWorkState(ReadChainHead(),slot);if(!published)return;
    const auto& state=*published;
    const auto records=ReadWorkSet(WorkRules::BeaconContextFor(state));const auto phase=WorkPhase(state,slot);
    if (phase<VdfConsensus::config.commitEndSlot)
        for (const auto& record:records.commits) if (none_of(state.commits.begin(),state.commits.end(),[&](const auto& item){return item.publicKey==record.publicKey;}))
            SendData(peer,GenerateMessage(60,WorkElection::EncodeCommit(record)));
    if (phase>=VdfConsensus::config.commitEndSlot&&phase<VdfConsensus::config.revealEndSlot)
        for (const auto& record:records.reveals) if (none_of(state.reveals.begin(),state.reveals.end(),[&](const auto& item){return item.publicKey==record.publicKey;}))
            SendData(peer,GenerateMessage(61,WorkElection::EncodeReveal(record)));
    if(peer->workTicketInventory) {
        if(const auto context=WorkRelayContext()) {
            vector<array<uint8_t,32>> hashes;
            {lock_guard lock(workRelayMutex);hashes=workRelay.Hashes(*context);}
            SendWorkInventory(peer,*context,std::move(hashes));
        }
        return;
    }
    vector<vector<uint8_t>> candidates;
    if (state.seedReady&&!state.frozen&&WorkRules::CollectionStage(state,max(slot,state.startSlot),VdfConsensus::config)) {
        lock_guard lock(workQueueMutex);
        if (workTicketQueue.Matches(WorkRules::TicketContextFor(state,VdfConsensus::config)))
            for (const auto& pending:workTicketQueue.Records())
                if (WorkBroadcastScore(pending.record,state,slot)) candidates.push_back(pending.bytes);
    }
    for (const auto& ticket:records.tickets) if (WorkBroadcastScore(*ticket,state,slot)) {
        const auto announcement=records.announcements.find(ticket->publicKey);
        if (VdfConsensus::config.workElectionVersion==1||
                (records.announcementContext&&*records.announcementContext==ticket->context&&announcement!=records.announcements.end()))
            candidates.push_back(EncodeWorkTicketMessage(*ticket,announcement==records.announcements.end()?nullptr:&announcement->second));
    }
    for (const auto& bytes:candidates) SendData(peer,GenerateMessage(62,bytes));
}

bool WorkSelectionReady(const WorkRules::State& state,uint64_t slot) {
    const auto context=WorkRules::TicketContextFor(state,VdfConsensus::config);
    const auto verified=VerifiedWorkTickets(context,state);
    lock_guard lock(workQueueMutex);
    if (!workTicketQueue.Matches(context)||!workTicketQueue.Closed()) return false;
    if (VdfConsensus::config.workElectionVersion==1) return workPendingTickets==0;
    // Signature tasks already missed this stage's close. Only a mathematical
    // verification still in progress can change the selected records now.
    if (workPendingTickets!=workParsingTickets+workTicketQueue.Size()) return false;
    const auto stage=WorkRules::VerificationStage(state,slot,VdfConsensus::config);
    return stage&&none_of(workTicketQueue.Records().begin(),workTicketQueue.Records().end(),[&](const auto& item) {
        const auto announced=WorkRules::FindAnnouncement(state,item.record.publicKey);
        return announced&&announced->stage<=stage&&announced->ticketHash==item.announcementHash&&
            chain::work_queue::IsCompetitive(item.record,verified,chain::work_queue::kSelectionSize);
    });
}
bool PrepareWorkBlock(uint64_t height,const array<uint8_t,32>& parent,VdfConsensus::Extension& extension) {
    if (!vdfIdentityReady||!produceBlocks||DBReadCurrentBlock()!=parent) return false;
    const auto slot=VdfConsensus::CurrentSlot();if (slot<VdfConsensus::StartSlot()) return false;
    if(WorkRules::FixedEnabledForHeight(height,VdfConsensus::config)&&slot<WorkRules::fixedSchedule.startSlot)return false;
    // In particular, the last block of a round may have arrived during this
    // same slot. Do not initialize the next round with lastSlot == startSlot.
    if (slot<=DBVdfParentSlot()) return false;
    auto state=WorkRules::ForSlot(DBWorkStateForNextBlock(height,slot),slot,VdfConsensus::config);
    auto schedule=WorkRules::Preview(state,slot,VdfConsensus::config);
    if (!schedule||schedule->producer!=vdfPublicKey) return false;
    UpdateWorkProductionPause(state,slot);
    WorkRules::Delta delta;delta.version=static_cast<uint8_t>(state.electionVersion);
    const auto records=ReadWorkSet(WorkRules::BeaconContextFor(state));
    const auto phase=WorkPhase(state,slot);
    if (phase>=VdfConsensus::config.commitStartSlot&&phase<VdfConsensus::config.commitEndSlot)
        for (const auto& record:records.commits) if (none_of(state.commits.begin(),state.commits.end(),[&](const auto& item){return item.publicKey==record.publicKey;})) delta.commits.push_back(record);
    if (phase>=VdfConsensus::config.commitEndSlot&&phase<VdfConsensus::config.revealEndSlot)
        for (const auto& record:records.reveals) if (none_of(state.reveals.begin(),state.reveals.end(),[&](const auto& item){return item.publicKey==record.publicKey;})) {
            const auto found=find_if(state.commits.begin(),state.commits.end(),[&](const auto& item){return item.publicKey==record.publicKey;});
            if (found!=state.commits.end()&&WorkElection::VerifyReveal(record,WorkRules::BeaconContextFor(state),*found)) delta.reveals.push_back(record);
        }
    if (VdfConsensus::config.workElectionVersion>=2&&state.seedReady&&
            WorkRules::CollectionStage(state,slot,VdfConsensus::config)) {
        map<WorkElection::PublicKey,WorkRules::Announcement> announcements;
        {
            lock_guard lock(workQueueMutex);
            if (workTicketQueue.Matches(WorkRules::TicketContextFor(state,VdfConsensus::config)))
                for (const auto& pending:workTicketQueue.Records())
                    if (WorkTicketCollecting(pending.record,state,slot)&&!WorkRules::FindAnnouncement(state,pending.record.publicKey))
                        announcements.emplace(pending.record.publicKey,WorkRules::Announcement{
                            pending.record.publicKey,pending.announcementHash,pending.announcementSignature});
        }
        // A reorganization can remove an announcement while the verified
        // ticket remains local. Publish its hash again during collection.
        for (const auto& ticket:records.tickets)
            if (WorkTicketCollecting(*ticket,state,slot)&&!WorkRules::FindAnnouncement(state,ticket->publicKey)) {
                const auto announcement=records.announcements.find(ticket->publicKey);
                if (records.announcementContext&&*records.announcementContext==ticket->context&&announcement!=records.announcements.end())
                    announcements.emplace(ticket->publicKey,announcement->second);
            }
        vector<WorkRules::Announcement> ordered;
        ordered.reserve(announcements.size());
        for (const auto& [key,announcement]:announcements) ordered.push_back(announcement);
        const auto context=WorkRules::TicketContextFor(state,VdfConsensus::config);
        sort(ordered.begin(),ordered.end(),[&](const auto& a,const auto& b) {
            const auto left=WorkElection::DeriveScore(context,a.publicKey),right=WorkElection::DeriveScore(context,b.publicKey);
            return left==right?a.publicKey<b.publicKey:left<right;
        });
        const auto budget=min(size_t(VdfConsensus::kMaxWorkDeltaBytes),size_t(256*1024));
        const auto remaining=min(WorkRules::kMaxAnnouncements-WorkRules::AnnouncementCount(state),(budget-9)/128);
        if (ordered.size()>remaining) ordered.resize(remaining);
        delta.announcements=std::move(ordered);
    }
    if (state.electionVersion>=3&&WorkRules::VerificationStage(state,slot,VdfConsensus::config)) {
        vector<shared_ptr<const WorkElection::Ticket>> submitted;
        {
            lock_guard lock(workQueueMutex);
            for(const auto& item:workTicketQueue.Records())
                if(WorkRules::AnnouncementAllowsTicket(state,item.record,
                        WorkRules::VerificationStage(state,slot,VdfConsensus::config),VdfConsensus::config)&&
                    none_of(state.pool.begin(),state.pool.end(),[&](const auto& old){return old->publicKey==item.record.publicKey;}))
                    submitted.push_back(make_shared<const WorkElection::Ticket>(item.record));
        }
        sort(submitted.begin(),submitted.end(),[](const auto& a,const auto& b){return WorkTicketLess(*a,*b);});
        size_t bytes=9;
        for(const auto& record:submitted) {
            if(delta.tickets.size()>=WorkRules::kPoolSize||state.pool.size()+delta.tickets.size()>=WorkRules::kMaxAnnouncements)break;
            const auto size=4+WorkElection::EncodedTicketSize(*record);if(size>256*1024-bytes)break;
            const auto anchors=ReadWorkAnchorsLocked(record->context,record->publicKey);
            const WorkElection::AnchorLookup lookup=[&](uint64_t round,WorkElection::Digest& anchor){
                const auto it=anchors.find(round);if(it==anchors.end())return false;anchor=it->second;return true;};
            if(!WorkElection::CheckTicketData(*record,WorkRules::TicketContextFor(state,VdfConsensus::config),lookup))continue;
            bytes+=size;delta.tickets.push_back(*record);
        }
    } else if (state.electionVersion<3&&WorkRules::VerificationStage(state,slot,VdfConsensus::config)&&WorkSelectionReady(state,slot)) {
        auto merged=state.pool;
        const auto selected=ReadWorkSet(WorkRules::BeaconContextFor(state));
        for (const auto& record:selected.tickets) if (record->context==WorkRules::TicketContextFor(state,VdfConsensus::config)) merged.push_back(record);
        merged=MergeWorkTickets(std::move(merged));
        size_t bytes=delta.version==2?9:5;
        const size_t budget=min(size_t(VdfConsensus::kMaxWorkDeltaBytes),size_t(256*1024));
        for (const auto& record:merged) if (record->context==WorkRules::TicketContextFor(state,VdfConsensus::config)&&
                none_of(state.pool.begin(),state.pool.end(),[&](const auto& item){return item->publicKey==record->publicKey;})) {
            const auto size=4+WorkElection::EncodedTicketSize(*record);
            if (size>budget-bytes) break;
            if (delta.version==2&&!WorkRules::AnnouncementAllowsTicket(state,*record,
                    WorkRules::VerificationStage(state,slot,VdfConsensus::config),VdfConsensus::config)) continue;
            bytes+=size;delta.tickets.push_back(*record);
        }
    }
    auto finalized=state;
    for (const auto& ticket:delta.tickets) finalized.pool.push_back(make_shared<const WorkElection::Ticket>(ticket));
    if(state.electionVersion<3)finalized.pool=MergeWorkTickets(std::move(finalized.pool));
    else sort(finalized.pool.begin(),finalized.pool.end(),[](const auto& a,const auto& b){return WorkTicketLess(*a,*b);});
    if (WorkRules::CanFinalize(finalized,slot,VdfConsensus::config))
        delta.finalization=WorkRules::ExpectedFinalization(finalized,slot,VdfConsensus::config);
    extension.slot=slot;extension.producer=vdfPublicKey;extension.turn=schedule->turn;
    extension.work=WorkRules::EncodeDelta(delta);return true;
}

chain::work_compute::GroupDecision LoadWorkComputeDecision(uint64_t group) {
    lock_guard lock(workDiskMutex);
    const auto path=workDecisionDirectory/(to_string(group)+".choice");
    const auto bytes=ReadWorkFile(path,16);
    if (!bytes.empty()) return chain::work_compute::DecodeDecision(bytes,group);
    if (filesystem::exists(path)) throw runtime_error("Empty saved Work compute decision");
    const auto decision=chain::work_compute::ChooseGroup(group,workComputePercent,randombytes_uniform(100));
    WriteWorkFile(path,chain::work_compute::EncodeDecision(decision),false);
    return decision;
}
void RunWorkGroupComputation() {
    const auto groupSize=VdfConsensus::config.workGroupSize;
    uint64_t next=0,checked=0,lastComputedEnd=0;
    WorkElection::Output previous{};WorkElection::Digest priorAnchor{};
    vector<WorkElection::OutputRecord> records;records.reserve(groupSize);
    while (nodeRunning) {
        WorkElection::Digest anchor{};vector<WorkElection::Digest> groupAnchors;
        bool available=false,completeGroup=false;
        {
            shared_lock lock(dbCommitMutex);
            const auto completed=DBCompletedWorkRounds();
            if (checked&&(checked>completed||DBWorkAnchor(checked-1)!=priorAnchor)) {
                next=checked=lastComputedEnd=0;previous={};priorAnchor={};records.clear();
                workLocalCompleted=0;workSkippedGroups=0;
            }
            // next may point beyond the current history after skipping a group.
            // Track the actual history separately so that this is not a reorg.
            checked=min(next,completed);
            if (checked) priorAnchor=DBWorkAnchor(checked-1);
            workScanRound=checked;
            if (next<completed) {
                anchor=DBWorkAnchor(next);available=true;
                completeGroup=next%groupSize==0&&completed-next>=groupSize;
                if (completeGroup) {
                    groupAnchors.resize(groupSize);
                    for (size_t i=0;i<groupAnchors.size();++i) groupAnchors[i]=DBWorkAnchor(next+i);
                }
            }
        }
        if (!available) {this_thread::sleep_for(milliseconds(50));continue;}
        // A complete group proves every stored output. An unfinished group
        // has no proof yet, so restart recomputes fewer than groupSize rounds.
        if (completeGroup) {
            WorkElection::Group group;
            if (ReadLocalWorkGroup(next/groupSize,groupAnchors,group)&&
                    ((next&&lastComputedEnd!=next)||group.previousOutput==previous)) {
                previous=group.outputs.back();priorAnchor=group.anchors.back();next+=groupSize;checked=lastComputedEnd=next;
                workLocalCompleted=next;continue;
            }
        }
        if (next%groupSize==0) {
            if (!LoadWorkComputeDecision(next/groupSize).Compute()) {
                next+=groupSize;++workSkippedGroups;continue;
            }
            if (!lastComputedEnd) previous=chain::work_compute::InitialPrevious(
                {genesisRoot,vdfPublicKey,VdfConsensus::config.workIterations,groupSize},next,anchor);
        }
        const auto started=GetSteadyTime();
        auto record=WorkElection::CreateOutput(genesisRoot,vdfPublicKey,next,anchor,previous,VdfConsensus::config.workIterations);
        workComputeNs+=GetSteadyTime()-started;workComputedRounds++;
        SaveLocalWorkOutput(record);records.push_back(record);
        previous=record.output;priorAnchor=anchor;++next;checked=next;
        if (records.size()==groupSize) {
            const auto proofStarted=GetSteadyTime();
            auto group=WorkElection::CreateGroup(genesisRoot,vdfPublicKey,(next-1)/groupSize,records,VdfConsensus::config.workIterations);
            workComputeNs+=GetSteadyTime()-proofStarted;workComputedGroups++;
            SaveLocalWorkGroup(group);records.clear();lastComputedEnd=next;workLocalCompleted=next;
            ++workAvailableVersion;WakeWorkControl();
        }
    }
}
void RunWorkComputation() {
    try {
        chain::work_compute::ScopedCheckpoint checkpoint([] {chain::work_compute::GetControl().Wait(nodeRunning);});
        if (VdfConsensus::config.workProofVersion==WorkElection::kGroupVersion) {RunWorkGroupComputation();return;}
        uint64_t next=0;array<uint8_t,chain::vdf::kOutputBytes> previous{};WorkElection::Digest priorAnchor{};
        while (nodeRunning) {
            WorkElection::Digest anchor{};bool available=false;
            {
                shared_lock lock(dbCommitMutex);const auto completed=DBCompletedWorkRounds();
                if (next&&((next>completed)||DBWorkAnchor(next-1)!=priorAnchor)) {next=0;previous={};priorAnchor={};}
                if (next<completed) {anchor=DBWorkAnchor(next);available=true;}
            }
            if (!available) {this_thread::sleep_for(milliseconds(50));continue;}
            WorkElection::Work work;
            if (!ReadLocalWork(next,anchor,work)||work.previousOutput!=previous) {
                const auto start=GetSteadyTime();
                work=WorkElection::CreateWork(genesisRoot,vdfPublicKey,next,anchor,previous,VdfConsensus::config.workIterations);
                workComputeNs+=GetSteadyTime()-start;workComputedRounds++;
                SaveLocalWork(work);
                ++workAvailableVersion;WakeWorkControl();
            }
            previous=WorkElection::WorkOutput(work);priorAnchor=anchor;++next;workLocalCompleted=next;
        }
    } catch (const chain::work_compute::Cancelled&) {
        // Normal node shutdown cancels a long Eval/Prove at its next checkpoint.
    } catch (const exception& error) {
        spdlog::error("Work calculation stopped: {}",error.what());nodeFailed=true;nodeRunning=false;if (nodeIO) nodeIO->stop();
    }
}
struct OwnWorkTicket {
    optional<WorkElection::Context> context;
    shared_ptr<const WorkElection::Ticket> ticket;
    optional<WorkRules::Announcement> announcement;
    bool preparing=false;
    optional<uint64_t> checkedWorkVersion;
};
void PrepareOwnWorkTicket(const shared_ptr<OwnWorkTicket>& own,const WorkElection::Context& context) {
    // Snapshot branch anchors on the event thread. A compute worker must never
    // wait for a database lock while block execution waits for that same pool.
    const auto anchors=ReadWorkAnchors(context,vdfPublicKey);
    own->checkedWorkVersion=workAvailableVersion.load();
    // Missing files need no mathematical check or compute-pool task. Never
    // generate missing historical Work in response to an election sample.
    size_t missing=0;
    {
        lock_guard lock(workDiskMutex);
        for (const auto& sample:WorkElection::SampleGroups(context,vdfPublicKey)) {
            if (context.proofVersion==WorkElection::kGroupVersion) {
                if (!filesystem::exists(WorkGroupPath(sample.start/context.groupSize,anchors.at(sample.start+sample.count-1)))) ++missing;
            } else for (uint64_t round=sample.start;round<sample.start+sample.count;++round)
                if (!filesystem::exists(WorkProofPath(round,anchors.at(round)))) ++missing;
        }
    }
    workOwnMissingGroups=missing;
    if (missing) return;
    own->preparing=true;++workAsyncTasks;
    auto complete=[own,context](shared_ptr<const WorkElection::Ticket> ticket,optional<WorkRules::Announcement> announcement) {
        PostWorkEvent([own,context,ticket=std::move(ticket),announcement=std::move(announcement)]() mutable {
            --workAsyncTasks;own->preparing=false;
            if (nodeRunning&&own->context&&*own->context==context) {
                own->ticket=std::move(ticket);own->announcement=std::move(announcement);
                workOwnTicketReady=bool(own->ticket);
            }
        },true);
    };
    try {
        WorkElection::GetProofPool().Post(chain::compute::Priority::Election,[context,anchors,complete] {
            shared_ptr<const WorkElection::Ticket> result;optional<WorkRules::Announcement> announcement;
            try {
                chain::work_compute::ProofActivity activity;
                if (!nodeRunning) {complete({},{});return;}
                map<uint64_t,WorkElection::Work> works;map<uint64_t,WorkElection::Group> groups;
                bool available=true;
                if (context.proofVersion==WorkElection::kGroupVersion) {
                    for (const auto& sample:WorkElection::SampleGroups(context,vdfPublicKey)) {
                        vector<WorkElection::Digest> groupAnchors(context.groupSize);
                        for (size_t i=0;i<groupAnchors.size();++i) groupAnchors[i]=anchors.at(sample.start+i);
                        WorkElection::Group group;
                        if (!ReadLocalWorkGroup(sample.start/context.groupSize,groupAnchors,group)) {available=false;break;}
                        groups.emplace(group.index,std::move(group));
                    }
                } else for (const auto& [round,anchor]:anchors) {
                    WorkElection::Work work;if (!ReadLocalWork(round,anchor,work)) {available=false;break;}
                    works.emplace(round,work);
                }
                if (available) {
                    auto ticket=WorkElection::CreateTicket(context,vdfSecretKey,[&](uint64_t round,WorkElection::Work& work) {
                        auto it=works.find(round);if(it==works.end())return false;work=it->second;return true;
                    },[&](uint64_t index,WorkElection::Group& group) {
                        auto it=groups.find(index);if(it==groups.end())return false;group=it->second;return true;
                    });
                    result=make_shared<const WorkElection::Ticket>(std::move(ticket));
                    if (VdfConsensus::config.workElectionVersion>=2) announcement=WorkRules::MakeAnnouncement(*result,vdfSecretKey);
                }
            } catch (const exception& error) {if(nodeRunning)spdlog::warn("Work local ticket: {}",error.what());}
            complete(std::move(result),std::move(announcement));
        });
    } catch (...) {complete({},{});}
}
void WaitWorkEvents(milliseconds maximum,optional<uint64_t> observed={}) {
    const auto version=observed.value_or(workWakeVersion.load());
    unique_lock lock(workEventMutex);
    workEventReady.wait_for(lock,maximum,[&]{return !workEvents.empty()||workWakeVersion!=version;});
}
void DrainWorkShutdown() {
    {lock_guard lock(workEventMutex);workEventAccepting=false;}
    // Computation callbacks own their input. Keep the event loop alive until
    // each callback releases its ingress reservation and pending counter.
    for (;;) {
        DrainWorkEvents();
        {lock_guard lock(workEventMutex);if(!workAsyncTasks&&workEvents.empty())break;}
        WaitWorkEvents(milliseconds(50));
    }
    lock_guard lock(workQueueMutex);ReleaseCollectedWorkLocked(workTicketQueue.Drain());
}
void RunWorkControl() {
    try {
        uint64_t lastRequest=0,lastBroadcast=0,lastTicketAttempt=0,lastTicketBroadcast=0,lastRelayRetry=0;
        const auto own=make_shared<OwnWorkTicket>();
        auto& attemptedTicket=own->context;auto& ownTicket=own->ticket;auto& ownAnnouncement=own->announcement;
        optional<WorkElection::BeaconContext> secretContext;
        WorkElection::Digest secret{};
        optional<WorkElection::Commit> ownCommit;
        optional<WorkElection::Reveal> ownReveal;
        struct ClearSecret {WorkElection::Digest& value;optional<WorkElection::Reveal>& reveal;
            ~ClearSecret(){sodium_memzero(value.data(),value.size());if(reveal)sodium_memzero(reveal->value.data(),reveal->value.size());}} clearSecret{secret,ownReveal};
        while (nodeRunning) {
            const auto wakeVersion=workWakeVersion.load();
            DrainWorkEvents();
            const auto slot=VdfConsensus::CurrentSlot();const auto state=ReadWorkState(slot);
            UpdateWorkProductionPause(state,slot);
            ScheduleWorkTicketVerification();
            if(state.electionVersion>=3&&!WorkElection::GetProofPool().ElectionPaused()) {
                // Previous round's result is needed first. The newly closed set
                // already has all its bytes on chain and can be checked early.
                if(state.pendingElection)
                    WorkRules::deferredElections.Verify(state.pendingElection,WorkRules::proofCache,WorkRules::GetProofVerifier());
                if(state.submittedElection&&(!state.pendingElection||WorkRules::deferredElections.Ready(*state.pendingElection)))
                    WorkRules::deferredElections.Verify(state.submittedElection,WorkRules::proofCache,WorkRules::GetProofVerifier());
            }
            const auto phase=WorkPhase(state,slot);const auto beacon=WorkRules::BeaconContextFor(state);
            const auto now=GetSteadyTime();
            if (secretContext&&(*secretContext!=beacon||phase>=VdfConsensus::config.revealEndSlot)) {
                sodium_memzero(secret.data(),secret.size());
                if (ownReveal) sodium_memzero(ownReveal->value.data(),ownReveal->value.size());
                secretContext.reset();ownCommit.reset();ownReveal.reset();
            }
            if (vdfIdentityReady&&WorkMember(state,vdfPublicKey)&&phase>=VdfConsensus::config.commitStartSlot&&phase<VdfConsensus::config.revealEndSlot) {
                if (!secretContext||*secretContext!=beacon) {
                    sodium_memzero(secret.data(),secret.size());secret=LoadWorkSecret(beacon);secretContext=beacon;
                    ownCommit=WorkElection::CreateCommit(beacon,vdfSecretKey,secret);
                    ownReveal=WorkElection::CreateReveal(beacon,vdfSecretKey,secret);
                }
                if (phase<VdfConsensus::config.commitEndSlot) {
                    const auto& record=*ownCommit;
                    if (none_of(state.commits.begin(),state.commits.end(),[](const auto& item){return item.publicKey==vdfPublicKey;})&&
                            (StoreWorkBeacon(record)||now-lastBroadcast>=1'000'000'000ULL)) PublishWorkMessage(60,WorkElection::EncodeCommit(record));
                } else {
                    const auto found=find_if(state.commits.begin(),state.commits.end(),[](const auto& record){return record.publicKey==vdfPublicKey;});
                    const auto& record=*ownReveal;
                    if (found!=state.commits.end()&&none_of(state.reveals.begin(),state.reveals.end(),[](const auto& item){return item.publicKey==vdfPublicKey;})&&
                            WorkElection::VerifyReveal(record,beacon,*found)&&
                            (StoreWorkBeacon(record)||now-lastBroadcast>=1'000'000'000ULL)) PublishWorkMessage(61,WorkElection::EncodeReveal(record));
                }
            }
            if (vdfIdentityReady&&state.seedReady&&!state.frozen&&WorkRules::CollectionStage(state,max(slot,state.startSlot),VdfConsensus::config)) {
                const auto context=WorkRules::TicketContextFor(state,VdfConsensus::config);
                if (!attemptedTicket||*attemptedTicket!=context) {
                    attemptedTicket=context;ownTicket.reset();ownAnnouncement.reset();lastTicketAttempt=0;lastTicketBroadcast=0;
                    own->checkedWorkVersion.reset();workOwnMissingGroups=0;workOwnTicketReady=false;
                    workOwnTicketEpoch=context.targetEpoch;
                }
                WorkElection::Ticket ranked;ranked.context=context;ranked.publicKey=vdfPublicKey;
                const bool hasHistory=context.proofVersion==WorkElection::kGroupVersion?context.matureRounds>=context.groupSize:context.matureRounds!=0;
                if (hasHistory&&!ownTicket&&!own->preparing&&(!own->checkedWorkVersion||*own->checkedWorkVersion!=workAvailableVersion.load())&&
                        now-lastTicketAttempt>=500'000'000ULL&&
                        WorkTicketCollecting(ranked,state,slot)) {
                    lastTicketAttempt=now;PrepareOwnWorkTicket(own,context);
                }
                if (ownTicket&&WorkTicketCollecting(*ownTicket,state,slot))
                    QueueWorkMessage(62,EncodeWorkTicketMessage(*ownTicket,ownAnnouncement?&*ownAnnouncement:nullptr),0);
            }
            // Our signed ticket follows the same collection path as peer tickets.
            // Repeat hashes once a second; send full tickets only to legacy peers.
            if (ownTicket&&now-lastTicketBroadcast>=1'000'000'000ULL&&WorkBroadcastScore(*ownTicket,state,slot)&&
                        none_of(state.pool.begin(),state.pool.end(),[](const auto& item){return item->publicKey==vdfPublicKey;})) {
                const auto bytes=EncodeWorkTicketMessage(*ownTicket,ownAnnouncement?&*ownAnnouncement:nullptr);bool collected=false;
                {lock_guard lock(workQueueMutex);collected=workActiveMessages.count(WorkMessageHash(62,bytes));}
                if (collected) {
                    PublishWorkTicket(ownTicket->context,bytes);
                    lastTicketBroadcast=now;
                }
            }
            if (now-lastBroadcast>=1'000'000'000ULL) lastBroadcast=now;
            if (phase>=VdfConsensus::config.commitStartSlot&&phase<VdfConsensus::config.proofEndSlot&&now-lastRequest>=2'000'000'000ULL) {
                array<uint8_t,32> salt{};randombytes_buf(salt.data(),salt.size());
                auto peers=SelectBroadcastPeers(0,salt,1,true);
                for (const auto& peer:peers) SendData(peer,GenerateMessage(50,{}));
                lastRequest=now;
            }
            if(now-lastRelayRetry>=100'000'000ULL) {RetryWorkTicketRequests();lastRelayRetry=now;}
            // Slot deadlines and the existing 100 ms relay retry are the only
            // periodic wakeups. Messages and proof completions wake immediately.
            const auto slotMs=VdfConsensus::config.slotMs;
            const auto nextSlot=slotMs-(VdfConsensus::currentTimeMs()%slotMs);
            WaitWorkEvents(milliseconds(min(uint64_t(100),nextSlot)),wakeVersion);
        }
    } catch (const exception& error) {
        spdlog::error("Work election worker stopped: {}",error.what());nodeFailed=true;nodeRunning=false;if (nodeIO) nodeIO->stop();
    }
    DrainWorkShutdown();
}
void InitializeWorkRuntime(const string& dataPath) {
    chain::work_compute::GetControl().SetProducing(false);
    WorkElection::GetProofPool().SetElectionPaused(false);
    auto base=Utf8Path(dataPath)/"work-vdf"/U32ToHex(genesisRoot)/U32ToHex(vdfPublicKey)/to_string(VdfConsensus::config.workIterations);
#ifdef _WIN32
    // Work paths contain full chain, identity and historical hashes. Use an
    // extended path only for these files; RocksDB keeps its original data path.
    auto native=filesystem::absolute(base).lexically_normal().make_preferred().wstring();
    if (!native.starts_with(L"\\\\?\\"))
        native=native.starts_with(L"\\\\")?L"\\\\?\\UNC\\"+native.substr(2):L"\\\\?\\"+native;
    base=filesystem::path(native);
#endif
    workCacheDirectory=base/"proofs";workOutputDirectory=base/"outputs-v2";workGroupDirectory=base/"groups-v2";
    workDecisionDirectory=base/"compute-decisions"/to_string(VdfConsensus::config.workGroupSize);
    workSecretDirectory=base/"secrets";
    if (VdfConsensus::config.workProofVersion==WorkElection::kGroupVersion) {
        filesystem::create_directories(workOutputDirectory);filesystem::create_directories(workGroupDirectory);
        if (filesystem::is_symlink(workDecisionDirectory)) throw runtime_error("Work compute decisions directory is a symlink");
        filesystem::create_directories(workDecisionDirectory);
    } else filesystem::create_directories(workCacheDirectory);
    filesystem::create_directories(workSecretDirectory);
    filesystem::permissions(workSecretDirectory,filesystem::perms::owner_all,filesystem::perm_options::replace);
    workStoredProofs=0;workStoredOutputs=0;
    if (VdfConsensus::config.workProofVersion==WorkElection::kGroupVersion) {
        for (const auto& file:filesystem::directory_iterator(workGroupDirectory)) if (file.is_regular_file()&&file.path().extension()==".group") workStoredProofs++;
        for (const auto& file:filesystem::directory_iterator(workOutputDirectory)) if (file.is_regular_file()&&file.path().extension()==".output") workStoredOutputs++;
    } else {
        for (const auto& file:filesystem::directory_iterator(workCacheDirectory)) if (file.is_regular_file()&&file.path().extension()==".work") workStoredProofs++;
    }
    {lock_guard lock(workQueueMutex);workTicketStopping=false;}
    {lock_guard lock(workEventMutex);workEventAccepting=true;}
    if (produceBlocks) vdfComputeThread=thread(RunWorkComputation);
    workControlThread=thread(RunWorkControl);
}
void StopWorkRuntime() {
    chain::work_compute::GetControl().SetProducing(false);
    WorkElection::GetProofPool().SetElectionPaused(false);
    {lock_guard lock(workEventMutex);workEventAccepting=false;}
    {lock_guard lock(workQueueMutex);workTicketStopping=true;}
    WakeWorkControl();chain::work_compute::GetControl().Notify();
    if (workControlThread.joinable()) workControlThread.join();
    if (vdfComputeThread.joinable()) vdfComputeThread.join();
}
nlohmann::json GetWorkStats() {
    const auto slot=VdfConsensus::CurrentSlot();uint64_t previewSlot=slot;
    const auto state=ReadWorkState(slot,&previewSlot);
    nlohmann::json producers=nlohmann::json::array(),next=nlohmann::json::array(),candidates=nlohmann::json::array();
    for (const auto& key:state.committee) producers.push_back(U32ToHex(key));
    auto nextCommittee=state.nextCommittee;
    const auto verifiedNext=state.electionVersion>=3&&state.pendingElection?
        WorkRules::deferredElections.Ready(*state.pendingElection):optional<WorkRules::DeferredResult>{};
    if(verifiedNext)nextCommittee=verifiedNext->members.size()==5?verifiedNext->members:state.committee;
    for (const auto& key:nextCommittee) next.push_back(U32ToHex(key));
    for (const auto& record:state.pool) candidates.push_back({{"public_key",U32ToHex(record->publicKey)},{"score",U32ToHex(WorkElection::DeriveScore(record->context,record->publicKey))}});
    const auto scheduled=WorkRules::Preview(state,previewSlot,VdfConsensus::config);
    const auto matureRounds=state.epoch?state.epoch-1:0;
    const auto sampleCount=VdfConsensus::config.workProofVersion==WorkElection::kGroupVersion?
        min(matureRounds/VdfConsensus::config.workGroupSize,VdfConsensus::config.workGroups)*VdfConsensus::config.workGroupSize:
        min(matureRounds,VdfConsensus::config.workGroups*VdfConsensus::config.workGroupSize);
    size_t pendingTickets,pendingBeacons,pendingBytes,priorityPending,parsingTickets;bool collectionClosed;
    {lock_guard lock(workQueueMutex);pendingTickets=workPendingTickets;pendingBeacons=workPendingBeacons;pendingBytes=workPendingBytes;priorityPending=workTicketQueue.Size();parsingTickets=workParsingTickets;collectionClosed=workTicketQueue.Closed();}
    return {{"enabled",true},{"work_election",true},{"public_key",vdfIdentityReady?U32ToHex(vdfPublicKey):string{}},
        {"producer_rotation",true},{"consecutive_blocks",VdfConsensus::config.consecutiveBlocks},
        {"producer_timeout_slots",VdfConsensus::config.producerTimeoutSlots},{"epoch",state.epoch},{"next_epoch",state.epoch+1},
        {"slot",slot},{"phase",WorkPhase(state,slot)},{"scheduled_producer",scheduled?U32ToHex(scheduled->producer):string{}},
        {"eligible",slot==previewSlot&&scheduled&&scheduled->producer==vdfPublicKey},{"producers",producers},{"next_producers",next},{"candidates",candidates},
        {"work_iterations",VdfConsensus::config.workIterations},{"work_groups",VdfConsensus::config.workGroups},{"work_group_size",VdfConsensus::config.workGroupSize},
        {"work_election_version",state.electionVersion},
        {"work_election_target_epoch",state.epoch+(state.electionVersion>=3?2:1)},
        {"work_deferred_start_round",WorkRules::deferredStartEpoch},
        {"work_fixed_slots",WorkRules::fixedSchedule.startEpoch!=UINT64_MAX},
        {"work_fixed_start_round",WorkRules::fixedSchedule.startEpoch==UINT64_MAX?nlohmann::json(nullptr):nlohmann::json(WorkRules::fixedSchedule.startEpoch)},
        {"work_fixed_start_slot",WorkRules::fixedSchedule.startEpoch==UINT64_MAX?nlohmann::json(nullptr):nlohmann::json(WorkRules::fixedSchedule.startSlot)},
        {"work_round_slots",VdfConsensus::config.epochBlocks},
        {"slot_in_round",slot<state.startSlot?0:slot-state.startSlot},
        {"work_verification_paused_for_block",WorkElection::GetProofPool().ElectionPaused()},
        {"work_next_committee_verified",bool(verifiedNext)},
        {"work_next_committee_valid_tickets",verifiedNext?verifiedNext->members.size():0},
        {"work_next_committee_checked_tickets",verifiedNext?verifiedNext->checked:0},
        {"commit_start_slot",VdfConsensus::config.commitStartSlot},{"commit_end_slot",VdfConsensus::config.commitEndSlot},
        {"reveal_end_slot",VdfConsensus::config.revealEndSlot},{"ticket_end_slot",VdfConsensus::config.ticketEndSlot},
        {"first_proof_end_slot",VdfConsensus::config.firstProofEndSlot},{"second_ticket_end_slot",VdfConsensus::config.secondTicketEndSlot},
        {"proof_end_slot",VdfConsensus::config.proofEndSlot},{"first_ticket_percent",VdfConsensus::config.firstTicketPercent},
        {"second_ticket_percent",VdfConsensus::config.secondTicketPercent},
        {"work_collection_stage",WorkRules::CollectionStage(state,max(slot,state.startSlot),VdfConsensus::config)},
        {"work_verification_stage",WorkRules::VerificationStage(state,max(slot,state.startSlot),VdfConsensus::config)},
        {"work_announcements",WorkRules::AnnouncementCount(state)},
        {"work_proof_version",VdfConsensus::config.workProofVersion},{"work_mature_rounds",matureRounds},{"work_sample_count",sampleCount},
        {"work_computed",workComputedRounds.load()},{"work_completed",workLocalCompleted.load()},{"work_stored",workStoredProofs.load()},{"work_disk_hits",workDiskHits.load()},
        {"work_stored_outputs",workStoredOutputs.load()},{"work_groups_computed",workComputedGroups.load()},
        {"work_compute_percent",workComputePercent},{"work_groups_skipped",workSkippedGroups.load()},{"work_scan_round",workScanRound.load()},
        {"work_own_missing_groups",state.seedReady&&workOwnTicketEpoch==state.epoch+1?workOwnMissingGroups.load():0},
        {"work_own_ticket_ready",state.seedReady&&workOwnTicketEpoch==state.epoch+1&&workOwnTicketReady.load()},
        {"work_generation_ms",workComputeNs.load()/1e6},{"pending_proofs",pendingTickets},{"pending_beacons",pendingBeacons},{"pending_bytes",pendingBytes},
        {"work_verify_threads",WorkElection::GetProofPool().ThreadCount()},
        {"work_verify_separate",WorkElection::SeparateProofPool()},
        {"work_verify_active",WorkElection::GetProofPool().Active()},
        {"work_verify_pending_blocks",WorkElection::GetProofPool().Pending(chain::compute::Priority::Block)},
        {"work_verify_pending_election",WorkElection::GetProofPool().Pending(chain::compute::Priority::Election)},
        {"work_event_threads",1},
        {"work_pause_while_producing",workPauseWhileProducing},{"work_generation_paused",chain::work_compute::GetControl().Paused()},
        {"work_generation_paused_for_block",chain::work_compute::GetControl().Producing()},
        {"work_generation_paused_for_proof",chain::work_compute::GetControl().ActiveProofs()!=0},
        {"work_generation_pause_ms",chain::work_compute::GetControl().PausedNs()/1e6},
        {"work_priority_pending",priorityPending},{"work_ticket_skipped",workSkippedTickets.load()},
        {"work_collection_capacity",workQueueTicketLimit},{"work_collection_byte_limit",workQueueTicketByteLimit},
        {"work_selection_size",chain::work_queue::kSelectionSize},{"work_collection_closed",collectionClosed},
        {"work_ticket_parsing",parsingTickets},{"work_ticket_collected",workCollectedTickets.load()},
        {"work_ticket_verify_attempts",workTicketVerifyAttempts.load()},
        {"proof_checks",workProofChecks.load()},{"work_ticket_checks",workVerifiedTickets.load()},{"work_proof_verify_ms",workProofVerifyNs.load()/1e6},
        {"prepare_attempts",vdfPrepareAttempts.load()},{"declined_attempt_hits",vdfDeclinedAttemptHits.load()},
        {"work_state_cache_hits",workStateCacheHits.load()},{"work_state_replays",workStateReplays.load()},
        {"work_anchor_cache_hits",workAnchorCacheHits.load()},{"work_ticket_cache_size",WorkRules::proofCache.Size()},
        {"queue_rejected",workQueueRejected.load()},{"duplicate_messages",workDuplicateMessages.load()},
        {"invalid_proofs",workInvalidMessages.load()},{"random_seed_ready",state.seedReady},{"election_frozen",state.frozen},{"missing_reveals",state.missingMask}};
}
