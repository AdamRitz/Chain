#ifndef CHAIN_BLOCK_H
#define CHAIN_BLOCK_H
#include "Transaction.h"
#include "PendingSuccessor.h"
#include "../DB/PublishedCommittee.h"
#include "../Crypto/MerkleTree.h"
#include "../Crypto/ComputePool.h"
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/post.hpp>
#include <functional>
#include <latch>
using namespace std;

struct Block {
    array<uint8_t,32> previousHash{};
    array<uint8_t,32> merkleRoot{};
    uint64_t height=0;
    uint64_t txNum=0;
    array<uint8_t,32> hash{};
    vector<array<uint8_t,176>> txs;
    EvmPayloads evm;
    optional<chain::vdf_consensus::Extension> vdf;
};
// Set once before starting node threads. Preparation runs under the shared
// database commit lock and before the transaction pool lock; signing runs after
// both locks have been released.
std::function<bool(uint64_t,const array<uint8_t,32>&,chain::vdf_consensus::Extension&)> prepareVdfBlock;
std::function<bool(const array<uint8_t,32>&,chain::vdf_consensus::Signature&)> signVdfBlock;
std::function<void(const vector<uint8_t>&,const Block&,uint64_t)> relayBeforeExecution;
uint64_t epoch=2;
pair<Block,vector<uint8_t>> BlockBuffer[3];
mutex blockBufferLock;
atomic<uint64_t> blockBuildNs{0},blockVerifyNs{0},blockCount{0};
atomic<uint64_t> blockCommitNs{0};
atomic<uint64_t> duplicateBlocks{0};
atomic<bool> blockReady{false};
unique_ptr<boost::asio::thread_pool> blockVerifyThreads;
bool sharedComputeEnabled=false;
size_t blockVerifyNum=1;
atomic<size_t> blockVerifyJobs{0},peakBlockVerifyJobs{0};
atomic<uint64_t> coldSignatureNs{0},parallelSignatureBlocks{0};

bool VerifyBlockTransactions(const Block& block,const vector<bool>& verified) {
    vector<size_t> cold;
    for (size_t i=0;i<block.txs.size();i++) if (!verified[i]) cold.push_back(i);
    if (cold.empty()) return true;
    auto start=GetSteadyTime();
    atomic<bool> valid{true};
    exception_ptr failure; mutex failureMutex;
    auto verify=[&](size_t begin,size_t end) {
        try {
            for (size_t j=begin;j<end&&valid.load();j++) {
                auto i=cold[j]; auto input=block.evm.find(i);
                if (!VerifyTransaction(block.txs[i],input==block.evm.end()?span<const uint8_t>{}:span<const uint8_t>{input->second})) valid=false;
            }
        } catch (...) { lock_guard lock(failureMutex); failure=current_exception(); valid=false; }
    };
    if (sharedComputeEnabled) {
        const auto parts=(cold.size()+63)/64;
        const bool ok=chain::compute::GetPool().Run(parts,[&](size_t part) {
            verify(part*64,min((part+1)*64,cold.size()));return valid.load();
        },chain::compute::Priority::Block);
        coldSignatureNs+=GetSteadyTime()-start;if(parts>1)parallelSignatureBlocks++;
        if(failure)rethrow_exception(failure);
        return ok&&valid.load();
    }
    size_t parts=blockVerifyThreads&&cold.size()>=128?min(blockVerifyNum,cold.size()/64):1;
    latch done(ptrdiff_t(parts-1));
    auto chunk=(cold.size()+parts-1)/parts;
    for (size_t part=1;part<parts;part++) {
        auto begin=min(part*chunk,cold.size()),end=min(begin+chunk,cold.size());
        auto jobs=blockVerifyJobs.load(); bool queued=false;
        while (jobs<blockVerifyNum*2) if (blockVerifyJobs.compare_exchange_weak(jobs,jobs+1)) { queued=true; break; }
        if (queued) {
            auto peak=peakBlockVerifyJobs.load(); while (peak<jobs+1&&!peakBlockVerifyJobs.compare_exchange_weak(peak,jobs+1)) {}
            try { boost::asio::post(*blockVerifyThreads,[&,begin,end] { verify(begin,end); blockVerifyJobs--; done.count_down(); }); }
            catch (...) { blockVerifyJobs--; verify(begin,end); done.count_down(); }
        } else { verify(begin,end); done.count_down(); }
    }
    verify(0,min(chunk,cold.size())); done.wait();
    coldSignatureNs+=GetSteadyTime()-start; if (parts>1) parallelSignatureBlocks++;
    if (failure) rethrow_exception(failure);
    return valid.load();
}

