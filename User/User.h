#ifndef CHAIN_USER_H
#define CHAIN_USER_H
#include <fstream>
#include <filesystem>
#include "../Tool/Path.h"
#include <map>
#include <set>
#include <algorithm>
#include <vector>
#include <span>
#include <unordered_map>
#include <nlohmann/json.hpp>
#include <sodium.h>
#include "../Tool/Tool.h"
#include "../Consensus/VdfRules.h"
using namespace std;

struct User {
    uint64_t balance=0;
    uint64_t nonce=0;
    bool operator==(const User&) const = default;
};
using UserMap=unordered_map<array<uint8_t,32>,User,GetMapHash>;
map<array<uint8_t,32>,User> genesisUsers;
uint64_t baseFee=0,genesisSupply=0;
array<uint8_t,32> genesisRoot{};
bool genesisConfigured=false;

uint64_t ReadUserNumber(const nlohmann::json& value) {
    if (value.is_number_unsigned()) return value.get<uint64_t>();
    if (value.is_number_integer()&&value.get<int64_t>()>=0) return uint64_t(value.get<int64_t>());
    throw invalid_argument("Expected a nonnegative 64-bit integer");
}
nlohmann::json GetGenesisConfig() {
    auto accounts=nlohmann::json::array();
    for (const auto& [key,user]:genesisUsers) accounts.push_back({{"public_key",U32ToHex(key)},{"balance",user.balance}});
    nlohmann::json result={{"base_fee",baseFee},{"accounts",accounts}};
    const auto& vdf=chain::vdf_consensus::config;
    if (vdf.enabled) result["vdf"]={{"enabled",true},{"epoch_blocks",vdf.epochBlocks},{"iterations",vdf.iterations},
        {"slot_ms",vdf.slotMs},{"start_time_ms",vdf.startTimeMs},{"fallback_slots",vdf.fallbackSlots},
        {"future_slots",vdf.futureSlots},{"producers",5}};
    if (vdf.enabled&&vdf.producerRotation) result["vdf"]["producer_rotation"]=true;
    if (vdf.enabled&&vdf.consecutiveBlocks) {
        result["vdf"]["consecutive_blocks"]=vdf.consecutiveBlocks;
        result["vdf"]["producer_timeout_slots"]=vdf.producerTimeoutSlots;
    }
    if (vdf.workElection) {
        auto& settings=result["vdf"];
        settings["work_election"]=true;
        if (vdf.workProofVersion!=1) settings["work_proof_version"]=vdf.workProofVersion;
        settings["work_iterations"]=vdf.workIterations;
        settings["work_groups"]=vdf.workGroups;
        settings["work_group_size"]=vdf.workGroupSize;
        settings["commit_start_slot"]=vdf.commitStartSlot;
        settings["commit_end_slot"]=vdf.commitEndSlot;
        settings["reveal_end_slot"]=vdf.revealEndSlot;
        settings["ticket_end_slot"]=vdf.ticketEndSlot;
        settings["proof_end_slot"]=vdf.proofEndSlot;
        if (vdf.workElectionVersion!=1) {
            settings["work_election_version"]=vdf.workElectionVersion;
            settings["first_proof_end_slot"]=vdf.firstProofEndSlot;
            settings["second_ticket_end_slot"]=vdf.secondTicketEndSlot;
            settings["first_ticket_percent"]=vdf.firstTicketPercent;
            settings["second_ticket_percent"]=vdf.secondTicketPercent;
        }
        settings["bootstrap_producers"]=nlohmann::json::array();
        for (const auto& key:vdf.bootstrapProducers) settings["bootstrap_producers"].push_back(U32ToHex(key));
    }
    return result;
}
void SetGenesisUsers(const nlohmann::json& config) {
    if (!config.is_object()||!config.contains("accounts")||!config["accounts"].is_array()) throw invalid_argument("Genesis requires an accounts array");
    if (config["accounts"].size()>1000000) throw invalid_argument("Too many genesis accounts");
    map<array<uint8_t,32>,User> parsed;
    uint64_t supply=0;
    auto fee=config.contains("base_fee")?ReadUserNumber(config["base_fee"]):0;
    chain::vdf_consensus::Config vdf;
    if (config.contains("vdf")) {
        const auto& settings=config.at("vdf");
        if (!settings.is_object()) throw invalid_argument("Genesis vdf must be an object");
        for (const auto& [name,value]:settings.items()) {
            if (name!="enabled"&&name!="epoch_blocks"&&name!="iterations"&&name!="slot_ms"&&name!="start_time_ms"&&
                name!="fallback_slots"&&name!="future_slots"&&name!="producers"&&name!="producer_rotation"&&
                name!="consecutive_blocks"&&name!="producer_timeout_slots"&&name!="work_election"&&
                name!="work_proof_version"&&name!="work_iterations"&&name!="work_groups"&&name!="work_group_size"&&
                name!="commit_start_slot"&&name!="commit_end_slot"&&name!="reveal_end_slot"&&
                name!="ticket_end_slot"&&name!="proof_end_slot"&&name!="bootstrap_producers"&&
                name!="work_election_version"&&name!="first_proof_end_slot"&&name!="second_ticket_end_slot"&&
                name!="first_ticket_percent"&&name!="second_ticket_percent")
                throw invalid_argument("Unknown genesis vdf parameter: "+name);
        }
        vdf.enabled=settings.value("enabled",true);
        if (settings.contains("producer_rotation")) {
            if (!settings.at("producer_rotation").is_boolean()) throw invalid_argument("VDF producer_rotation must be a boolean");
            vdf.producerRotation=settings.at("producer_rotation").get<bool>();
        }
        if (settings.contains("epoch_blocks")) vdf.epochBlocks=ReadUserNumber(settings.at("epoch_blocks"));
        if (settings.contains("iterations")) vdf.iterations=ReadUserNumber(settings.at("iterations"));
        if (settings.contains("slot_ms")) vdf.slotMs=ReadUserNumber(settings.at("slot_ms"));
        if (vdf.enabled&&!settings.contains("start_time_ms")) throw invalid_argument("VDF genesis requires start_time_ms");
        if (settings.contains("start_time_ms")) vdf.startTimeMs=ReadUserNumber(settings.at("start_time_ms"));
        if (settings.contains("fallback_slots")) vdf.fallbackSlots=ReadUserNumber(settings.at("fallback_slots"));
        if (settings.contains("future_slots")) vdf.futureSlots=ReadUserNumber(settings.at("future_slots"));
        if (settings.contains("consecutive_blocks")) vdf.consecutiveBlocks=ReadUserNumber(settings.at("consecutive_blocks"));
        if (settings.contains("producer_timeout_slots")) vdf.producerTimeoutSlots=ReadUserNumber(settings.at("producer_timeout_slots"));
        if (settings.contains("work_election")) {
            if (!settings.at("work_election").is_boolean()) throw invalid_argument("work_election must be a boolean");
            vdf.workElection=settings.at("work_election").get<bool>();
        }
        if (settings.contains("work_proof_version")) vdf.workProofVersion=ReadUserNumber(settings.at("work_proof_version"));
        if (settings.contains("work_iterations")) vdf.workIterations=ReadUserNumber(settings.at("work_iterations"));
        if (settings.contains("work_groups")) vdf.workGroups=ReadUserNumber(settings.at("work_groups"));
        if (settings.contains("work_group_size")) vdf.workGroupSize=ReadUserNumber(settings.at("work_group_size"));
        if (settings.contains("commit_start_slot")) vdf.commitStartSlot=ReadUserNumber(settings.at("commit_start_slot"));
        if (settings.contains("commit_end_slot")) vdf.commitEndSlot=ReadUserNumber(settings.at("commit_end_slot"));
        if (settings.contains("reveal_end_slot")) vdf.revealEndSlot=ReadUserNumber(settings.at("reveal_end_slot"));
        if (settings.contains("ticket_end_slot")) vdf.ticketEndSlot=ReadUserNumber(settings.at("ticket_end_slot"));
        if (settings.contains("proof_end_slot")) vdf.proofEndSlot=ReadUserNumber(settings.at("proof_end_slot"));
        if (settings.contains("work_election_version")) vdf.workElectionVersion=ReadUserNumber(settings.at("work_election_version"));
        if (settings.contains("first_proof_end_slot")) vdf.firstProofEndSlot=ReadUserNumber(settings.at("first_proof_end_slot"));
        if (settings.contains("second_ticket_end_slot")) vdf.secondTicketEndSlot=ReadUserNumber(settings.at("second_ticket_end_slot"));
        if (settings.contains("first_ticket_percent")) vdf.firstTicketPercent=ReadUserNumber(settings.at("first_ticket_percent"));
        if (settings.contains("second_ticket_percent")) vdf.secondTicketPercent=ReadUserNumber(settings.at("second_ticket_percent"));
        if (vdf.workElectionVersion<2&&(settings.contains("first_proof_end_slot")||
            settings.contains("second_ticket_end_slot")||settings.contains("first_ticket_percent")||
            settings.contains("second_ticket_percent")))
            throw invalid_argument("Two-stage election parameters require work_election_version 2 or 3");
        if (settings.contains("bootstrap_producers")) {
            const auto& keys=settings.at("bootstrap_producers");
            if (!keys.is_array()||keys.empty()||keys.size()>5) throw invalid_argument("bootstrap_producers requires 1..5 public keys");
            for (const auto& key:keys) vdf.bootstrapProducers.push_back(HexToU32(key.get<string>()));
        }
        if (!vdf.workElection) for (const auto& [name,value]:settings.items()) {
            if ((name.starts_with("work_")&&name!="work_election")||name=="bootstrap_producers"||
                name=="commit_start_slot"||name=="commit_end_slot"||name=="reveal_end_slot"||
                name=="ticket_end_slot"||name=="proof_end_slot"||name=="first_proof_end_slot"||
                name=="second_ticket_end_slot"||name=="first_ticket_percent"||name=="second_ticket_percent")
                throw invalid_argument("Work parameters require work_election");
        }
        if (settings.contains("producers")&&ReadUserNumber(settings.at("producers"))!=5) throw invalid_argument("VDF consensus selects at most five producers");
        chain::vdf_consensus::ValidateConfig(vdf);
        if (!vdf.enabled&&settings.size()!=1) throw invalid_argument("Disabled genesis vdf must omit its parameters");
    }
    for (const auto& item:config["accounts"]) {
        auto key=HexToU32(item.at("public_key").get<string>());
        auto balance=ReadUserNumber(item.at("balance"));
        if (UINT64_MAX-supply<balance) throw invalid_argument("Genesis supply overflow");
        if (!parsed.emplace(key,User{balance,0}).second) throw invalid_argument("Duplicate genesis account");
        supply+=balance;
    }
    genesisUsers=std::move(parsed);
    genesisSupply=supply;
    baseFee=fee;
    // 固定字节格式，排序后的账户分配和基础费共同绑定到创世块。
    crypto_generichash_state state;
    crypto_generichash_init(&state,nullptr,0,32);
    const string domain="Chain accounts v3";
    crypto_generichash_update(&state,reinterpret_cast<const uint8_t*>(domain.data()),domain.size());
    array<uint8_t,16> numbers;
    WriteU64(numbers.data(),baseFee);
    WriteU64(numbers.data()+8,genesisUsers.size());
    crypto_generichash_update(&state,numbers.data(),numbers.size());
    for (const auto& [key,user]:genesisUsers) {
        crypto_generichash_update(&state,key.data(),key.size());
        WriteU64(numbers.data(),user.balance);
        crypto_generichash_update(&state,numbers.data(),8);
    }
    if (vdf.enabled) {
        const string vdfDomain="Chain VDF consensus v1";
        const auto parameters=chain::vdf_consensus::EncodeConfig(vdf);
        crypto_generichash_update(&state,reinterpret_cast<const uint8_t*>(vdfDomain.data()),vdfDomain.size());
        crypto_generichash_update(&state,parameters.data(),parameters.size());
    }
    crypto_generichash_final(&state,genesisRoot.data(),32);
    chain::vdf_consensus::config=vdf;
    genesisConfigured=true;
}
void LoadGenesisUsers(const string& path) {
    ifstream input(Utf8Path(path));
    if (!input) throw runtime_error("Cannot open genesis configuration: "+path);
    nlohmann::json config;
    input>>config;
    SetGenesisUsers(config);
}
User GetUser(const UserMap& users,const array<uint8_t,32>& key) {
    auto found=users.find(key);
    return found==users.end()?User{}:found->second;
}
User GetUser(const UserMap& users,const UserMap& changed,const array<uint8_t,32>& key) {
    auto found=changed.find(key);
    return found==changed.end()?GetUser(users,key):found->second;
}
bool CheckUserTx(const User& user,uint64_t amount,uint64_t nonce,bool pending=false) {
    if (!amount||user.nonce==UINT64_MAX||nonce<=user.nonce) return false;
    if (pending) {
        if (nonce-user.nonce>4096) return false;
    } else if (nonce!=user.nonce+1) return false;
    return user.balance>=baseFee&&amount<=user.balance-baseFee;
}
// 调用方持有数据库提交锁；changed 只保存本次执行触及的账户。
bool ApplyUserTx(const UserMap& users,UserMap& changed,span<const uint8_t,176> tx) {
    array<uint8_t,32> sender,receiver;
    memcpy(sender.data(),tx.data(),32);
    memcpy(receiver.data(),tx.data()+32,32);
    auto amount=ReadU64(tx.data()+64),nonce=ReadU64(tx.data()+72);
    auto from=GetUser(users,changed,sender);
    if (!CheckUserTx(from,amount,nonce)) return false;
    if (sender==receiver) {
        from.balance-=baseFee;
        from.nonce=nonce;
        changed[sender]=from;
    } else {
        auto to=GetUser(users,changed,receiver);
        if (to.balance>UINT64_MAX-amount) return false;
        from.balance-=amount;
        from.balance-=baseFee;
        from.nonce=nonce;
        to.balance+=amount;
        changed[sender]=from;
        changed[receiver]=to;
    }
    return true;
}
#include "TestFunding.h"
#endif
