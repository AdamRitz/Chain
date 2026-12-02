#pragma once

namespace VdfConsensus=chain::vdf_consensus;
namespace VdfElection=chain::vdf_election;
#include "BlockSendSchedule.h"

struct VdfCandidateSet {
    VdfElection::Context context;
    vector<VdfElection::Candidate> records;
};
mutex vdfRuntimeMutex;
deque<VdfCandidateSet> vdfCandidateSets;
deque<VdfElection::Candidate> vdfOwnProofs;
VdfElection::SecretKey vdfSecretKey{};
VdfElection::PublicKey vdfPublicKey{};
unique_ptr<thread_pool> vdfVerifyThreads;
thread vdfComputeThread;
atomic<size_t> vdfPendingProofs{0};
atomic<uint64_t> vdfComputed{0},vdfSkippedProofs{0},vdfGeneratedNs{0};
atomic<uint64_t> vdfOwnProofVersion{0},vdfPrepareAttempts{0},vdfDeclinedAttemptHits{0};
atomic<uint64_t> vdfSendLateNs{0},vdfSendDeadlines{0},vdfStaleProposals{0};
bool vdfIdentityReady=false;
bool vdfBootstrapProduce=true;
#include "WorkElection.h"
bool IsCurrentTxCommitteeMember() {
    if (!VdfConsensus::config.enabled||!vdfIdentityReady) return false;
    const auto head=ReadChainHead();const auto committee=ReadPublishedCommittee(head);
    if(find(committee.current.begin(),committee.current.end(),vdfPublicKey)!=committee.current.end())return true;
    if(committee.ready)return false;
    // While the next committee is being verified, only its possible members
    // suspend forwarding. Unrelated ordinary nodes continue relaying.
    const auto parent=head.producers?head.producers->work:nullptr;
    if(parent&&parent->pendingElection)
        for(const auto& ticket:parent->pendingElection->tickets)if(ticket->publicKey==vdfPublicKey)return true;
    return false;
}
struct VdfAttempt {
    array<uint8_t,32> parent{},identity{};
    uint64_t height=0,slot=0,proofVersion=0;
    VdfConsensus::Config config;
    bool bootstrapProduce=true;
    bool operator==(const VdfAttempt&) const = default;
};
mutex vdfAttemptMutex;
optional<VdfAttempt> vdfDeclinedAttempt;
VdfAttempt MakeVdfAttempt(uint64_t height,const array<uint8_t,32>& parent,uint64_t slot) {
    return {parent,vdfPublicKey,height,slot,vdfOwnProofVersion.load(),VdfConsensus::config,vdfBootstrapProduce};
}
bool WasVdfAttemptDeclined(const VdfAttempt& attempt) {
    lock_guard lock(vdfAttemptMutex);
    if (!vdfDeclinedAttempt||*vdfDeclinedAttempt!=attempt) return false;
    vdfDeclinedAttemptHits++; return true;
}
bool DeclineVdfAttempt(const VdfAttempt& attempt) {
    lock_guard lock(vdfAttemptMutex); vdfDeclinedAttempt=attempt; return false;
}

