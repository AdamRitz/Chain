#include "../Network/WorkTicketRelay.h"
#include <iostream>

namespace relay=chain::work_relay;
using Digest=chain::work_election::Digest;
void Require(bool condition,const char* message) {if(!condition) throw std::runtime_error(message);}
Digest Key(unsigned n) {Digest key{};key[0]=n&255;key[1]=(n>>8)&255;return key;}
int main() {
    try {
        Require(sodium_init()>=0,"sodium initialization");
        chain::work_election::Context context;context.chainId=Key(1);context.targetEpoch=10;
        const auto c=relay::ContextHash(context);context.groupSize=16;
        Require(c!=relay::ContextHash(context),"group length binds relay context");
        const auto c2=relay::ContextHash(context);context.proofVersion=2;
        Require(c2!=relay::ContextHash(context),"proof version binds relay context");
        std::vector<Digest> hashes{Key(1),Key(2)},decoded;Digest parsed{};
        auto encoded=relay::Encode(c,hashes,relay::kInventoryLimit);
        Require(relay::Decode(encoded,relay::kInventoryLimit,parsed,decoded)&&parsed==c&&decoded==hashes,"inventory round trip");
        encoded.push_back(0);Require(!relay::Decode(encoded,relay::kInventoryLimit,parsed,decoded),"extra bytes rejected");
        encoded=relay::Encode(c,std::vector<Digest>{Key(1),Key(1)},relay::kInventoryLimit);
        Require(!relay::Decode(encoded,relay::kInventoryLimit,parsed,decoded),"duplicate inventory hashes rejected");
        Require(!relay::ValidSize(relay::kHeaderBytes+32*(relay::kInventoryLimit+1),relay::kInventoryLimit),"inventory byte cap");
        relay::PeerState peer;peer.SetContext(c);
        Require(peer.Due(Key(1),1,false)&&peer.Due(Key(1),2,false),"failed send does not mark announced");
        peer.Mark(Key(1),2,false);Require(!peer.Due(Key(1),3,false),"queued inventory suppressed");
        Require(peer.Due(Key(1),3,true),"announcement does not suppress requested body");
        Require(peer.Due(Key(1),2+relay::kAnnounceNs,false),"inventory retry");
        peer.SetContext(c2);Require(peer.Due(Key(1),3,false),"peer context reset");
        relay::State state;state.Reset(c);const auto unknown=[](const auto&){return false;};
        state.Observe(c,Key(10),1,1);state.Observe(c,Key(10),2,1);
        auto requests=state.Requests(c,2,{1,2},unknown);
        Require(requests.size()==1&&requests[0].peer==1,"two sources share one request");
        Require(state.Requests(c,3,{1,2},unknown).empty(),"pending request deduplicated");
        requests=state.Requests(c,2+relay::kRetryNs,{1,2},unknown);
        Require(requests.size()==1&&requests[0].peer==2,"timeout switches source");
        requests=state.Requests(c,3+relay::kRetryNs,{1},unknown);
        Require(requests.size()==1&&requests[0].peer==1,"disconnect retries other source immediately");
        auto body=std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{1,2,3});const auto hash=relay::MessageHash(*body);
        state.Observe(c,hash,1,1);
        Require(!state.Store(c,Key(99),body),"body hash mismatch rejected");
        Require(state.Store(c,hash,body)&&state.Body(c,hash)==body,"validated caller stores exact body");
        state.Observe(c,hash,2,1);Require(state.Pending()==1,"known body creates no missing request");
        const auto old=requests[0];state.Reset(c2);
        Require(!state.Current(c,old)&&state.Pending()==0&&state.Bytes()==0,"context clears bodies and requests");
        state.Observe(c,Key(9),1,1);Require(state.Pending()==0,"old inventory ignored");
        state.Reset(c);
        for(unsigned i=0;i<relay::kInventoryLimit+8;++i) state.Observe(c,Key(i),1,1);
        Require(state.Pending()==relay::kInventoryLimit,"per source inventory bound");
        state.Requests(c,1+4*relay::kRetryNs,{1},unknown);Require(state.Pending()==0,"unanswered inventory expires and frees capacity");
        for(unsigned i=0;i<17;++i) state.Observe(c,Key(i),1,1);
        requests=state.Requests(c,2,{1},unknown);Require(requests.size()==16,"request frame limit");
        for(const auto& request:requests) state.Failed(c,request);
        requests=state.Requests(c,3,{1},unknown);
        Require(requests.size()==1&&requests[0].hash==Key(16),"failed first batch does not starve later hashes");
        state.Reset(c2);state.Observe(c2,Key(1),1,1);
        Require(state.Requests(c2,2,{1},[](const auto&){return true;}).empty(),"already parsing body skips request");
        Require(state.Requests(c2,3,{1},unknown).size()==1,"dropped parsing body remains fetchable");
        state.Reset(c);state.Observe(c,Key(17),1,1);
        Require(state.Requests(c,2,{1},unknown).size()==1,"first collection requests missing body");
        state.Observe(c,Key(17),2,4'000'000'001ULL);
        requests=state.Requests(c,4'000'000'002ULL,{1,2},unknown);
        Require(requests.size()==1&&requests[0].peer==2,"new collection inventory refreshes expired missing record immediately");
        Require(state.Store(c,hash,body),"cache body before phase change");
        state.Reset(c);Require(state.Body(c,hash)==body,"same-context phase preserves cached body");
        std::cout<<"Work ticket relay correctness passed\n";return 0;
    } catch(const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
}
