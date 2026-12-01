#include "../Crypto/ComputePool.h"
#include "../Crypto/WorkProofVerifier.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <string>

using chain::compute::Pool;
using chain::compute::Priority;
using namespace std::chrono_literals;

void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Gate {
    std::promise<void> promise;
    std::shared_future<void> future = promise.get_future().share();
    bool open = false;
    void Open() { if (!open) { open = true; promise.set_value(); } }
    ~Gate() { Open(); }
};

void TestNestedAndExceptions() {
    Pool pool(2);
    std::latch both(2);
    std::atomic<unsigned> checked{0};
    auto nested = [&] {
        both.count_down(); both.wait();
        Require(pool.Run(4, [&](std::size_t) { ++checked; return true; }, Priority::Block), "Nested run failed");
    };
    auto first = pool.Post(Priority::Transaction, nested);
    auto second = pool.Post(Priority::Transaction, nested);
    Require(first.wait_for(2s) == std::future_status::ready && second.wait_for(2s) == std::future_status::ready,
            "Pool workers waited for their own queued subtasks");
    first.get(); second.get();
    Require(checked == 8, "Nested run skipped a group");
    Require(!pool.Run(4, [](std::size_t i) { return i != 2; }), "False verification accepted");
    bool caught = false;
    try { (void)pool.Run(3, [](std::size_t) -> bool { throw std::runtime_error("verify failure"); }); }
    catch (const std::runtime_error&) { caught = true; }
    Require(caught, "Run lost verification exception");
    auto failed = pool.Post(Priority::Transaction, [] { throw std::runtime_error("task failure"); });
    caught = false;
    try { failed.get(); } catch (const std::runtime_error&) { caught = true; }
    Require(caught, "Post lost task exception");
    Require(pool.Run(2, [](std::size_t) { return true; }), "Exception stopped a worker");
}

void TestPriorityAndFairness() {
    Pool pool(1);
    std::promise<void> entered;
    auto ready = entered.get_future();
    Gate gate;
    auto blocker = pool.Post(Priority::Transaction, [&] { entered.set_value(); gate.future.wait(); });
    Require(ready.wait_for(2s) == std::future_status::ready, "Worker did not start");
    std::string order;
    std::vector<std::future<void>> tasks;
    for (unsigned i = 0; i < 2; ++i) {
        tasks.push_back(pool.Post(Priority::Transaction, [&] { order += 'T'; }));
        tasks.push_back(pool.Post(Priority::Election, [&] { order += 'E'; }));
    }
    for (unsigned i = 0; i < 10; ++i) tasks.push_back(pool.Post(Priority::Block, [&] { order += 'B'; }));
    Require(pool.Pending(Priority::Block) == 10 && pool.Pending(Priority::Election) == 2, "Pending counts incorrect");
    gate.Open(); blocker.get();
    for (auto& task : tasks) task.get();
    Require(order == "BBBBBBBBEBBTET", "Block priority or ordinary-task fairness failed");
}

void TestPriorityBetweenGroups() {
    Pool pool(1);
    std::promise<void> entered;
    auto ready = entered.get_future();
    Gate gate;
    std::string order;
    std::atomic<unsigned> completed{0};
    auto groups = pool.Submit(4, [&](std::size_t i) {
        order += char('0' + i);
        if (i == 0) { entered.set_value(); gate.future.wait(); }
        return true;
    }, [&](bool valid, std::exception_ptr error) {
        Require(valid && !error, "Group result incorrect"); ++completed;
    }, Priority::Election);
    Require(ready.wait_for(2s) == std::future_status::ready, "Group did not start");
    auto block = pool.Post(Priority::Block, [&] { order += 'B'; });
    gate.Open(); groups.get(); block.get();
    Require(order == "0B123", "New block waited for the entire ticket");
    Require(completed == 1, "Completion called more than once");

    auto failed = pool.Submit(4, [](std::size_t i) {
        if (i == 1) throw std::runtime_error("group failure");
        return i != 3;
    }, [&](bool valid, std::exception_ptr error) {
        Require(!valid && bool(error), "Async verification error lost"); ++completed;
    });
    failed.get();
    auto empty = pool.Submit(0, {}, [&](bool valid, std::exception_ptr error) {
        Require(valid && !error, "Empty verification failed"); ++completed;
    });
    empty.get();
    Require(completed == 3, "Async completion count incorrect");
    auto callbackFailure = pool.Submit(1, [](std::size_t) { return true; }, [](bool, std::exception_ptr) {
        throw std::runtime_error("callback failure");
    });
    bool caught = false;
    try { callbackFailure.get(); } catch (const std::runtime_error&) { caught = true; }
    Require(caught, "Callback exception lost");
}