// These helpers only manipulate records which have passed proof verification.
vector<VdfElection::Candidate> MergeVdfCandidates(vector<VdfElection::Candidate> records) {
    sort(records.begin(),records.end(),[](const auto& left,const auto& right) {
        if (VdfConsensus::CandidateLess(left,right)) return true;
        if (VdfConsensus::CandidateLess(right,left)) return false;
        return VdfElection::EncodeCandidate(left)<VdfElection::EncodeCandidate(right);
    });
    vector<VdfElection::Candidate> result;
    for (const auto& record:records) {
        if (any_of(result.begin(),result.end(),[&](const auto& item){return item.publicKey==record.publicKey;})) continue;
        result.push_back(record);
        if (result.size()==5) break;
    }
    return result;
}
vector<VdfElection::Candidate> ReadVdfCandidates(const VdfElection::Context& context) {
    lock_guard lock(vdfRuntimeMutex);
    for (const auto& item:vdfCandidateSets) if (item.context==context) return item.records;
    return {};
}
optional<VdfElection::Candidate> ReadOwnVdfProof(const VdfElection::Context& context) {
    lock_guard lock(vdfRuntimeMutex);
    for (const auto& item:vdfOwnProofs) if (item.context==context) return item;
    return nullopt;
}
bool StoreVdfCandidate(const VdfElection::Candidate& record,bool own=false) {
    lock_guard lock(vdfRuntimeMutex);
    if (own) {
        if (none_of(vdfOwnProofs.begin(),vdfOwnProofs.end(),[&](const auto& item){return item.context==record.context;})) {
            vdfOwnProofs.push_back(record);
            if (vdfOwnProofs.size()>8) vdfOwnProofs.pop_front();
            vdfOwnProofVersion++;
        }
    }
    auto found=find_if(vdfCandidateSets.begin(),vdfCandidateSets.end(),[&](const auto& item){return item.context==record.context;});
    if (found==vdfCandidateSets.end()) {
        if (vdfCandidateSets.size()==8) vdfCandidateSets.pop_front();
        vdfCandidateSets.push_back({record.context,{}});
        found=prev(vdfCandidateSets.end());
    }
    auto before=found->records;
    found->records.push_back(record);
    found->records=MergeVdfCandidates(std::move(found->records));
    return before!=found->records;
}
uint64_t ReadVdfParentSlot() {
    return DBVdfParentSlot();
}
vector<VdfElection::Context> ReadVdfContexts() {
    const auto head=ReadChainHead();
    if(!head.producers||VdfConsensus::config.workElection)return {};
    return {head.producers->context,head.producers->nextContext};
}
bool IsExpectedVdfContext(const VdfElection::Context& context) {
    if (!VdfConsensus::config.enabled||VdfConsensus::config.workElection) return false;
    for (const auto& expected:ReadVdfContexts()) if (expected==context) return true;
    return false;
}
void PublishVdfCandidate(const VdfElection::Candidate& record,uint64_t source=0) {
    auto encoded=VdfElection::EncodeCandidate(record);
    BroadcastData(GenerateMessage(49,encoded),source);
}
bool QueueVdfCandidate(const VdfElection::Candidate& record,uint64_t source) {
    if (!vdfVerifyThreads) return true;
    size_t count=vdfPendingProofs.load();
    do { if (count>=32) return false; } while (!vdfPendingProofs.compare_exchange_weak(count,count+1));
    try {
        post(*vdfVerifyThreads,[record,source] {
            struct Release { ~Release(){vdfPendingProofs--;} } release;
            try {
                if (!IsExpectedVdfContext(record.context)) { VdfConsensus::invalidProofs++; return; }
                auto best=ReadVdfCandidates(record.context);
                if (find(best.begin(),best.end(),record)!=best.end()) { vdfSkippedProofs++; return; }
                // A worse claimed score cannot enter the five verified records.
                // A better score is never admitted until its proof is checked.
                if (best.size()==5&&!VdfConsensus::CandidateLess(record,best.back())) { vdfSkippedProofs++; return; }
                if (!VdfConsensus::VerifyProof(record,record.context)) return;
                if (StoreVdfCandidate(record)) PublishVdfCandidate(record,source);
            } catch (const exception& error) { spdlog::warn("VDF message: {}",error.what()); }
        });
    } catch (...) { vdfPendingProofs--; throw; }
    return true;
}
void SendVdfCandidates(const shared_ptr<Peer>& peer) {
    if (!VdfConsensus::config.enabled) return;
    if (VdfConsensus::config.workElection) {SendWorkRecords(peer);return;}
    vector<VdfElection::Candidate> records;
    for (const auto& context:ReadVdfContexts()) {
        auto best=ReadVdfCandidates(context);
        records.insert(records.end(),best.begin(),best.end());
        if (auto own=ReadOwnVdfProof(context)) records.push_back(*own);
    }
    vector<VdfElection::EncodedCandidate> sent;
    for (const auto& record:records) {
        auto encoded=VdfElection::EncodeCandidate(record);
        if (find(sent.begin(),sent.end(),encoded)!=sent.end()) continue;
        SendData(peer,GenerateMessage(49,encoded)); sent.push_back(encoded);
    }
}

