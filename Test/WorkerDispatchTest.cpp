#include "../Crypto/WorkProofVerifier.h"
#include "../Network/TxPostProcess.h"
#include <chrono>
#include <iostream>
#include <latch>
#include <string>

using namespace std::chrono_literals;
using chain::compute::Priority;
void Require(bool value,const char* message) {if(!value)throw std::runtime_error(message);}
struct Gate {
    std::promise<void> promise;
    std::shared_future<void> future=promise.get_future().share();
    bool open=false;
    void Open(){if(!open){open=true;promise.set_value();}}
    ~Gate(){Open();}
};
int main(int argc,char** argv) {
    try {
        const auto count=argc>1?std::stoul(argv[1]):1;
        chain::work_election::ConfigureProofPool(count);
        chain::tx_postprocess::Configure(1);
        auto& tx=chain::compute::GetPool();
        auto& proof=chain::work_election::GetProofPool();
        chain::work_election::ProofVerifier verifier;
        Require(&tx!=&proof&&proof.ThreadCount()==count,"Proof executor configuration");
        {
            Gate gate;std::latch entered(2);
            auto a=tx.Post(Priority::Transaction,[&]{entered.count_down();gate.future.wait();});
            auto b=tx.Post(Priority::Transaction,[&]{entered.count_down();gate.future.wait();});
            entered.wait();
            std::promise<bool> done;auto result=done.get_future();
            verifier.VerifyGroupsAsync(4,[&](size_t){return proof.IsWorker()&&!tx.IsWorker();},
                [&](bool valid){done.set_value(valid);});
            Require(result.wait_for(2s)==std::future_status::ready&&result.get(),"Work waited for busy transaction workers");
            std::promise<bool> postDone;auto posted=postDone.get_future();
            chain::tx_postprocess::Post([&]{postDone.set_value(!tx.IsWorker()&&!proof.IsWorker());});
            Require(posted.wait_for(2s)==std::future_status::ready&&posted.get(),"Registration ran on a computation worker");
            gate.Open();a.get();b.get();
        }
        {
            Gate gate;std::latch entered(count);std::vector<std::future<void>> blockers;
            for(size_t i=0;i<count;++i)blockers.push_back(proof.Post(Priority::Election,[&]{entered.count_down();gate.future.wait();}));
            entered.wait();
            auto transaction=tx.Post(Priority::Block,[]{});
            Require(transaction.wait_for(2s)==std::future_status::ready,"Block signatures waited for busy proof workers");
            transaction.get();
            auto token=std::make_shared<chain::compute::PriorityToken>(Priority::Election);
            std::promise<bool> done;auto result=done.get_future();std::atomic<unsigned> checks=0;
            verifier.VerifyGroupsAsync(4,[&](size_t){++checks;return true;},[&](bool valid){done.set_value(valid);},
                chain::work_election::ProofPriority::Normal,token);
            Require(chain::work_compute::GetControl().ActiveProofs()==1,"Queued proof did not pause generation");
            proof.Promote(token,Priority::Block);
            Require(proof.Pending(Priority::Block)==4,"Existing proof groups were not promoted in their executor");
            gate.Open();for(auto& task:blockers)task.get();
            Require(result.get()&&checks==4,"Promoting a ticket duplicated or skipped proofs");
        }
        auto nested=proof.Post(Priority::Election,[&]{Require(verifier.VerifyGroups(4,[](size_t){return true;}),"Nested verification deadlocked");});
        Require(nested.wait_for(2s)==std::future_status::ready,"Nested proof work timed out");nested.get();
        Require(!verifier.VerifyGroups(4,[](size_t i){return i!=2;}),"Invalid proof accepted");
        proof.WaitIdle();
        Require(chain::work_compute::GetControl().ActiveProofs()==0,"Proof completion did not resume generation");
        std::atomic<unsigned> remaining=0;
        struct Reservation {std::atomic<unsigned>& count;explicit Reservation(std::atomic<unsigned>& c):count(c){++count;}~Reservation(){--count;}};
        auto lease=std::make_shared<Reservation>(remaining);
        std::atomic<unsigned> relays=0;
        chain::tx_postprocess::Post([lease,&relays]{
            for(unsigned i=0;i<16;++i)chain::tx_postprocess::Post([lease,&relays]{++relays;},false);
        });
        lease.reset();chain::tx_postprocess::WaitIdle();
        Require(relays==16&&remaining==0,"Drain lost a relay or released its reservation incorrectly");
        auto metrics=chain::tx_postprocess::Executor()->ReadMetrics();
        Require(metrics.completed[0]>=2&&metrics.completed[1]==16,"Postprocess metrics incomplete");
        chain::tx_postprocess::Join();proof.Join();tx.Join();
        std::promise<bool> rejected;auto outcome=rejected.get_future();
        verifier.VerifyGroupsAsync(4,[](size_t){return true;},[&](bool valid){rejected.set_value(valid);});
        Require(outcome.wait_for(2s)==std::future_status::ready&&!outcome.get(),"Stopped proof executor accepted work");
        std::cout<<"Worker dispatch passed: "<<count<<" proof workers\n";
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