// ------------------------------------------------序列化和反序列化------------------------------------------------
array<uint8_t,80> SerializeBlockHeader(const Block& block) {
    array<uint8_t,80> header{};
    memcpy(header.data(),block.previousHash.data(),32);
    memcpy(header.data()+32,block.merkleRoot.data(),32);
    WriteU64(header.data()+64,block.height);
    WriteU64(header.data()+72,block.txNum);
    return header;
}
bool UnSerializeBlock(const vector<uint8_t>& data,Block& block) {
    if (data.size()<112) return false;
    auto num=ReadU64(data.data()+72);
    if (!ReadBlockPayloads(data,&block.evm,&block.vdf)) return false;
    memcpy(block.previousHash.data(),data.data(),32);
    memcpy(block.merkleRoot.data(),data.data()+32,32);
    block.height=ReadU64(data.data()+64);
    block.txNum=num;
    memcpy(block.hash.data(),data.data()+80,32);
    block.txs.resize(num);
    if (num) memcpy(block.txs.data(),data.data()+112,num*176);
    return true;
}
Block UnSerializeBlock(const vector<uint8_t>& data) {
    Block block;
    if (!UnSerializeBlock(data,block)) throw invalid_argument("Invalid block length");
    return block;
}
vector<uint8_t> SerializeBlockALL(Block& block) {
    block.txNum=block.txs.size();
    auto header=SerializeBlockHeader(block);
    crypto_generichash(block.hash.data(),32,header.data(),header.size(),nullptr,0);
    vector<uint8_t> data(112+block.txNum*176);
    memcpy(data.data(),header.data(),80);
    memcpy(data.data()+80,block.hash.data(),32);
    if (block.txNum) memcpy(data.data()+112,block.txs.data(),block.txNum*176);
    AppendEvmPayloads(data,block.evm);
    if (block.vdf) {
        const auto extension=chain::vdf_consensus::Encode(*block.vdf);
        data.insert(data.end(),extension.begin(),extension.end());
    }
    return data;
}