// Called by GenerateBlock with dbCommitMutex held, before taking txpoolMutex.
bool PrepareVdfBlock(uint64_t height,const array<uint8_t,32>& parent,VdfConsensus::Extension& extension) {
    if (VdfConsensus::config.workElection) {
        const auto attempt=MakeVdfAttempt(height,parent,VdfConsensus::CurrentSlot());
        if (WasVdfAttemptDeclined(attempt)) return false;
        vdfPrepareAttempts++;
        return PrepareWorkBlock(height,parent,extension)||DeclineVdfAttempt(attempt);
    }
    if (!vdfIdentityReady||!produceBlocks||DBReadCurrentBlock()!=parent) return false;
    const auto attempt=MakeVdfAttempt(height,parent,VdfConsensus::CurrentSlot());
    if (WasVdfAttemptDeclined(attempt)) return false;
    vdfPrepareAttempts++;
    auto epoch=VdfConsensus::Epoch(height);
    if (epoch<2&&!vdfBootstrapProduce) return DeclineVdfAttempt(attempt);
    extension.slot=attempt.slot;
    if (extension.slot<VdfConsensus::MinimumSlot(height)) return DeclineVdfAttempt(attempt);
    const auto parentExtension=DBVdfParentExtension();
    auto parentSlot=parentExtension?parentExtension->slot:VdfConsensus::StartSlot()-1;
    if (extension.slot<=parentSlot) return DeclineVdfAttempt(attempt);
    extension.producer=vdfPublicKey;
    auto active=DBVdfActiveCandidates(height);
    auto member=any_of(active.begin(),active.end(),[](const auto& record){return record.publicKey==vdfPublicKey;});
    if (VdfConsensus::config.consecutiveBlocks) {
        extension.turn=VdfConsensus::ProducerTurn{};
        if (epoch>=2&&!active.empty()) {
            const bool sameEpoch=height>2&&VdfConsensus::Epoch(height-1)==epoch;
            extension.turn=VdfConsensus::ScheduleTurn(extension.slot,parentSlot,
                parentExtension?parentExtension->turn:nullopt,sameEpoch,VdfConsensus::config);
            if (member) {
                const auto scheduled=VdfConsensus::ScheduledTurnProducer(extension.slot,parentSlot,
                    parentExtension?parentExtension->turn:nullopt,sameEpoch,active,VdfConsensus::config);
                if (!scheduled||*scheduled!=vdfPublicKey) return DeclineVdfAttempt(attempt);
            } else {
                if (extension.slot-parentSlot<VdfConsensus::RecoverySlotGap(active.size(),VdfConsensus::config)) return DeclineVdfAttempt(attempt);
                extension.turn->blocks=0;
            }
        }
    } else if (!VdfConsensus::CanProduce(vdfPublicKey,extension.slot,parentSlot,epoch,active)) return DeclineVdfAttempt(attempt);
    if (epoch<2||active.empty()||!member) {
        if (epoch>=2&&!active.empty()&&extension.slot-parentSlot<VdfConsensus::config.fallbackSlots) return DeclineVdfAttempt(attempt);
        extension.producerProof=ReadOwnVdfProof(DBVdfContext(epoch));
        if (!extension.producerProof) return DeclineVdfAttempt(attempt);
    }
    if (epoch>0) {
        auto candidates=DBVdfCandidatesForNextBlock();
        auto received=ReadVdfCandidates(DBVdfContext(epoch+1));
        candidates.insert(candidates.end(),received.begin(),received.end());
        extension.candidates=MergeVdfCandidates(std::move(candidates));
    }
    return true;
}
void LoadVdfIdentity(const string& dataPath,const string& configuredPath) {
    auto path=configuredPath.empty()?Utf8Path(dataPath)/"vdf-identity.seed":Utf8Path(configuredPath);
    if (filesystem::is_symlink(path)) throw runtime_error("VDF identity must be an ordinary seed file");
    if (!filesystem::exists(path)) {
        if (!configuredPath.empty()) throw runtime_error("VDF seed file does not exist");
        array<uint8_t,32> seed{}; randombytes_buf(seed.data(),seed.size());
        ofstream output(path,ios::out|ios::binary);
        if (!output) throw runtime_error("Cannot create VDF seed file");
        filesystem::permissions(path,filesystem::perms::owner_read|filesystem::perms::owner_write,filesystem::perm_options::replace);
        output<<U32ToHex(seed)<<'\n'; output.close();
        sodium_memzero(seed.data(),seed.size());
        if (!output) throw runtime_error("Cannot write VDF seed file");
    }
    if (!filesystem::is_regular_file(path)||filesystem::file_size(path)>128) throw runtime_error("Invalid VDF seed file");
    ifstream input(path); string text,extra;
    if (!(input>>text)||(input>>extra)||text.size()!=64) throw runtime_error("VDF seed file must contain 32 bytes encoded as hex");
    auto seed=HexToU32(text);
    if (crypto_sign_seed_keypair(vdfPublicKey.data(),vdfSecretKey.data(),seed.data())!=0) throw runtime_error("VDF key derivation failed");
    sodium_memzero(seed.data(),seed.size()); sodium_memzero(text.data(),text.size());
    vdfIdentityReady=true;
}
void InitializeVdfRuntime(const string& dataPath,const string& identityPath) {
    pendingSuccessors.Clear();isTxCommitteeMember=IsCurrentTxCommitteeMember;
    if (!VdfConsensus::config.enabled) return;
    { lock_guard lock(vdfAttemptMutex); vdfDeclinedAttempt.reset(); }
    if (produceBlocks) LoadVdfIdentity(dataPath,identityPath);
    prepareVdfBlock=PrepareVdfBlock;
    signVdfBlock=[](const array<uint8_t,32>& hash,VdfConsensus::Signature& signature) {
        if (!vdfIdentityReady) return false;
        signature=VdfConsensus::SignHash(hash,vdfSecretKey); return true;
    };
    if (VdfConsensus::config.workElection) {InitializeWorkRuntime(dataPath);return;}
    vdfVerifyThreads=make_unique<thread_pool>(1);
    if (!produceBlocks) return;
    vdfComputeThread=thread([] {
        try {
            uint64_t lastRequest=0;
            while (nodeRunning) {
                auto contexts=ReadVdfContexts();
                for (const auto& context:contexts) {
                    if (!nodeRunning) break;
                    if (ReadOwnVdfProof(context)) continue;
                    auto start=GetSteadyTime();
                    auto record=VdfElection::CreateCandidate(context,vdfSecretKey);
                    vdfGeneratedNs+=GetSteadyTime()-start; vdfComputed++;
                    if (!VdfConsensus::VerifyProof(record,context)) throw runtime_error("Locally generated VDF failed verification");
                    if (StoreVdfCandidate(record,true)) PublishVdfCandidate(record);
                    WakeMainLoop();
                }
                auto now=GetSteadyTime();
                if (now-lastRequest>=1000000000ULL) {
                    BroadcastData(GenerateMessage(50,{})); lastRequest=now;
                }
                this_thread::sleep_for(milliseconds(20));
            }
        } catch (const exception& error) {
            spdlog::error("VDF worker stopped: {}",error.what());
            nodeFailed=true;
            if (nodeIO) nodeIO->stop();
        }
    });
}
void StopVdfRuntime() {
    StopWorkRuntime();
    if (vdfComputeThread.joinable()) vdfComputeThread.join();
    if (vdfVerifyThreads) { vdfVerifyThreads->join(); vdfVerifyThreads.reset(); }
    sodium_memzero(vdfSecretKey.data(),vdfSecretKey.size());
}
nlohmann::json GetVdfStats() {
    if (!VdfConsensus::config.enabled) return {{"enabled",false}};
    if (VdfConsensus::config.workElection) {
        auto result=GetWorkStats();result.update(GetVdfPeerStats());
        result.update({{"send_deadline_late_ms",vdfSendLateNs.load()/1e6},{"send_deadlines",vdfSendDeadlines.load()},
            {"stale_proposals",vdfStaleProposals.load()}});return result;
    }
    shared_lock lock(dbCommitMutex);
    auto height=DBReadBlockHeight()+1,epoch=VdfConsensus::Epoch(height);
    auto producers=nlohmann::json::array(),candidates=nlohmann::json::array();
    const auto active=DBVdfActiveCandidates(height);
    for (const auto& record:active) producers.push_back(U32ToHex(record.publicKey));
    if (epoch>0) for (const auto& record:DBVdfCandidatesForNextBlock())
        candidates.push_back({{"public_key",U32ToHex(record.publicKey)},{"score",U32ToHex(VdfConsensus::Score(record))}});
    VdfConsensus::Extension proposed;
    bool eligible=PrepareVdfBlock(height,DBReadCurrentBlock(),proposed);
    optional<VdfConsensus::PublicKey> scheduled;
    const auto parent=DBVdfParentExtension();
    if (VdfConsensus::config.producerRotation&&epoch>=2) {
        if (VdfConsensus::config.consecutiveBlocks&&parent&&VdfConsensus::CurrentSlot()>parent->slot)
            scheduled=VdfConsensus::ScheduledTurnProducer(VdfConsensus::CurrentSlot(),parent->slot,parent->turn,
                height>2&&VdfConsensus::Epoch(height-1)==epoch,active,VdfConsensus::config);
        else if (!VdfConsensus::config.consecutiveBlocks)
            scheduled=VdfConsensus::ScheduledProducer(VdfConsensus::CurrentSlot(),active);
    }
    nlohmann::json result={{"enabled",true},{"public_key",vdfIdentityReady?U32ToHex(vdfPublicKey):string{}},
        {"producer_rotation",VdfConsensus::config.producerRotation},
        {"consecutive_blocks",VdfConsensus::config.consecutiveBlocks},
        {"producer_timeout_slots",VdfConsensus::config.producerTimeoutSlots},
        {"turn_number",parent&&parent->turn?parent->turn->number:0},
        {"turn_blocks",parent&&parent->turn?parent->turn->blocks:0},
        {"bootstrap_produce",vdfBootstrapProduce},
        {"scheduled_producer",scheduled?U32ToHex(*scheduled):string{}},
        {"epoch",epoch},{"next_epoch",epoch+1},{"slot",VdfConsensus::CurrentSlot()},
        {"eligible",eligible},{"producers",producers},{"candidates",candidates},
        {"computed",vdfComputed.load()},{"generation_ms",vdfGeneratedNs.load()/1e6},
        {"proof_checks",VdfConsensus::proofChecks.load()},{"proof_cache_hits",VdfConsensus::proofCacheHits.load()},
        {"invalid_proofs",VdfConsensus::invalidProofs.load()},{"skipped_proofs",vdfSkippedProofs.load()},
        {"pending_proofs",vdfPendingProofs.load()},
        {"prepare_attempts",vdfPrepareAttempts.load()},{"declined_attempt_hits",vdfDeclinedAttemptHits.load()},
        {"extension_cache_hits",vdfExtensionCacheHits.load()},{"extension_loads",vdfExtensionLoads.load()},
        {"extension_read_bytes",vdfExtensionReadBytes.load()}};
    result.update({{"send_deadline_late_ms",vdfSendLateNs.load()/1e6},{"send_deadlines",vdfSendDeadlines.load()},
        {"stale_proposals",vdfStaleProposals.load()}});
    result.update(GetVdfPeerStats());
    return result;
}

