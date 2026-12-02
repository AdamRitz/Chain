#include <filesystem>
#include <iostream>
#include "../Network/Server.h"

namespace {
namespace vdf=chain::vdf_consensus;
namespace rules=chain::work_consensus;
using Digest=chain::work_election::Digest;
void Require(bool ok,const char* message){if(!ok)throw std::runtime_error(message);}
void ClearForkCache(){std::lock_guard lock(forkMutex);forkBlocks.clear();forkChecks.clear();forkBytes=0;forkReady=false;}
std::uint64_t testSlot=1000;
std::vector<Wallet> wallets;

void Configure(std::uint64_t activationRound,std::uint64_t activationSlot) {
    auto bootstrap=nlohmann::json::array();
    for(const auto& wallet:wallets)bootstrap.push_back(U32ToHex(wallet.public_key));
    rules::fixedSchedule={activationRound,activationSlot};rules::deferredStartEpoch=2;
    SetGenesisUsers({{"base_fee",0},{"accounts",nlohmann::json::array()},
        {"vdf",{{"enabled",true},{"producer_rotation",true},{"epoch_blocks",160},
            {"consecutive_blocks",32},{"producer_timeout_slots",2},{"slot_ms",200},
            {"start_time_ms",200000},{"fallback_slots",20},{"future_slots",1},{"producers",5},
            {"iterations",chain::vdf_election::kMinIterations},{"work_election",true},
            {"work_election_version",2},{"work_proof_version",2},{"work_iterations",3000000},
            {"work_groups",4},{"work_group_size",16},{"commit_start_slot",40},{"commit_end_slot",50},
            {"reveal_end_slot",60},{"ticket_end_slot",80},{"first_proof_end_slot",100},
            {"second_ticket_end_slot",120},{"proof_end_slot",140},{"first_ticket_percent",5},
            {"second_ticket_percent",15},{"bootstrap_producers",bootstrap}}}});
    vdf::currentTimeMs=[] {return testSlot*vdf::config.slotMs;};
}
void Open(const std::filesystem::path& path) {
    InitDB(path.string(),true);GenerateGenesisBlock();
    rocksdb::WriteBatch batch;
    batch.Put("WorkFixedSchedule",nlohmann::json{{"start_round",rules::fixedSchedule.startEpoch},
        {"start_slot",rules::fixedSchedule.startSlot}}.dump());
    batch.Put("WorkDeferredStartRound",std::to_string(rules::deferredStartEpoch));
    DBWriteBatch(batch);
}
void Close() {
    if(db)DBFlush();
    db.reset();ClearForkCache();ClearVdfExtensionCache();ClearWorkStateCache();
}
const Wallet& Identity(const Digest& key) {
    const auto found=std::find_if(wallets.begin(),wallets.end(),[&](const Wallet& w){return w.public_key==key;});
    Require(found!=wallets.end(),"Unknown test producer");return *found;
}
struct Branch {
    rules::State state;
    std::vector<ForkEntry> blocks;
    Digest tip;
    std::uint8_t variant=0;
    explicit Branch(Digest genesis,std::uint8_t selected=0):tip(genesis),variant(selected) {
        const auto start=rules::fixedSchedule.startEpoch==0?rules::fixedSchedule.startSlot:vdf::StartSlot();
        state=rules::Initialize(vdf::config,genesisRoot,0,start,genesis,vdf::config.bootstrapProducers,vdf::StartSlot()-1);
    }
    const ForkEntry& Add(std::uint64_t slot) {
        const auto height=blocks.size()+2;
        if(rules::FixedEnabledForHeight(height,vdf::config))state=rules::ForFixedSlot(state,slot,tip,vdf::config);
        else if(vdf::Epoch(height)!=state.epoch)state=rules::ForNextEpoch(state,slot,tip,vdf::config);
        state=rules::ForSlot(state,slot,vdf::config);
        const auto schedule=rules::Preview(state,slot,vdf::config);
        Require(bool(schedule),"Test slot has no producer");
        rules::Delta delta;delta.version=static_cast<std::uint8_t>(state.electionVersion);
        const auto phase=slot-state.startSlot;
        Digest secret{};secret[0]=std::uint8_t(11+variant);
        const auto context=rules::BeaconContextFor(state);
        if(phase==vdf::config.commitStartSlot)
            for(const auto& key:state.committee)delta.commits.push_back(chain::work_election::CreateCommit(context,Identity(key).private_key,secret));
        if(phase==vdf::config.commitEndSlot)
            for(const auto& key:state.committee)delta.reveals.push_back(chain::work_election::CreateReveal(context,Identity(key).private_key,secret));
        if(rules::CanFinalize(state,slot,vdf::config))delta.finalization=rules::ExpectedFinalization(state,slot,vdf::config);
        Block block;block.height=height;block.previousHash=tip;
        vdf::Extension ext;ext.slot=slot;ext.producer=schedule->producer;ext.turn=schedule->turn;ext.work=rules::EncodeDelta(delta);
        block.vdf=std::move(ext);block.merkleRoot=vdf::MerkleRoot(MerkleCompute(std::vector<Digest>{}),*block.vdf);
        (void)SerializeBlockALL(block);vdf::Sign(*block.vdf,block.hash,Identity(schedule->producer).private_key);
        auto bytes=SerializeBlockALL(block);testSlot=std::max(testSlot,slot);
        Require(VerifyBlock(bytes),"Fixed branch failed encoding/signature verification");
        state=rules::Advance(state,delta,slot,schedule->producer,schedule->turn,
            [](std::uint64_t,Digest&){return false;},vdf::config);
        tip=block.hash;blocks.emplace_back(std::move(block),std::move(bytes));return blocks.back();
    }
    Digest Anchor(std::uint64_t epoch)const {
        std::vector<std::pair<std::uint64_t,Digest>> items;
        for(const auto& [block,bytes]:blocks)
            if(rules::FixedEpoch(block.height,block.vdf->slot,vdf::config)==epoch)items.emplace_back(block.vdf->slot,block.hash);
        return rules::FixedRoundAnchor(genesisRoot,epoch,items,vdf::config);
    }
};
void Commit(const ForkEntry& entry) {
    Require(DBCheckBlockUsers(entry.second),"Valid fixed candidate failed state validation");
    Require(DBCommitBlock(entry.first.hash,entry.second),"Fixed block commit failed");
}
void CheckState(const rules::State& expected) {
    const auto state=DBWorkState();
    Require(state&&state->epoch==expected.epoch&&state->startSlot==expected.startSlot&&state->lastSlot==expected.lastSlot&&
        state->anchor==expected.anchor&&state->committee==expected.committee&&state->seed==expected.seed&&
        state->commits==expected.commits&&state->reveals==expected.reveals&&state->frozen==expected.frozen&&
        state->blocksProduced==expected.blocksProduced&&state->turn==expected.turn,"Database replay changed fixed round state");
}
void SparseAndReorganization(const std::filesystem::path& path) {
    Configure(0,1000);testSlot=1000;Open(path);const auto genesis=DBReadCurrentBlock();
    Branch original(genesis);
    for(const auto slot:{1032ULL,1040ULL,1050ULL,1160ULL,1480ULL})Commit(original.Add(slot));
    Require(DBReadBlockHeight()==6&&DBCompletedWorkRounds()==3,"Empty slots or rounds became actual blocks");
    Require(DBWorkRoundHeights(0)==std::pair<std::uint64_t,std::uint64_t>{2,5}&&
        DBWorkRoundHeights(2)==std::pair<std::uint64_t,std::uint64_t>{6,6},"Sparse round height index is incorrect");
    Require(DBWorkAnchor(0)==original.Anchor(0)&&DBWorkAnchor(2)==original.Anchor(2),"Sparse or entirely empty round anchor differs");
    const auto oldAnchor=DBWorkAnchor(0);CheckState(original.state);
    ClearVdfExtensionCache();ClearWorkStateCache();CheckState(original.state);
    const auto before=ReadChainHead();
    auto valid=original.Add(1481);auto wrong=valid.first;
    {
        std::unique_lock writing(dbCommitMutex);
        auto checked=std::async(std::launch::async,[&]{return PublishedBlockProducerMatches(valid.first,before);});
        const auto finished=checked.wait_for(std::chrono::milliseconds(250))==std::future_status::ready;
        writing.unlock();Require(checked.get()&&finished,"Published producer check waited for a database write");
    }
    auto corrupt=valid.first;corrupt.vdf->signature[0]^=1;
    Require(!PublishedBlockProducerMatches(corrupt,before),"Published producer check accepted a modified signature");
    corrupt=valid.first;corrupt.previousHash[0]^=1;
    Require(!PublishedBlockProducerMatches(corrupt,before),"Published producer check accepted another parent");
    corrupt=valid.first;corrupt.vdf->slot=rules::fixedSchedule.startSlot-1;
    corrupt.merkleRoot=vdf::MerkleRoot(MerkleCompute(std::vector<Digest>{}),*corrupt.vdf);
    (void)SerializeBlockALL(corrupt);vdf::Sign(*corrupt.vdf,corrupt.hash,Identity(corrupt.vdf->producer).private_key);
    Require(!VerifyBlock(SerializeBlockALL(corrupt)),"Pre-activation slot threw or passed generic validation");
    wrong.vdf->producer=wallets[4].public_key;
    wrong.merkleRoot=vdf::MerkleRoot(MerkleCompute(std::vector<Digest>{}),*wrong.vdf);
    (void)SerializeBlockALL(wrong);vdf::Sign(*wrong.vdf,wrong.hash,wallets[4].private_key);
    const auto wrongBytes=SerializeBlockALL(wrong);
    Require(!PublishedBlockProducerMatches(wrong,before),"Published producer check accepted the wrong window owner");
    Require(VerifyBlock(wrongBytes)&&!DBCheckBlockUsers(wrongBytes),"Wrong window producer was accepted");
    Require(ReadChainHead().hash==before.hash,"Rejected producer changed the chain");
    testSlot=1481;Require(FreshVdfProposal(valid.second,*valid.first.vdf,before.version),"Fresh fixed proposal was refused");
    testSlot=1482;Require(!FreshVdfProposal(valid.second,*valid.first.vdf,before.version),"Expired local proposal remained publishable");
    Require(DBCheckBlockUsers(valid.second),"Historical block was rejected by its reception time");

    Branch alternate(genesis,1);
    for(const auto slot:{1032ULL,1040ULL,1050ULL,1064ULL,1110ULL,1159ULL,1160ULL,1328ULL,1480ULL})alternate.Add(slot);
    for(std::size_t i=0;i+1<alternate.blocks.size();++i) {
        const auto& entry=alternate.blocks[i];
        if(DBReadBlockHashByHeight(entry.first.height)!=entry.first.hash)
            Require(QueueForkBlock(entry.first,entry.second,false),"Alternative fixed ancestor was not queued");
    }
    std::vector<std::vector<std::uint8_t>> detached;
    Require(AdoptFork(alternate.blocks.back(),detached)==1&&!detached.empty(),"Fixed sparse branch was not adopted");
    Require(DBWorkAnchor(0)==alternate.Anchor(0)&&DBWorkAnchor(0)!=oldAnchor,"Reorganization reused a previous branch Work anchor");
    CheckState(alternate.state);ClearVdfExtensionCache();ClearWorkStateCache();CheckState(alternate.state);
    const auto hash=DBReadCurrentBlock();Close();rules::fixedSchedule={};rules::deferredStartEpoch=UINT64_MAX;
    InitDB(path.string(),true);GenerateGenesisBlock();
    Require(rules::fixedSchedule==rules::FixedScheduleActivation{0,1000}&&rules::deferredStartEpoch==2&&
        DBReadCurrentBlock()==hash,"Restart lost fixed schedule or canonical history");
    CheckState(alternate.state);Require(DBWorkAnchor(0)==alternate.Anchor(0),"Restart changed sparse round anchor");Close();
}
void LegacyActivation(const std::filesystem::path& path) {
    Configure(1,4000);testSlot=1000;Open(path);Branch branch(DBReadCurrentBlock());
    for(std::uint64_t slot=1000;slot<1160;++slot)Commit(branch.Add(slot));
    const auto legacyAnchor=DBWorkAnchor(0);
    testSlot=3990;std::uint64_t preview=0;
    const auto waiting=ReadWorkState(testSlot,&preview);
    Require(preview==4000&&waiting.epoch==1&&waiting.startSlot==4000,"Startup before activation did not wait for its configured slot");
    Require(ReadPublishedWorkState(ReadChainHead(),testSlot).has_value()&&!PublishedWorkSchedule(ReadChainHead(),testSlot),
        "Activation preview authorized an early block or lost readiness");
    vdfIdentityReady=true;vdfPublicKey=wallets[0].public_key;produceBlocks=true;
    vdf::Extension early;
    Require(!PrepareWorkBlock(DBReadBlockHeight()+1,DBReadCurrentBlock(),early),"Producer started before fixed activation");
    vdfIdentityReady=false;
    Commit(branch.Add(4032));Commit(branch.Add(4160));
    Require(DBReadBlockHeight()==163&&DBWorkState()->epoch==2&&DBCompletedWorkRounds()==2,
        "Upgrade still uses actual height for new rounds");
    Require(DBWorkAnchor(0)==legacyAnchor&&vdf::config.workIterations==3000000&&
        vdf::config.workGroups==4&&vdf::config.workGroupSize==16,"Upgrade changed old Work material or difficulty");
    ClearVdfExtensionCache();ClearWorkStateCache();CheckState(branch.state);
    const auto hash=DBReadCurrentBlock();Close();rules::fixedSchedule={};rules::deferredStartEpoch=UINT64_MAX;
    InitDB(path.string(),true);GenerateGenesisBlock();
    Require(DBReadCurrentBlock()==hash&&rules::fixedSchedule==rules::FixedScheduleActivation{1,4000}&&
        DBWorkAnchor(0)==legacyAnchor,"Restart changed legacy Work history");CheckState(branch.state);Close();
}
void RejectOverlappingActivation(const std::filesystem::path& path) {
    Configure(1,4000);rules::fixedSchedule={};testSlot=1000;
    InitDB(path.string(),true);GenerateGenesisBlock();Branch branch(DBReadCurrentBlock());
    for(std::uint64_t slot=1000;slot<1159;++slot)Commit(branch.Add(slot));
    Commit(branch.Add(1500));Close();
    // 1400 exceeds MinimumSlot(162)=1160, but precedes the actual old tip.
    rules::fixedSchedule={1,1400};bool rejected=false;
    try{InitDB(path.string(),true);}catch(const std::runtime_error&){rejected=true;}
    Require(rejected,"Activation before the actual old tip passed startup validation");Close();
    rules::fixedSchedule={1,1500};rejected=false;
    try{InitDB(path.string(),true);}catch(const std::runtime_error&){rejected=true;}
    Require(rejected,"Activation reused the last legacy block slot");Close();
    rules::fixedSchedule={1,1501};InitDB(path.string(),true);GenerateGenesisBlock();
    Require(ReadWorkState(1501).epoch==1,"The first slot after the old tip was rejected");Close();
}
} // namespace
int main(int argc,char** argv) {
    try {
        Require(sodium_init()>=0,"Sodium initialization failed");spdlog::set_level(spdlog::level::off);
        for(std::uint8_t i=1;i<=5;++i){std::array<std::uint8_t,32> seed{};seed.fill(i);Wallet w;
            crypto_sign_seed_keypair(w.public_key.data(),w.private_key.data(),seed.data());wallets.push_back(w);}
        const auto path=std::filesystem::path(argc>1?argv[1]:"fixed-work-test")/std::to_string(GetSteadyTime());
        std::filesystem::create_directories(path);
        SparseAndReorganization(path/"sparse");LegacyActivation(path/"legacy");RejectOverlappingActivation(path/"overlap");
        std::cout<<"Fixed Work state checks passed\n";return 0;
    }catch(const std::exception& error){std::cerr<<"Fixed Work state check failed: "<<error.what()<<'\n';return 1;}
}