void TestConfigureAndShutdown() {
    Pool pool;
    pool.Configure(1);
    Require(pool.ThreadCount() == 1, "Startup configuration ignored");
    std::atomic<unsigned> count{0};
    std::vector<std::future<void>> pending;
    for (unsigned i = 0; i < 100; ++i) pending.push_back(pool.Post(Priority::Transaction, [&] { ++count; }));
    bool caught = false;
    try { pool.Configure(2); } catch (const std::logic_error&) { caught = true; }
    Require(caught, "Pool allowed resizing after submission");
    pool.Join();
    for (auto& task : pending) task.get();
    Require(count == 100 && !pool.Busy(), "Shutdown dropped accepted work");
    caught = false;
    try { pool.Post(Priority::Block, [] {}); } catch (const std::runtime_error&) { caught = true; }
    Require(caught, "Stopped pool accepted work");
    pool.Join();
}

void TestCaptureDestructorCanPost() {
    Pool pool(1);
    Gate gate;
    auto completed = std::make_shared<std::promise<void>>();
    auto result = completed->get_future();
    struct Repost {
        Pool& pool;
        std::shared_ptr<std::promise<void>> completed;
        ~Repost() {
            try {
                Require(pool.IsWorker(), "Task capture was not released by its worker");
                pool.Post(Priority::Transaction, [done = completed] { done->set_value(); });
            } catch (...) { completed->set_exception(std::current_exception()); }
        }
    };
    auto capture = std::make_shared<Repost>(pool, completed);
    auto task = pool.Post(Priority::Transaction, [capture, &gate] { gate.future.wait(); });
    capture.reset();
    gate.Open();
    Require(result.wait_for(2s) == std::future_status::ready,
            "Task capture destructor could not post to its own pool");
    result.get(); task.get();
    pool.WaitIdle();
    Require(!pool.Busy(), "WaitIdle returned before task capture cleanup completed");
}

void TestPromoteExistingGroups() {
    Pool pool(1);
    auto token = std::make_shared<chain::compute::PriorityToken>(Priority::Election);
    std::promise<void> entered;
    auto ready = entered.get_future();
    Gate gate;
    std::string order;
    unsigned verified = 0;
    auto groups = pool.Submit(4, [&](std::size_t i) {
        ++verified; order += char('0' + i);
        if (i == 0) { entered.set_value(); gate.future.wait(); }
        return true;
    }, [](bool valid, std::exception_ptr error) {
        Require(valid && !error, "Promoted proof result changed");
    }, Priority::Election, token);
    Require(ready.wait_for(2s) == std::future_status::ready, "Proof group did not start");
    auto transaction = pool.Post(Priority::Transaction, [&] { order += 'T'; });
    auto ordinary = pool.Post(Priority::Election, [&] { order += 'E'; });
    pool.Promote(token, Priority::Block);
    Require(pool.Pending(Priority::Block) == 3 && pool.Pending(Priority::Election) == 1,
            "Promotion did not move only the matching proof groups");
    pool.Promote(token, Priority::Election);
    Require(token->Get() == Priority::Block, "Promotion lowered an existing priority");
    gate.Open(); groups.get(); transaction.get(); ordinary.get();
    Require(order == "0123TE" && verified == 4, "Promotion duplicated work or left groups at ordinary priority");

    Gate secondGate;
    std::promise<void> secondEntered;
    auto secondReady = secondEntered.get_future();
    auto blocker = pool.Post(Priority::Transaction, [&] { secondEntered.set_value(); secondGate.future.wait(); });
    Require(secondReady.wait_for(2s) == std::future_status::ready, "Second blocker did not start");
    auto next = std::make_shared<chain::compute::PriorityToken>(Priority::Election);
    pool.Promote(next, Priority::Block);
    auto beforeSubmission = pool.Submit(2, [](std::size_t) { return true; }, [](bool, std::exception_ptr) {},
                                       Priority::Election, next);
    Require(pool.Pending(Priority::Block) == 2, "Promotion before submission was lost");
    secondGate.Open(); blocker.get(); beforeSubmission.get();
}