// ------------------------------------------------区块生成和验证------------------------------------------------
vector<uint8_t> GenerateBlock() {
    auto start=GetSteadyTime();
    Block block;
    vector<pair<array<uint8_t,32>,array<uint8_t,176>>> selected;
    unordered_map<array<uint8_t,32>,vector<uint8_t>,GetMapHash> payloads;
    size_t blockBytes=120;
    uint64_t gasBudget=0;
    {
        shared_lock commitLock(dbCommitMutex);
        auto height=DBReadBlockHeight();
        if (height==UINT64_MAX) throw runtime_error("Block height overflow");
        block.height=height+1;
        block.previousHash=DBReadCurrentBlock();
        if (chain::vdf_consensus::config.enabled) {
            chain::vdf_consensus::Extension extension;
            if (!prepareVdfBlock||!signVdfBlock||!prepareVdfBlock(block.height,block.previousHash,extension)) return {};
            const auto extensionBytes=chain::vdf_consensus::Encode(extension).size();
            if (extensionBytes>maxBlockBytes-blockBytes) return {};
            blockBytes+=extensionBytes;
            block.vdf=std::move(extension);
        }
        lock_guard lock(txpoolMutex);
        selected.reserve(min(maxBlockTx,txpool.size()));
        vector<pair<array<uint8_t,32>,uint64_t>> dropped;
        struct ReadyUser {
            array<uint8_t,32> key; User available;
            map<uint64_t,array<uint8_t,32>>::const_iterator next,end;
        };
        vector<ReadyUser> ready;
        ready.reserve(txUserPool.size());
        for (const auto& [key,entry]:txUserPool) {
            auto user=GetUser(users,key); auto next=entry.txs.upper_bound(user.nonce);
            if (next!=entry.txs.end()) ready.push_back({key,user,next,entry.txs.end()});
        }
        sort(ready.begin(),ready.end(),[](const auto& a,const auto& b) { return a.key<b.key; });
        // 公钥顺序固定，每轮每账户取一笔，连续序号在块满之前公平推进。
        while (!ready.empty()&&selected.size()<maxBlockTx) {
            for (auto& item:ready) {
                if (selected.size()==maxBlockTx) break;
                auto& available=item.available; const auto& key=item.key;
                const auto& tx=txpool.at(item.next->second);
                auto amount=ReadU64(tx.data()+64),nonce=ReadU64(tx.data()+72);
                auto evm=evmPool.find(item.next->second);
                bool contract=evm!=evmPool.end();
                auto extra=contract?evm->second.size()+8:0;
                auto gas=contract?ReadU64(evm->second.data()+5):0;
                if (blockBytes+176+extra>maxBlockBytes||gas>maxBlockGas-gasBudget) { item.next=item.end; continue; }
                if (!(contract?CheckEvmUserTx(available,tx,evm->second):CheckUserTx(available,amount,nonce))) {
                    if (available.nonce<UINT64_MAX&&nonce==available.nonce+1) dropped.emplace_back(key,nonce);
                    item.next=item.end; continue;
                }
                available.nonce=nonce;
                available.balance-=baseFee;
                if (contract||memcmp(tx.data(),tx.data()+32,32)!=0) available.balance-=amount;
                if (contract) { available.balance-=gas; payloads.emplace(item.next->second,evm->second); }
                gasBudget+=gas; blockBytes+=176+extra;
                selected.emplace_back(item.next->second,tx); ++item.next;
            }
            erase_if(ready,[](const auto& item) { return item.next==item.end; });
        }
        for (const auto& [key,nonce]:dropped) DropUserPoolFrom(key,nonce);
    }
    if (selected.empty()&&!block.vdf) return {};
    // 先按序号、再按发送者排序，保证每个账户的交易严格依次执行。
    sort(selected.begin(),selected.end(),[](const auto& a,const auto& b){
        auto left=ReadU64(a.second.data()+72),right=ReadU64(b.second.data()+72);
        if (left!=right) return left<right;
        return lexicographical_compare(a.second.begin(),a.second.begin()+32,b.second.begin(),b.second.begin()+32);
    });
    vector<array<uint8_t,32>> hashes;
    hashes.reserve(selected.size());
    block.txs.reserve(selected.size());
    for (const auto& [hash,tx]:selected) {
        if (auto found=payloads.find(hash);found!=payloads.end()) block.evm.emplace(block.txs.size(),std::move(found->second));
        hashes.push_back(hash); block.txs.push_back(tx);
    }
    // 提议时不删除交易；写库成功后再移除。
    block.merkleRoot=MerkleCompute(hashes);
    if (block.vdf) {
        block.merkleRoot=chain::vdf_consensus::MerkleRoot(block.merkleRoot,*block.vdf);
        block.txNum=block.txs.size();
        const auto header=SerializeBlockHeader(block);
        crypto_generichash(block.hash.data(),block.hash.size(),header.data(),header.size(),nullptr,0);
        if (!signVdfBlock(block.hash,block.vdf->signature)||
            !chain::vdf_consensus::VerifySignature(*block.vdf,block.hash)) return {};
    }
    auto data=SerializeBlockALL(block);
    blockBuildNs+=GetSteadyTime()-start;
    return data;
}
bool PrepareBlockVerification(const vector<uint8_t>& data,Block& block,vector<bool>& verified,
        shared_ptr<chain::work_consensus::Delta>& delta) {
    if (!UnSerializeBlock(data,block)) return false;
    auto header=SerializeBlockHeader(block);
    array<uint8_t,32> hash;
    crypto_generichash(hash.data(),32,header.data(),header.size(),nullptr,0);
    if (hash!=block.hash) return false;
    if (block.height==1) {
        if (block.vdf) return false;
    } else {
        if (chain::vdf_consensus::config.enabled!=block.vdf.has_value()) return false;
        if (block.vdf&&!chain::vdf_consensus::VerifySignature(*block.vdf,block.hash)) return false;
    }
    vector<array<uint8_t,32>> hashes;
    hashes.reserve(block.txNum);
    unordered_set<array<uint8_t,32>,GetMapHash> unique;
    unique.reserve(block.txNum);
    verified.assign(block.txNum,false);
    {
        lock_guard lock(txpoolMutex);
        for (size_t i=0;i<block.txNum;i++) {
            const auto& tx=block.txs[i];
            auto txHash=GetTransactionHash(tx);
            auto found=txpool.find(txHash);
            // 只复用字节完全一致的已验证交易。
            verified[i]=found!=txpool.end()&&found->second==tx;
            if (block.evm.count(i)) verified[i]=verified[i]&&evmPool.count(txHash)&&evmPool.at(txHash)==block.evm.at(i);
            else verified[i]=verified[i]&&!evmPool.count(txHash);
        }
    }
    for (size_t i=0;i<block.txNum;i++) {
        const auto& tx=block.txs[i];
        auto txHash=GetTransactionHash(tx);
        if (!unique.insert(txHash).second) return false;
        hashes.push_back(txHash);
    }
    if (block.height==0||(block.txNum==0&&block.height!=1&&!block.vdf)) return false;
    if (block.height==1) {
        if (block.txNum||block.previousHash!=array<uint8_t,32>{}||block.merkleRoot!=genesisRoot) return false;
    } else {
        auto expectedRoot=MerkleCompute(hashes);
        if (block.vdf) expectedRoot=chain::vdf_consensus::MerkleRoot(expectedRoot,*block.vdf);
        if (expectedRoot!=block.merkleRoot) return false;
    }
    if (block.vdf && chain::vdf_consensus::config.workElection) {
        delta=make_shared<chain::work_consensus::Delta>();
        if (!block.vdf->work || !chain::work_consensus::DecodeDelta(*block.vdf->work,*delta)) return false;
        uint64_t round;
        try {round=chain::work_consensus::FixedEpoch(block.height,block.vdf->slot,chain::vdf_consensus::config);}
        catch(const invalid_argument&) {return false;}
        const auto version=chain::work_consensus::ElectionVersion(chain::vdf_consensus::config,round);
        const auto delay=version>=3?2ULL:1ULL;
        if (round>UINT64_MAX-delay||delta->version!=version) return false;
        for (const auto& ticket:delta->tickets) {
            if (ticket.context.chainId!=genesisRoot || ticket.context.targetEpoch!=round+delay ||
                ticket.context.matureRounds!=(round?round-1:0)) return false;
        }
        if (!chain::work_consensus::CheckDeltaProofShape(*delta,chain::vdf_consensus::config)) return false;
        // ProcessBlock runs this before acquiring dbCommitMutex. Advance later
        // checks the ticket context and every anchor against the actual branch.
    }
    return true;
}
chain::PendingSuccessors pendingSuccessors;
// Used only after block encoding, header hash and Merkle root checks. It reads
// the published parent, never the mutable account state or a database lock.
bool PublishedBlockProducerMatches(const Block& block,const ChainHead& head) {
    namespace vdf=chain::vdf_consensus;
    if(!block.vdf||!head.producers||head.height==UINT64_MAX||block.height!=head.height+1||
        block.previousHash!=head.hash||!vdf::VerifySignature(*block.vdf,block.hash))return false;
    const auto& extension=*block.vdf;
    if(extension.slot<vdf::MinimumSlot(block.height))return false;
    const auto now=vdf::CurrentSlot();
    if(extension.slot>now&&extension.slot-now>vdf::config.futureSlots)return false;
    if(vdf::config.workElection) {
        if(!extension.work||!extension.turn||extension.producerProof||!extension.candidates.empty())return false;
        const auto schedule=PublishedWorkSchedule(head,extension.slot);
        return schedule&&schedule->producer==extension.producer&&schedule->turn==*extension.turn;
    }
    const auto& view=*head.producers;
    const bool sameEpoch=head.height>=2&&vdf::Epoch(head.height)==vdf::Epoch(block.height);
    optional<chain::vdf_election::Context> next;
    if(vdf::Epoch(block.height))next=view.nextContext;
    return vdf::VerifyRules(extension,view.parentSlot,view.candidates,view.active,view.context,next,
        vdf::MinimumSlot(block.height),vdf::config,view.parentTurn,sameEpoch);
}
shared_ptr<chain::PendingSuccessors::Reservation> TrackPendingSuccessor(const Block& block) {
    if(!chain::vdf_consensus::config.workElection||!block.vdf||!block.vdf->turn||
        block.vdf->slot>chain::vdf_consensus::CurrentSlot())return {};
    const auto head=ReadChainHead();
    if(!PublishedBlockProducerMatches(block,head))return {};
    return pendingSuccessors.Track(head.version,head.hash);
}
bool VerifyBlock(const vector<uint8_t>& data,Block* result=nullptr) {
    const auto start=GetSteadyTime();
    Block block; vector<bool> verified; shared_ptr<chain::work_consensus::Delta> delta;
    if (!PrepareBlockVerification(data,block,verified,delta)||!VerifyBlockTransactions(block,verified)) return false;
    if (delta&&!chain::work_consensus::VerifyDeltaProofs(*delta,chain::vdf_consensus::config)) return false;
    if (result) *result=std::move(block);
    blockVerifyNs+=GetSteadyTime()-start;
    return true;
}

