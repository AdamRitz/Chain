#ifndef CHAIN_TEST_FUNDING_H
#define CHAIN_TEST_FUNDING_H

// Fixed before node threads start. Existing genesis and VDF history stay intact.
struct TestFundingConfig {
    bool enabled=false;
    uint64_t startHeight=0,intervalBlocks=0,amount=0,perPayment=0;
    vector<array<uint8_t,32>> accounts;
    nlohmann::json canonical=nullptr;
    array<uint8_t,32> networkId{};
};
TestFundingConfig testFunding;

void SetTestFunding(const nlohmann::json& value) {
    TestFundingConfig next;
    if (value.is_null()) { testFunding=std::move(next); return; }
    if (!value.is_object()||!value.contains("enabled")||!value.at("enabled").is_boolean())
        throw invalid_argument("Test funding requires an enabled boolean");
    const set<string> allowed={"enabled","chain_id","start_height","interval_blocks","amount","accounts"};
    for (const auto& [name,item]:value.items()) {
        (void)item;
        if (!allowed.contains(name)) throw invalid_argument("Unknown test funding parameter: "+name);
    }
    if (!value.at("enabled").get<bool>()) {
        if (value.size()!=1) throw invalid_argument("Disabled test funding only accepts enabled=false");
        testFunding=std::move(next); return;
    }
    if (HexToU32(value.at("chain_id").get<string>())!=genesisRoot)
        throw invalid_argument("Test funding chain ID mismatch");
    next.startHeight=ReadUserNumber(value.at("start_height"));
    next.intervalBlocks=ReadUserNumber(value.at("interval_blocks"));
    next.amount=ReadUserNumber(value.at("amount"));
    if (next.startHeight<2||!next.intervalBlocks||!next.amount)
        throw invalid_argument("Test funding requires height >= 2 and positive interval/amount");
    const auto& accounts=value.at("accounts");
    if (!accounts.is_array()||accounts.empty()||accounts.size()>100000)
        throw invalid_argument("Test funding requires 1 to 100000 public keys");
    for (const auto& key:accounts) next.accounts.push_back(HexToU32(key.get<string>()));
    sort(next.accounts.begin(),next.accounts.end());
    if (adjacent_find(next.accounts.begin(),next.accounts.end())!=next.accounts.end())
        throw invalid_argument("Duplicate test funding account");
    if (next.accounts.size()>UINT64_MAX/next.amount)
        throw invalid_argument("Test funding amount overflow");
    next.perPayment=next.amount*next.accounts.size();
    if (next.perPayment>UINT64_MAX-genesisSupply)
        throw invalid_argument("Test funding supply overflow");
    auto keys=nlohmann::json::array();
    for (const auto& key:next.accounts) keys.push_back(U32ToHex(key));
    next.canonical={{"enabled",true},{"chain_id",U32ToHex(genesisRoot)},
        {"start_height",next.startHeight},{"interval_blocks",next.intervalBlocks},
        {"amount",next.amount},{"accounts",keys}};
    const string encoded="Chain/TestFunding/v1/"+next.canonical.dump();
    crypto_generichash(next.networkId.data(),next.networkId.size(),
        reinterpret_cast<const uint8_t*>(encoded.data()),encoded.size(),nullptr,0);
    next.enabled=true;
    testFunding=std::move(next);
}
#include "../Consensus/FixedSlotSchedule.h"
array<uint8_t,32> NetworkChainId() {
    const auto base=testFunding.enabled?testFunding.networkId:genesisRoot;
    const auto& schedule=chain::work_consensus::fixedSchedule;
    if(schedule.startEpoch==UINT64_MAX)return base;
    array<uint8_t,16> encoded{};
    chain::vdf_consensus::detail::Write64(encoded.data(),schedule.startEpoch);
    chain::vdf_consensus::detail::Write64(encoded.data()+8,schedule.startSlot);
    return chain::vdf_election::detail::Hash("Chain/FixedSlotNetwork/v1",{base,encoded});
}
bool TestFundingDue(uint64_t height) {
    return testFunding.enabled&&height>=testFunding.startHeight&&
        (height-testFunding.startHeight)%testFunding.intervalBlocks==0;
}
uint64_t TestFundingPayments(uint64_t height) {
    return !testFunding.enabled||height<testFunding.startHeight?0:
        (height-testFunding.startHeight)/testFunding.intervalBlocks+1;
}
uint64_t TestFundingIssued(uint64_t height) {
    auto payments=TestFundingPayments(height);
    if (payments&&payments>(UINT64_MAX-genesisSupply)/testFunding.perPayment)
        throw overflow_error("Test funding total supply overflow");
    return payments*testFunding.perPayment;
}
uint64_t UserSupplyAtHeight(uint64_t height) { return genesisSupply+TestFundingIssued(height); }
bool ApplyTestFunding(uint64_t height,const UserMap& base,UserMap& changed) {
    if (!TestFundingDue(height)) return true;
    (void)UserSupplyAtHeight(height);
    // Credit after this block's transactions; spend it from the next block.
    for (const auto& key:testFunding.accounts) {
        auto user=GetUser(base,changed,key);
        if (user.balance>UINT64_MAX-testFunding.amount) return false;
        user.balance+=testFunding.amount;
        changed[key]=user;
    }
    return true;
}
#endif