void TestProofAdapter() {
    using chain::work_election::ProofPriority;
    auto& pool = chain::compute::GetPool();
    chain::work_election::ProofVerifier verifier;
    std::latch entered(2);
    Gate gate;
    auto first = pool.Post(Priority::Transaction, [&] { entered.count_down(); gate.future.wait(); });
    auto second = pool.Post(Priority::Transaction, [&] { entered.count_down(); gate.future.wait(); });
    entered.wait();
    std::promise<bool> normalDone, blockDone;
    auto normal = normalDone.get_future();
    auto block = blockDone.get_future();
    verifier.VerifyGroupsAsync(4, [](std::size_t) { return true; }, [&](bool valid) { normalDone.set_value(valid); });
    verifier.VerifyGroupsAsync(4, [](std::size_t) { return true; }, [&](bool valid) { blockDone.set_value(valid); }, ProofPriority::Block);
    Require(verifier.Pending(ProofPriority::Normal) == 1 && verifier.Pending(ProofPriority::Block) == 1,
            "Proof pending counts changed from tickets to groups");
    Require(chain::work_compute::GetControl().ActiveProofs() == 2, "Queued proofs did not pause Work generation");
    gate.Open(); first.get(); second.get();
    Require(normal.get() && block.get(), "Proof adapter lost group results");
    pool.WaitIdle();
    Require(verifier.Pending(ProofPriority::Normal) == 0 && verifier.Pending(ProofPriority::Block) == 0,
            "Proof pending count did not release");
    Require(chain::work_compute::GetControl().ActiveProofs() == 0, "Finished proofs kept generation paused");
    Require(!verifier.VerifyGroups(2, [](std::size_t) -> bool { throw std::runtime_error("proof failure"); }),
            "Proof adapter accepted an exception");
    auto nested = pool.Post(Priority::Transaction, [&] {
        Require(verifier.VerifyGroups(4, [](std::size_t) { return true; }), "Nested proof adapter failed");
    });
    nested.get();
    Require(chain::work_compute::GetControl().ActiveProofs() == 0, "Nested proof activity leaked");
    pool.Join();
    unsigned rejected = 0;
    verifier.VerifyGroupsAsync(4, [](std::size_t) { return true; }, [&](bool valid) {
        Require(!valid, "Stopped executor accepted proof work"); ++rejected;
    });
    verifier.VerifyGroupsAsync(4, {}, [&](bool valid) {
        Require(!valid, "Empty proof callback accepted"); ++rejected;
    });
    Require(rejected == 2 && chain::work_compute::GetControl().ActiveProofs() == 0,
            "Rejected proof did not release its callback and generation activity");
    Require(!verifier.VerifyGroups(1, [](std::size_t) { return true; }), "Stopped synchronous verifier blocked or accepted");
}

void TestElectionPause() {
    Pool pool(2);pool.SetElectionPaused(true);
    std::atomic<int> checked{0};
    auto election=pool.Submit(4,[&](std::size_t){++checked;return true;},[](bool,std::exception_ptr){},Priority::Election);
    auto transaction=pool.Post(Priority::Transaction,[]{});
    auto block=pool.Post(Priority::Block,[]{});
    transaction.get();block.get();
    Require(checked.load()==0&&pool.Pending(Priority::Election)==4,"Paused Work occupied transaction workers");
    pool.SetElectionPaused(false);election.get();pool.WaitIdle();
    Require(checked.load()==4,"Work did not resume after production");
    pool.SetElectionPaused(true);
    auto shutdown=pool.Post(Priority::Election,[&]{++checked;});
    pool.Join();shutdown.get();
    Require(checked.load()==5,"Shutdown stranded paused Work");
}

int main() {
    try {
        TestNestedAndExceptions();
        TestPriorityAndFairness();
        TestPriorityBetweenGroups();
        TestConfigureAndShutdown();
        TestCaptureDestructorCanPost();
        TestPromoteExistingGroups();
        TestProofAdapter();
        TestElectionPause();
        std::cout << "ComputePool correctness passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