// Construction is restricted to successful verification. Chain/account checks
// still run against the current parent when the result reaches the coordinator.
class VerifiedBlock {
    Block block;
    vector<uint8_t> data;
    shared_ptr<chain::PendingSuccessors::Reservation> successor;
    VerifiedBlock(Block parsed,vector<uint8_t> bytes,shared_ptr<chain::PendingSuccessors::Reservation> waiting={}):
        block(std::move(parsed)),data(std::move(bytes)),successor(std::move(waiting)) {}
    friend bool ProcessBlock(vector<uint8_t>,bool*,bool*,uint64_t);
    friend bool ProcessVerifiedBlock(unique_ptr<VerifiedBlock>,bool*,bool,uint64_t);
    friend void VerifyBlockAsync(vector<uint8_t>,function<void(unique_ptr<VerifiedBlock>,exception_ptr)>);
public:
    ~VerifiedBlock(){if(successor){successor.reset();WakeMainLoop();}}
};

void VerifyBlockAsync(vector<uint8_t> data,function<void(unique_ptr<VerifiedBlock>,exception_ptr)> complete) {
    struct Pending {
        vector<uint8_t> data;
        Block block;
        vector<size_t> cold;
        shared_ptr<chain::work_consensus::Delta> delta;
        shared_ptr<chain::PendingSuccessors::Reservation> successor;
        function<void(unique_ptr<VerifiedBlock>,exception_ptr)> complete;
        uint64_t started=GetSteadyTime(),signaturesStarted=0;
        atomic<bool> finished{false};
    };
    auto pending=make_shared<Pending>(); pending->data=std::move(data); pending->complete=std::move(complete);
    auto finish=[pending](bool valid,exception_ptr error={}) {
        if (pending->finished.exchange(true)) return;
        unique_ptr<VerifiedBlock> result;
        try {if (valid&&!error) {
            result.reset(new VerifiedBlock(std::move(pending->block),std::move(pending->data),std::move(pending->successor)));
            blockVerifyNs+=GetSteadyTime()-pending->started;
        }}catch(...){error=current_exception();}
        if(pending->successor){pending->successor.reset();WakeMainLoop();}
        pending->complete(std::move(result),error);
    };
    try {
        vector<bool> verified;
        if (!PrepareBlockVerification(pending->data,pending->block,verified,pending->delta)) { finish(false); return; }
        pending->successor=TrackPendingSuccessor(pending->block);
        for(size_t i=0;i<verified.size();++i) if(!verified[i])pending->cold.push_back(i);
        const auto parts=(pending->cold.size()+63)/64;
        if(parts>1)parallelSignatureBlocks++;
        pending->signaturesStarted=GetSteadyTime();
        chain::compute::GetPool().Submit(parts,[pending](size_t part) {
            const auto& block=pending->block;
            for(size_t j=part*64;j<min((part+1)*64,pending->cold.size());++j) {
                const auto i=pending->cold[j];const auto input=block.evm.find(i);
                if(!VerifyTransaction(block.txs[i],input==block.evm.end()?span<const uint8_t>{}:span<const uint8_t>{input->second}))return false;
            }
            return true;
        },[pending,finish](bool valid,exception_ptr error) {
            if(!pending->cold.empty())coldSignatureNs+=GetSteadyTime()-pending->signaturesStarted;
            if(!valid||error){finish(false,error);return;}
            try {
                if(pending->delta)chain::work_consensus::VerifyDeltaProofsAsync(pending->delta,chain::vdf_consensus::config,
                    [finish](bool ok){finish(ok);});
                else finish(true);
            } catch (...) {finish(false,current_exception());}
        },chain::compute::Priority::Block);
    } catch (...) {finish(false,current_exception());}
}
void GenerateGenesisBlock() {
    lock_guard commitLock(dbCommitMutex);
    auto height=DBReadBlockHeight();
    if (height!=0) {
        Block genesis;
        if (!UnSerializeBlock(DBReadBlockByHeight("1"),genesis)||genesis.height!=1||genesis.merkleRoot!=genesisRoot||!VerifyBlock(DBReadBlockByHeight("1"))) throw runtime_error("Genesis state does not match database");
        auto hash=DBReadCurrentBlock();
        auto data=DBReadBlockByHash(hash);
        Block current;
        if (!UnSerializeBlock(data,current)||!VerifyBlock(data)||current.hash!=hash||current.height!=height||DBReadBlockByHeight(to_string(height))!=data) throw runtime_error("Invalid existing chain head");
        lock_guard lock(blockBufferLock);
        if (height==UINT64_MAX) throw runtime_error("Block height overflow");
        epoch=height+1;
        spdlog::info("Existing chain restored. Height:{}",height);
        return;
    }
    if (DBReadCurrentBlock()!=array<uint8_t,32>{}) throw runtime_error("Incomplete chain metadata");
    Block block;
    block.height=1;
    block.merkleRoot=genesisRoot;
    auto data=SerializeBlockALL(block);
    rocksdb::WriteBatch batch;
    DBAddBlock(batch,block.hash,data);
    batch.Put("CurrentBlock",rocksdb::Slice(reinterpret_cast<const char*>(block.hash.data()),32));
    batch.Put("BlockHeight","1");
    batch.Put("SchemaVersion","7");
    batch.Put("ChainTx","0");
    batch.Put(DBHashKey("score/",block.hash),"0");
    batch.Put("GenesisConfig",GetGenesisConfig().dump());
    if (testFunding.enabled) batch.Put("TestFundingConfig",testFunding.canonical.dump());
    batch.Put("UserBurned","0");
    for (const auto& [key,user]:genesisUsers) DBAddUser(batch,key,user);
    DBWriteBatch(batch);
    InvalidateExecutionCache();
    users.clear();
    users.reserve(genesisUsers.size());
    for (const auto& [key,user]:genesisUsers) users.emplace(key,user);
    PublishPoolUsers();
    PublishChainHead();
    dbLegacyKeys=false;
    {
        lock_guard lock(blockBufferLock);
        epoch=2;
    }
    spdlog::info("Genesis Block Generated. Height:1");
}
// 维护三个高度的候选窗口，按交易数量和哈希比较。
bool QueueForkBlock(Block block,vector<uint8_t> data,bool notify);
bool HasForkBlock(const array<uint8_t,32>& hash,const vector<uint8_t>& data);
// This check depends on the current clock and belongs at network admission.
// Generic VerifyBlock also validates saved blocks during database startup.
bool CheckReceivedBlockTime(const Block& block) {
    if (!chain::vdf_consensus::config.enabled) return true;
    if (!block.vdf) return false;
    try {
        const auto slot=block.vdf->slot;
        if (slot<chain::vdf_consensus::MinimumSlot(block.height)) return false;
        const auto now=chain::vdf_consensus::CurrentSlot();
        return slot<=now||slot-now<=chain::vdf_consensus::config.futureSlots;
    } catch (const exception&) {
        return false;
    }
}
bool FutureRotationBlock(const Block& block) {
    return chain::vdf_consensus::config.enabled&&chain::vdf_consensus::config.producerRotation&&
        block.vdf&&block.vdf->slot>chain::vdf_consensus::CurrentSlot();
}
bool NewReceivedBlock(const vector<uint8_t>& data) {
    if (data.size()<112) return false;
    auto height=ReadU64(data.data()+64);
    auto current=ReadChainHead().height;
    // A successor can be authenticated while the previous block is writing.
    // Historical equality checks still use the committed database view.
    if(height<=current) {
        DBReadSnapshot snapshot(*db);
        current=DBReadBlockHeight(&snapshot);
        if (height>=2&&height<=current&&current-height<=256&&DBReadBlockByHeight(to_string(height),&snapshot)==data) {
            duplicateBlocks++; return false;
        }
    }
    if (height<2||height>current+256||current>height+256) return false;
    {
        lock_guard lock(blockBufferLock);
        if (height>=epoch&&height-epoch<3&&BlockBuffer[height-epoch].second==data) { duplicateBlocks++; return false; }
    }
    array<uint8_t,32> hash;memcpy(hash.data(),data.data()+80,32);
    if (HasForkBlock(hash,data)) { duplicateBlocks++; return false; }
    return true;
}
bool ProcessVerifiedBlock(unique_ptr<VerifiedBlock> checkedBlock,bool* relayReady,bool batch,uint64_t source) {
    if(relayReady)*relayReady=false;
    auto& data=checkedBlock->data;auto& block=checkedBlock->block;
    if(!NewReceivedBlock(data))return false;
    const auto height=block.height;
    const auto published=ReadChainHead();
    const auto current=published.height;const auto head=published.hash;
    if (!CheckReceivedBlockTime(block)) return false;
    if(batch)return QueueForkBlock(std::move(block),std::move(data),false);
    // Keep tolerated future blocks in the bounded fork cache. They must not
    // replace a current-slot candidate or be committed before their own slot.
    if (FutureRotationBlock(block)) return QueueForkBlock(std::move(block),std::move(data),true);
    if (height!=current+1||block.previousHash!=head) {
        return QueueForkBlock(std::move(block),std::move(data),true);
    }
    vector<uint8_t> rankedWinner;
    {
        lock_guard lock(blockBufferLock);
        if (height>=epoch&&height-epoch<3) {
            const auto& slot=BlockBuffer[height-epoch];
            if (!slot.second.empty()&&slot.first.height==height&&slot.first.previousHash==block.previousHash&&
                (block.txNum<slot.first.txNum||(block.txNum==slot.first.txNum&&block.hash>=slot.first.hash))) rankedWinner=slot.second;
        }
    }
    if (rankedWinner.empty()&&relayBeforeExecution) relayBeforeExecution(data,block,source);
    bool fullyChecked=false;
    auto checked=DBPrepareBlockUsers(data,rankedWinner.empty()?nullptr:&rankedWinner,&fullyChecked);
    if (checked==CandidateCheckResult::Invalid) { invalidUserBlocks++; return false; }
    if (checked==CandidateCheckResult::Superseded) return false;
    {
        lock_guard lock(blockBufferLock);
        if (height<epoch||height-epoch>=3) return false;
        auto& slot=BlockBuffer[height-epoch];
        if (!slot.second.empty()&&(block.txNum<slot.first.txNum||(block.txNum==slot.first.txNum&&block.hash>=slot.first.hash))) return false;
        slot={std::move(block),std::move(data)};
        blockReady=!BlockBuffer[0].second.empty();
    }
    // Future blocks can be cached before their parent state exists. Only relay
    // here after signatures, producer rules and account execution all passed.
    if (relayReady) *relayReady=fullyChecked;
    WakeMainLoop();
    return true;
}
bool ProcessBlock(vector<uint8_t> data,bool* relayReady=nullptr,bool* invalidEncoding=nullptr,uint64_t source=0) {
    if(relayReady)*relayReady=false;
    if(invalidEncoding)*invalidEncoding=false;
    if(!NewReceivedBlock(data))return false;
    Block block;
    if(!VerifyBlock(data,&block)){if(invalidEncoding)*invalidEncoding=true;return false;}
    return ProcessVerifiedBlock(unique_ptr<VerifiedBlock>(new VerifiedBlock(std::move(block),std::move(data))),relayReady,false,source);
}

bool CommitBlock(const Block& block,const vector<uint8_t>& data) {
    auto start=GetSteadyTime();
    if (!DBCommitBlock(block.hash,data)) return false;
    blockCommitNs+=GetSteadyTime()-start;
    {
        shared_lock commitLock(dbCommitMutex);
        lock_guard lock(txpoolMutex);
        unordered_set<array<uint8_t,32>,GetMapHash> senders;
        for (const auto& tx:block.txs) { array<uint8_t,32> key; memcpy(key.data(),tx.data(),32); senders.insert(key); }
        for (const auto& key:senders) PruneUserPool(key,GetUser(users,key).nonce);
    }
    {
        lock_guard lock(blockBufferLock);
        if (epoch==block.height) {
            BlockBuffer[0]=std::move(BlockBuffer[1]);
            BlockBuffer[1]=std::move(BlockBuffer[2]);
            BlockBuffer[2]={};
            epoch=block.height+1;
        }
        blockReady=!BlockBuffer[0].second.empty();
    }
    committedTx+=block.txNum;
    blockCount++;
    lastCommitTime=GetSteadyTime();
    return true;
}
#include "Fork.h"
#endif
