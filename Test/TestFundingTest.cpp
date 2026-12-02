#include <filesystem>
#include <iostream>
#include "../Network/Server.h"
using namespace std;
int checks=0;
void Require(bool value,const string& name) { if (!value) throw runtime_error(name); ++checks; }
template<class F> void Throws(F f,const string& name) { bool caught=false;try {f();}catch(const exception&){caught=true;}Require(caught,name); }
pair<Block,vector<uint8_t>> Make(uint64_t height,const array<uint8_t,32>& parent,vector<array<uint8_t,176>> txs={}) {
    Block b;b.height=height;b.previousHash=parent;b.txs=std::move(txs);
    vector<array<uint8_t,32>> hashes;for(const auto& tx:b.txs)hashes.push_back(GetTransactionHash(tx));
    b.merkleRoot=MerkleCompute(hashes);auto bytes=SerializeBlockALL(b);return {b,std::move(bytes)};
}
void Commit(const pair<Block,vector<uint8_t>>& b) {
    Require(ProcessBlock(b.second),"candidate accepted");
    Require(CommitBlock(b.first,b.second),"block committed");
}
int main(int argc,char** argv) {
    try {
        if(sodium_init()<0)return 1;
        spdlog::set_level(spdlog::level::off);
        auto old=GenerateWallet(),wallet=GenerateWallet(),other=GenerateWallet();
        const auto genesis=nlohmann::json{{"base_fee",0},{"accounts",nlohmann::json::array({
            {{"public_key",U32ToHex(old.public_key)},{"balance",1000}}})}};
        SetGenesisUsers(genesis);const auto rootHash=genesisRoot;
        auto root=filesystem::path(argc>1?argv[1]:"test-funding-data")/to_string(GetSteadyTime());
        filesystem::create_directories(root);
        auto path=(root/"old-chain").string();InitDB(path);GenerateGenesisBlock();
        auto history=Make(2,DBReadCurrentBlock(),{GenerateTx(old.public_key,old.public_key,1,1,old)});Commit(history);
        const auto originalHead=DBReadCurrentBlock();db.reset();
        nlohmann::json config={{"enabled",true},{"chain_id",U32ToHex(rootHash)},
            {"start_height",3},{"interval_blocks",2},{"amount",100},
            {"accounts",nlohmann::json::array({U32ToHex(wallet.public_key)})}};
        InitDB(path,true,config);GenerateGenesisBlock();
        Require(genesisRoot==rootHash&&DBReadCurrentBlock()==originalHead,"upgrade preserves old genesis and block hashes");
        Require(NetworkChainId()!=rootHash,"test rule has a separate peer configuration hash");
        Require(GetUser(users,wallet.public_key)==User{},"no credit before activation");
        auto tx=GenerateTx(wallet.public_key,other.public_key,7,1,wallet);
        Require(!ProcessBlock(Make(3,originalHead,{tx}).second),"cannot spend a grant in its issuing block");
        auto grant=Make(3,originalHead,{GenerateTx(old.public_key,old.public_key,1,2,old)});Commit(grant);
        Require(GetUser(users,wallet.public_key)==User{100,0},"first deterministic credit");
        Require(GetUser(poolUsers,wallet.public_key)==User{100,0},"admission sees committed credit");
        Require(TestFundingIssued(3)==100&&UserSupplyAtHeight(3)==1100,"issued supply included");
        Require(!DBCommitBlock(grant.first.hash,grant.second),"duplicate block cannot pay twice");
        Commit(Make(4,DBReadCurrentBlock(),{tx}));
        Require(GetUser(users,wallet.public_key)==User{93,1}&&GetUser(users,other.public_key)==User{7,0},"new wallet signs normal transfer");
        auto parent=DBReadCurrentBlock();
        auto tx2=GenerateTx(wallet.public_key,other.public_key,3,2,wallet);
        auto tx3=GenerateTx(wallet.public_key,other.public_key,4,3,wallet);
        auto shortBlock=Make(5,parent,{tx2}),longBlock=Make(5,parent,{tx2,tx3});
        auto prefixHits=executionPrefixHits.load();
        Require(ProcessBlock(shortBlock.second)&&ProcessBlock(longBlock.second),"competing grant-height candidates execute");
        Require(executionPrefixHits.load()==prefixHits,"grant does not leak through transaction-prefix reuse");
        Require(CommitBlock(longBlock.first,longBlock.second),"cached candidate commits once");
        Require(GetUser(users,wallet.public_key)==User{186,3},"exactly one second grant");
        auto replacementTx=GenerateTx(wallet.public_key,other.public_key,1,2,wallet);
        auto replacement=Make(5,parent,{replacementTx});
        auto child=Make(6,replacement.first.hash,{GenerateTx(wallet.public_key,other.public_key,1,3,wallet),
            GenerateTx(wallet.public_key,other.public_key,1,4,wallet)});
        QueueForkBlock(replacement.first,replacement.second,false);
        pair<Block,vector<uint8_t>> fork=child;vector<vector<uint8_t>> detached;
        Require(AdoptFork(fork,detached)==1,"branch crossing credit height adopted");
        Require(GetUser(users,wallet.public_key)==User{190,4},"reorg rolls back credit before replaying it once");
        uint64_t total=0;for(const auto& [key,user]:users)total+=user.balance;
        Require(total==UserSupplyAtHeight(6),"supply after branch replacement");
        auto before=users;db.reset();InitDB(path);GenerateGenesisBlock();
        Require(testFunding.enabled&&users==before,"restart restores rule and credited accounts");
        Require(genesisRoot==rootHash,"VDF chain ID unchanged after restart");
        db.reset();auto different=config;different["amount"]=101;
        Throws([&]{InitDB(path,true,different);},"restart rejects different payment amount");db.reset();
        Throws([&]{InitDB(path,true,nlohmann::json{{"enabled",false}});},"restart rejects disabling an activated rule");db.reset();
        SetGenesisUsers(genesis);InitDB((root/"disabled").string());GenerateGenesisBlock();
        Require(!testFunding.enabled&&NetworkChainId()==rootHash,"default-off preserves ordinary chain identity");
        Commit(Make(2,DBReadCurrentBlock(),{GenerateTx(old.public_key,old.public_key,1,1,old)}));
        Commit(Make(3,DBReadCurrentBlock(),{GenerateTx(old.public_key,old.public_key,1,2,old)}));
        Require(GetUser(users,wallet.public_key)==User{},"disabled rule creates no balance");db.reset();
        Throws([&]{InitDB((root/"disabled").string(),true,config);},"cannot enable retroactive funding");db.reset();
        auto duplicate=config;duplicate["accounts"].push_back(U32ToHex(wallet.public_key));
        Throws([&]{SetTestFunding(duplicate);},"duplicate accounts rejected");
        auto overflow=config;overflow["amount"]=UINT64_MAX;
        Throws([&]{SetTestFunding(overflow);},"total supply overflow rejected");
        auto wrong=config;wrong["chain_id"]=string(64,'0');
        Throws([&]{SetTestFunding(wrong);},"wrong chain rejected");
        SetTestFunding(config);
        Throws([&]{(void)UserSupplyAtHeight(UINT64_MAX);},"cumulative issuance overflow rejected");
        SetTestFunding(nullptr);
        cout<<"PASS "<<checks<<" test funding checks\n";return 0;
    }catch(const exception& e){cerr<<e.what()<<'\n';return 1;}
}
