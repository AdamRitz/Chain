#include "../Crypto/WorkComputePolicy.h"
#include "../Crypto/WorkElection.h"
#include <iostream>
#include <map>

namespace {
using namespace chain::work_election;
namespace Policy=chain::work_compute;
void Require(bool value,const char* message) {if (!value) throw std::runtime_error(message);}
template<class F> void Reject(F action,const char* message) {
    bool rejected=false;
    try {action();} catch (const std::invalid_argument&) {rejected=true;}
    Require(rejected,message);
}
Digest Anchor(std::uint64_t round) {
    Digest anchor{};anchor.back()=97;
    for (unsigned i=0;i<8;++i) anchor[i]=static_cast<std::uint8_t>(round>>(8*i));
    return anchor;
}
void Decisions() {
    for (const unsigned percent:{0,10,20,100}) {
        unsigned count=0;
        for (unsigned draw=0;draw<100;++draw) {
            const auto decision=Policy::ChooseGroup(123,percent,draw);
            const auto restored=Policy::DecodeDecision(Policy::EncodeDecision(decision),123);
            Require(restored.Compute()==decision.Compute(),"Saved decision changed after restart");
            count+=restored.Compute();
        }
        Require(count==percent,"Probability threshold changed");
    }
    constexpr std::uint64_t group=(std::uint64_t{1}<<55)+23;
    auto bytes=Policy::EncodeDecision(Policy::ChooseGroup(group,20,15));
    Require(Policy::DecodeDecision(bytes,group).Compute()&&!Policy::ChooseGroup(group,10,15).Compute(),
        "New percent changed the already saved group decision");
    Reject([&]{(void)Policy::ChooseGroup(0,101,0);},"Percent over 100 accepted");
    Reject([&]{(void)Policy::ChooseGroup(0,100,100);},"Nonuniform draw range accepted");
    Reject([&]{(void)Policy::DecodeDecision(bytes,group+1);},"Another group's decision reused");
    Reject([&]{(void)Policy::DecodeDecision(std::span(bytes).first(15),group);},"Truncated decision accepted");
    for (const unsigned offset:{0,4,5,6,7}) {
        auto invalid=bytes;invalid[offset]=255;
        Reject([&]{(void)Policy::DecodeDecision(invalid,group);},"Invalid decision accepted");
    }
}
void SparseTicket() {
    std::array<std::uint8_t,crypto_sign_SEEDBYTES> seed{};seed.fill(31);
    PublicKey publicKey{};SecretKey secretKey{};
    Require(crypto_sign_seed_keypair(publicKey.data(),secretKey.data(),seed.data())==0,"Key generation failed");
    Context context;context.chainId[0]=95;context.targetEpoch=82;context.anchor=Anchor(81);
    context.matureRounds=80;context.iterations=chain::vdf_election::kMinIterations;
    context.groups=3;context.groupSize=16;context.proofVersion=kGroupVersion;
    bool found=false;
    for (std::uint64_t attempt=0;attempt<1000;++attempt) {
        context.randomSeed=Anchor(attempt);
        const auto samples=SampleGroups(context,publicKey);
        if (samples.size()==3&&samples[0].start==16&&samples[1].start==48&&samples[2].start==64) {found=true;break;}
    }
    Require(found,"Sparse sampling fixture unavailable");
    const chain::work_batch_vdf::Context parameters{context.chainId,publicKey,context.iterations,16};
    Require(Policy::InitialPrevious(parameters,0,Anchor(0))==Output{},"Round zero predecessor changed");
    auto previous=Policy::InitialPrevious(parameters,16,Anchor(16));
    Require(previous!=Output{}&&previous==Policy::InitialPrevious(parameters,16,Anchor(16)),
        "Skipped initial groups did not produce a canonical, repeatable first predecessor");
    std::map<std::uint64_t,Group> stored;
    std::size_t evaluations=0;
    for (const std::uint64_t index:{1,3,4}) {
        std::vector<OutputRecord> records;
        for (std::uint64_t round=index*16;round<(index+1)*16;++round) {
            records.push_back(CreateOutput(context.chainId,publicKey,round,Anchor(round),previous,context.iterations));
            previous=records.back().output;++evaluations;
        }
        stored.emplace(index,CreateGroup(context.chainId,publicKey,index,records,context.iterations));
    }
    const GroupLookup lookup=[&](std::uint64_t index,Group& group) {
        const auto found=stored.find(index);if (found==stored.end()) return false;
        group=found->second;return true;
    };
    const AnchorLookup anchors=[](std::uint64_t round,Digest& anchor){anchor=Anchor(round);return true;};
    const auto ticket=CreateTicket(context,secretKey,{},lookup);
    Require(evaluations==48&&stored.size()==3,"Skipped groups were computed");
    Require(VerifyTicket(ticket,context,anchors),"Valid sparse Work ticket rejected by unchanged consensus rules");
    Require(stored.at(4).previousOutput==stored.at(3).outputs.back(),"Adjacent computed groups lost their serial link");
    stored.erase(3);
    Reject([&]{(void)CreateTicket(context,secretKey,{},lookup);},"Ticket created with a missing sampled group");
    Require(evaluations==48,"Missing election sample triggered Work generation");
    sodium_memzero(secretKey.data(),secretKey.size());
}
}
int main() {
    try {
        Require(sodium_init()>=0,"Sodium initialization failed");
        Decisions();SparseTicket();
        std::cout<<"Work compute probability checks passed\n";return 0;
    } catch (const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
}