bool WaitForPendingSuccessor(const ChainHead& head,uint64_t slot) {
    if(!VdfConsensus::config.workElection||!vdfIdentityReady)return false;
    const auto schedule=PublishedWorkSchedule(head,slot);
    if(!schedule||schedule->producer!=vdfPublicKey)return false;
    const auto waitMs=WorkRules::FixedEnabledForHeight(head.height+1,VdfConsensus::config)?
        VdfConsensus::config.slotMs:
        min(uint64_t(1000),VdfConsensus::config.slotMs*VdfConsensus::config.producerTimeoutSlots);
    return pendingSuccessors.Wait(head.version,head.hash,GetSteadyTime(),waitMs*1'000'000ULL);
}
bool FreshVdfProposal(const vector<uint8_t>& data,const VdfConsensus::Extension& generated,uint64_t version) {
    if (data.size()<112) return false;
    shared_lock lock(dbCommitMutex);
    const auto head=ReadChainHead();
    if (head.version!=version||ReadU64(data.data()+64)!=head.height+1||
            !equal(head.hash.begin(),head.hash.end(),data.begin())) return false;
    const auto slot=VdfConsensus::CurrentSlot();
    if (generated.slot>slot) return false;
    if (WorkRules::FixedEnabledForHeight(head.height+1,VdfConsensus::config)&&generated.slot!=slot) return false;
    if (VdfConsensus::config.workElection) {
        const auto state=ReadWorkStateLocked(slot);
        const auto scheduled=WorkRules::Preview(state,slot,VdfConsensus::config);
        return scheduled&&scheduled->producer==generated.producer&&generated.turn&&scheduled->turn==*generated.turn&&
            !WaitForPendingSuccessor(head,slot);
    }
    const auto height=head.height+1;
    if (VdfConsensus::Epoch(height)<2||generated.producerProof) return true;
    const auto active=DBVdfActiveCandidates(height);
    if (active.empty()) return true;
    if (!VdfConsensus::config.consecutiveBlocks) {
        const auto scheduled=VdfConsensus::ScheduledProducer(slot,active);
        return scheduled&&*scheduled==generated.producer;
    }
    const auto parent=DBVdfParentExtension();
    const auto parentSlot=parent?parent->slot:VdfConsensus::StartSlot()-1;
    const bool sameEpoch=height>2&&VdfConsensus::Epoch(height-1)==VdfConsensus::Epoch(height);
    const auto turn=VdfConsensus::ScheduleTurn(slot,parentSlot,parent?parent->turn:nullopt,sameEpoch,VdfConsensus::config);
    const auto producer=VdfConsensus::ScheduledTurnProducer(slot,parentSlot,parent?parent->turn:nullopt,
        sameEpoch,active,VdfConsensus::config);
    return producer&&*producer==generated.producer&&generated.turn&&turn==*generated.turn;
}
void RunVdfBlockLoop() {
    try {
        uint64_t lastProducedSlot=UINT64_MAX;
        uint64_t attemptedSlot=UINT64_MAX,attemptedVersion=UINT64_MAX;
        uint64_t attemptedProofVersion=UINT64_MAX;
        size_t attemptedReady=SIZE_MAX;
        optional<steady_clock::time_point> commitTime;
        const auto propagationMs=max(uint64_t(1),min(uint64_t(12),VdfConsensus::config.slotMs/4));
        chain::BlockSendSchedule sendSchedule(VdfConsensus::config.slotMs,propagationMs);
        auto commitReady=[&] {
            if (!blockReady) {commitTime.reset();return;}
            bool rotating=false;
            if (VdfConsensus::config.producerRotation) {
                lock_guard lock(blockBufferLock);
                const auto& extension=BlockBuffer[0].first.vdf;
                rotating=extension&&!extension->producerProof;
            }
            if (!commitTime) commitTime=steady_clock::now()+milliseconds(rotating?0:propagationMs);
            if (nodeRunning&&steady_clock::now()<*commitTime) return;
            pair<Block,vector<uint8_t>> selected;
            {lock_guard lock(blockBufferLock);selected=std::move(BlockBuffer[0]);BlockBuffer[0]={};blockReady=false;}
            commitTime.reset();
            if (!selected.second.empty()&&CommitBlock(selected.first,selected.second)) {
                AnnounceBlock(selected.second);forkReady=true;
                if (VdfConsensus::config.workElection) WakeWorkControl();
            }
        };
        while (nodeRunning||blockReady||forkReady) {
            if (ProcessForks()) {
                AnnounceBlock(DBReadBlockByHash(DBReadCurrentBlock()));commitTime.reset();
                if (VdfConsensus::config.workElection) WakeWorkControl();
            }
            // Adopt an already received parent before selecting transactions
            // and signing a new block for the continuous producer's turn.
            if (VdfConsensus::config.consecutiveBlocks) commitReady();
            auto slot=VdfConsensus::CurrentSlot();
            const auto logicalMs=uint64_t(GetLogicalTimeUs()/1000);
            const auto scheduledAt=steady_clock::now();
            size_t ready;
            { lock_guard lock(txpoolMutex); ready=readyPoolTx; }
            auto full=maxBlockTx;
            const auto head=ReadChainHead();
            sendSchedule.Observe(logicalMs,scheduledAt,head.version);
            const bool atDeadline=sendSchedule.Due(scheduledAt);
            const auto stateVersion=head.version;
            const auto proofVersion=vdfOwnProofVersion.load();
            const bool earlyAttempt=full&&ready>=full&&
                (attemptedSlot!=slot||attemptedReady!=ready||attemptedVersion!=stateVersion||attemptedProofVersion!=proofVersion);
            if (nodeRunning&&produceBlocks&&slot!=lastProducedSlot&&
                (earlyAttempt||atDeadline)&&
                !WasVdfAttemptDeclined(MakeVdfAttempt(head.height+1,head.hash,slot))&&
                !WaitForPendingSuccessor(head,slot)) {
                attemptedSlot=slot; attemptedReady=ready; attemptedVersion=stateVersion;
                attemptedProofVersion=proofVersion;
                auto data=GenerateBlock();
                if (!data.empty()&&(atDeadline||ReadU64(data.data()+72)>=full)) {
                    // Fixed scheduling checks the signed slot again before the
                    // first publication; work finishing later is discarded.
                    optional<VdfConsensus::Extension> generated;
                    if (ReadVdfExtension(data,generated)&&generated&&
                            FreshVdfProposal(data,*generated,head.version)&&!forkReady) {
                        slot=generated->slot;lastProducedSlot=slot;
                        if (atDeadline) {
                            vdfSendDeadlines++;
                            vdfSendLateNs+=duration_cast<nanoseconds>(scheduledAt-sendSchedule.Deadline()).count();
                        }
                        if (ProcessBlock(data)) {
                            localProposals++;
                            AnnounceBlock(data);
                        }
                    } else {
                        vdfStaleProposals++;
                    }
                }
            }
            if (atDeadline) {
                const auto nowMs=uint64_t(GetLogicalTimeUs()/1000);
                sendSchedule.Advance(nowMs,steady_clock::now(),lastProducedSlot==nowMs/VdfConsensus::config.slotMs);
            }
            commitReady();
            if (!nodeRunning&&!blockReady&&!forkReady) break;
            const auto waitLogicalMs=uint64_t(GetLogicalTimeUs()/1000);
            const auto slotBoundary=steady_clock::now()+milliseconds(
                VdfConsensus::config.slotMs-waitLogicalMs%VdfConsensus::config.slotMs);
            unique_lock lock(txpoolMutex);
            const bool buffered=blockReady;
            auto wake=min(sendSchedule.Deadline(),slotBoundary);
            if (commitTime) wake=min(wake,*commitTime);
            txpoolCondition.wait_until(lock,wake,[&] {
                return !nodeRunning||forkReady||(blockReady&&!buffered)||
                    (readyPoolTx>=maxBlockTx&&readyPoolTx!=ready)||
                    vdfOwnProofVersion.load()!=proofVersion;
            });
        }
    } catch (const exception& error) {
        spdlog::error("VDF block loop stopped: {}",error.what());
        nodeFailed=true; nodeRunning=false;
        if (nodeIO) nodeIO->stop();
    }
}
