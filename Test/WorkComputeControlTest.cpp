#include "../Crypto/WorkComputeControl.h"
#include <future>
#include <iostream>
#include <thread>

using namespace std::chrono_literals;
using namespace chain::work_compute;
namespace {
void Require(bool condition,const char* message) { if(!condition)throw std::runtime_error(message); }
void TestPauseAndResume() {
    std::atomic<bool> running{true};std::promise<void> entered;
    auto proof=std::make_unique<ProofActivity>();
    auto generation=std::async(std::launch::async,[&] {
        ScopedCheckpoint checkpoint([&]{GetControl().Wait(running);});
        entered.set_value();Checkpoint();return true;
    });
    entered.get_future().wait();
    const bool paused=generation.wait_for(30ms)==std::future_status::timeout;
    proof.reset();
    Require(paused,"Generator did not pause for active proof verification");
    Require(generation.wait_for(1s)==std::future_status::ready&&generation.get(),"Generator did not resume after proof verification");
    Require(GetControl().ActiveProofs()==0,"Proof activity was not released");
}
void TestCancelWhilePaused() {
    std::atomic<bool> running{true};std::promise<void> entered;
    ProofActivity proof;
    auto generation=std::async(std::launch::async,[&] {
        ScopedCheckpoint checkpoint([&]{GetControl().Wait(running);});
        entered.set_value();
        try {Checkpoint();}catch(const Cancelled&){return true;}
        return false;
    });
    entered.get_future().wait();running=false;GetControl().Notify();
    Require(generation.wait_for(1s)==std::future_status::ready&&generation.get(),"Shutdown did not cancel a paused generator");
}
void TestThreadLocalAndNestedScope() {
    unsigned outer=0,inner=0;
    {
        ScopedCheckpoint first([&]{++outer;});Checkpoint();
        {ScopedCheckpoint second([&]{++inner;});Checkpoint();}
        Checkpoint();
        std::thread verifier([]{Checkpoint();});verifier.join();
    }
    Checkpoint();
    Require(outer==2&&inner==1,"Checkpoint escaped its scope or affected a verification thread");
}
void TestProducingPauseAndResume() {
    std::atomic<bool> running{true};std::promise<void> entered;
    GetControl().SetProducing(true);
    const auto before=GetControl().PausedNs();
    auto generation=std::async(std::launch::async,[&] {
        unsigned progress=5;
        ScopedCheckpoint checkpoint([&]{GetControl().Wait(running);});
        entered.set_value();Checkpoint();progress+=7;return progress;
    });
    entered.get_future().wait();
    const bool paused=generation.wait_for(30ms)==std::future_status::timeout;
    auto proof=std::make_unique<ProofActivity>();
    GetControl().SetProducing(false);
    const bool proofStillPauses=generation.wait_for(30ms)==std::future_status::timeout;
    proof.reset();
    const auto result=generation.get();
    Require(paused&&proofStillPauses,"Generator resumed while producing or verifying a proof");
    Require(result==12&&!GetControl().Paused()&&GetControl().PausedNs()>before,
        "Generator lost intermediate progress or pause accounting");
}
void TestCancelWhileProducing() {
    std::atomic<bool> running{true};std::promise<void> entered;
    GetControl().SetProducing(true);
    auto generation=std::async(std::launch::async,[&] {
        entered.set_value();try{GetControl().Wait(running);}catch(const Cancelled&){return true;}return false;
    });
    entered.get_future().wait();running=false;GetControl().Notify();
    const auto status=generation.wait_for(1s);GetControl().SetProducing(false);
    Require(status==std::future_status::ready&&generation.get(),"Shutdown did not wake a producing pause");
}
}
int main() {
    try {
        TestPauseAndResume();TestCancelWhilePaused();TestThreadLocalAndNestedScope();
        TestProducingPauseAndResume();TestCancelWhileProducing();
        std::cout<<"Work compute control checks passed\n";return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
