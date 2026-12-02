#include <filesystem>
#include <fstream>
#include <csignal>
#include <yaml-cpp/yaml.h>
#include "Network/Server.h"
#include "Tool/Arguments.h"
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif
using namespace std;

void InitSodium() {
    if (sodium_init()<0) throw runtime_error("Sodium Init Error");
}
uint64_t ParseNumber(const string& text,uint64_t minimum,uint64_t maximum) {
    uint64_t value=0;
    auto result=from_chars(text.data(),text.data()+text.size(),value);
    if (result.ec!=errc()||result.ptr!=text.data()+text.size()||value<minimum||value>maximum) throw invalid_argument("Invalid argument: "+text);
    return value;
}
double ParseReal(const string& text,double minimum,double maximum) {
    size_t used=0; auto value=stod(text,&used);
    if (used!=text.size()||!isfinite(value)||value<minimum||value>maximum) throw invalid_argument("Invalid argument: "+text);
    return value;
}
void AddConfiguredPeer(const string& value) {
    configuredPeers.push_back(ParseEndpoint(value));
}
int main(int argc,char* argv[]) {
    try {
        Utf8Arguments unicode(argc,argv);
        string configPath,dataPath="data/accounts-v7",metricsPath,genesisPath,stopFile,vdfKeyPath,testFundingPath;
        int ioNum=2,verifyNum=2,candidateNum=1,blockVerifyCount=2,queryNum=1,computeNum=2,runSeconds=0;
        size_t workVerifyNum=0,txPostProcessNum=1;
        uint64_t deferredStartRound=UINT64_MAX;
        uint64_t fixedStartRound=UINT64_MAX,fixedStartSlot=0;
        sharedComputeEnabled=true;
        bool sync=true,observeClock=false;
        for (int i=1;i<argc;i++) {
            if (string(argv[i])=="--config"&&i+1<argc) configPath=argv[++i];
        }
        if (configPath.empty()&&filesystem::exists("config.yaml")) configPath="config.yaml";
        if (configPath.empty()&&filesystem::exists("../config.yaml")) configPath="../config.yaml";
        if (!configPath.empty()) {
            ifstream configFile(Utf8Path(configPath));if(!configFile)throw runtime_error("Cannot open node configuration");
            auto node=YAML::Load(configFile)["node"];
            if (node["port"]) listenPort=node["port"].as<uint16_t>();
            if (node["bind"]) listenAddress=node["bind"].as<string>();
            if (node["bind_v6"]) listenAddressV6=node["bind_v6"].as<string>();
            if (node["peer_protocol"]) {auto version=node["peer_protocol"].as<unsigned>();if(version<1||version>2)throw invalid_argument("Invalid peer protocol");peerProtocolV2=version==2;}
            if (node["data"]) dataPath=node["data"].as<string>();
            if (node["genesis"]) genesisPath=node["genesis"].as<string>();
            if (node["test_funding"]) testFundingPath=node["test_funding"].as<string>();
            if (node["vdf_key"]) vdfKeyPath=node["vdf_key"].as<string>();
            if (node["vdf_bootstrap_produce"]) vdfBootstrapProduce=node["vdf_bootstrap_produce"].as<bool>();
            if (node["work_compute_percent"]) workComputePercent=unsigned(ParseNumber(node["work_compute_percent"].as<string>(),0,100));
            if (node["work_deferred_start_round"]) deferredStartRound=node["work_deferred_start_round"].as<uint64_t>();
            if (node["work_fixed_start_round"]) fixedStartRound=node["work_fixed_start_round"].as<uint64_t>();
            if (node["work_fixed_start_slot"]) fixedStartSlot=node["work_fixed_start_slot"].as<uint64_t>();
            if (node["work_pause_while_producing"]) workPauseWhileProducing=node["work_pause_while_producing"].as<bool>();
            if (node["io_threads"]) ioNum=node["io_threads"].as<int>();
            if (node["verify_threads"]) verifyNum=node["verify_threads"].as<int>();
            if (node["shared_compute"]) sharedComputeEnabled=node["shared_compute"].as<bool>();
            if (node["compute_threads"]) computeNum=node["compute_threads"].as<int>();
            if (node["work_verify_threads"]) workVerifyNum=ParseNumber(node["work_verify_threads"].as<string>(),0,64);
            if (node["tx_postprocess_threads"]) txPostProcessNum=ParseNumber(node["tx_postprocess_threads"].as<string>(),0,1);
            if (node["candidate_threads"]) candidateNum=node["candidate_threads"].as<int>();
            if (node["block_verify_threads"]) blockVerifyCount=node["block_verify_threads"].as<int>();
            if (node["query_threads"]) queryNum=node["query_threads"].as<int>();
            if (node["block_ms"]) blockInterval=node["block_ms"].as<int>();
            if (node["max_block_txs"]) maxBlockTx=ParseNumber(node["max_block_txs"].as<string>(),1,maxProtocolTx);
            if (node["round_ms"]) nodeClock.roundMs=int(ParseNumber(node["round_ms"].as<string>(),0,5000));
            if (node["candidate_ms"]) nodeClock.candidateMs=int(ParseNumber(node["candidate_ms"].as<string>(),0,5000));
            if (node["sync"]) sync=node["sync"].as<bool>();
            if (node["produce"]) produceBlocks=node["produce"].as<bool>();
            if (node["max_peers"]) maxPeers=ParseNumber(node["max_peers"].as<string>(),1,1024);
            if (node["max_connections"]) maxConnections=ParseNumber(node["max_connections"].as<string>(),2,4096);
            if (node["peer_discovery"]) peerDiscovery=node["peer_discovery"].as<bool>();
            if (node["relay_transactions"]) relayTransactions=node["relay_transactions"].as<bool>();
            if (node["committee_tx_relay"]) committeeTxRelay=node["committee_tx_relay"].as<bool>();
            if (node["block_relay_peers"]) blockRelayPeers=ParseNumber(node["block_relay_peers"].as<string>(),0,1024);
            if (node["tx_relay_peers"]) txRelayPeers=ParseNumber(node["tx_relay_peers"].as<string>(),0,1024);
            if (node["short_ids"]) shortIds=node["short_ids"].as<bool>();
            if (node["early_block_relay"]) earlyBlockRelay=node["early_block_relay"].as<bool>();
            if (node["pre_execution_relay"]) preExecutionRelay=node["pre_execution_relay"].as<bool>();
            if (node["message_fragments"]) fragmentMessages=node["message_fragments"].as<bool>();
            if (node["tx_inventory"]) txInventory=node["tx_inventory"].as<bool>();
            if (node["tx_push_peers"]) txPushPeers=ParseNumber(node["tx_push_peers"].as<string>(),0,1024);
            if (node["compact_prefill"]) compactPrefill=node["compact_prefill"].as<bool>();
            if (node["compact_prefill_max"]) compactPrefillMax=ParseNumber(node["compact_prefill_max"].as<string>(),0,64);
            if (node["compact_prefill_bytes"]) compactPrefillBytes=ParseNumber(node["compact_prefill_bytes"].as<string>(),0,65536);
            if (node["execution_prefix_reuse"]) executionPrefixReuse=node["execution_prefix_reuse"].as<bool>();
            if (node["native_execution_threads"]) nativeExecutionThreads=unsigned(ParseNumber(node["native_execution_threads"].as<string>(),1,16));
            if (node["target_peers"]) targetPeers=ParseNumber(node["target_peers"].as<string>(),0,1024);
            if (node["backup_peers"]) {
                if (!node["backup_peers"].IsSequence()) throw invalid_argument("backup_peers must be a sequence");
                for (const auto& peer:node["backup_peers"]) backupPeers.push_back(ParseEndpoint(peer.as<string>()));
            }
            if (node["compact_repair_ms"]) compactRepairMs=ParseNumber(node["compact_repair_ms"].as<string>(),20,10000);
            if (node["peers"]) for (const auto& peer:node["peers"]) AddConfiguredPeer(peer.as<string>());
        }
        for (int i=1;i<argc;i++) {
            string name=argv[i];
            if (i+1>=argc) throw invalid_argument("Missing value for "+name);
            string value=argv[++i];
            if (name=="--config") continue;
            if (name=="--data") dataPath=value;
            else if (name=="--genesis") genesisPath=value;
            else if (name=="--vdf-key") vdfKeyPath=value;
            else if (name=="--vdf-bootstrap-produce") vdfBootstrapProduce=ParseNumber(value,0,1)!=0;
            else if (name=="--work-compute-percent") workComputePercent=unsigned(ParseNumber(value,0,100));
            else if (name=="--work-deferred-start-round") deferredStartRound=ParseNumber(value,1,UINT64_MAX-2);
            else if (name=="--work-fixed-start-round") fixedStartRound=ParseNumber(value,0,UINT64_MAX-2);
            else if (name=="--work-fixed-start-slot") fixedStartSlot=ParseNumber(value,1,UINT64_MAX-4096);
            else if (name=="--test-funding") testFundingPath=value;
            else if (name=="--work-pause-while-producing") workPauseWhileProducing=ParseNumber(value,0,1)!=0;
            else if (name=="--network-info") nodeNetworkInfoPath=value;
            else if (name=="--stop-file") stopFile=value;
            else if (name=="--bind") listenAddress=value;
            else if (name=="--bind-v6") { if (!ip::make_address(value).is_v6()) throw invalid_argument("--bind-v6 requires IPv6");listenAddressV6=value; }
            else if (name=="--peer-protocol") peerProtocolV2=ParseNumber(value,1,2)==2;
            else if (name=="--port") listenPort=uint16_t(ParseNumber(value,1,65535));
            else if (name=="--io-threads") ioNum=int(ParseNumber(value,1,64));
            else if (name=="--verify-threads") verifyNum=int(ParseNumber(value,1,64));
            else if (name=="--shared-compute") sharedComputeEnabled=ParseNumber(value,0,1)!=0;
            else if (name=="--compute-threads") computeNum=int(ParseNumber(value,1,64));
            else if (name=="--work-verify-threads") workVerifyNum=ParseNumber(value,0,64);
            else if (name=="--tx-postprocess-threads") txPostProcessNum=ParseNumber(value,0,1);
            else if (name=="--candidate-threads") candidateNum=int(ParseNumber(value,1,64));
            else if (name=="--block-verify-threads") blockVerifyCount=int(ParseNumber(value,1,64));
            else if (name=="--query-threads") queryNum=int(ParseNumber(value,1,4));
            else if (name=="--signature-cache") maxVerifiedPerBucket=(ParseNumber(value,16,4194304)+15)/16;
            else if (name=="--recent-tx-cache") {
                maxRecentBlockTransactions=ParseNumber(value,16,2097152);
                maxRelayTransactionBytes=max(size_t(32*1024*1024),maxRecentBlockTransactions*176);
            }
            else if (name=="--recent-tx-bytes") maxRelayTransactionBytes=ParseNumber(value,176,512*1024*1024);
            else if (name=="--sync-window") syncWindow=ParseNumber(value,4,64);
            else if (name=="--block-ms") blockInterval=int(ParseNumber(value,1,5000));
            else if (name=="--max-block-txs") maxBlockTx=ParseNumber(value,1,maxProtocolTx);
            else if (name=="--max-pool") maxPoolTx=ParseNumber(value,6000,2000000);
            else if (name=="--max-pending") maxPendingVerify=ParseNumber(value,6000,1000000);
            else if (name=="--sync") sync=ParseNumber(value,0,1)!=0;
            else if (name=="--db-profile") dbProfile=ParseNumber(value,0,1)!=0;
            else if (name=="--produce") produceBlocks=ParseNumber(value,0,1)!=0;
            else if (name=="--run-seconds") runSeconds=int(ParseNumber(value,1,86400));
            else if (name=="--metrics") metricsPath=value;
            else if (name=="--seed") AddConfiguredPeer(value);
            else if (name=="--seeds-file") configuredPeerFile=value;
            else if (name=="--max-peers") maxPeers=ParseNumber(value,1,1024);
            else if (name=="--max-connections") maxConnections=ParseNumber(value,2,4096);
            else if (name=="--relay-transactions") relayTransactions=ParseNumber(value,0,1)!=0;
            else if (name=="--committee-tx-relay") committeeTxRelay=ParseNumber(value,0,1)!=0;
            else if (name=="--peer-discovery") peerDiscovery=ParseNumber(value,0,1)!=0;
            else if (name=="--block-relay-peers") blockRelayPeers=ParseNumber(value,0,1024);
            else if (name=="--tx-relay-peers") txRelayPeers=ParseNumber(value,0,1024);
            else if (name=="--short-ids") shortIds=ParseNumber(value,0,1)!=0;
            else if (name=="--early-block-relay") earlyBlockRelay=ParseNumber(value,0,1)!=0;
            else if (name=="--pre-execution-relay") preExecutionRelay=ParseNumber(value,0,1)!=0;
            else if (name=="--message-fragments") fragmentMessages=ParseNumber(value,0,1)!=0;
            else if (name=="--tx-inventory") txInventory=ParseNumber(value,0,1)!=0;
            else if (name=="--tx-push-peers") txPushPeers=ParseNumber(value,0,1024);
            else if (name=="--compact-prefill") compactPrefill=ParseNumber(value,0,1)!=0;
            else if (name=="--compact-prefill-max") compactPrefillMax=ParseNumber(value,0,64);
            else if (name=="--compact-prefill-bytes") compactPrefillBytes=ParseNumber(value,0,65536);
            else if (name=="--execution-prefix-reuse") executionPrefixReuse=ParseNumber(value,0,1)!=0;
            else if (name=="--native-execution-threads") nativeExecutionThreads=unsigned(ParseNumber(value,1,16));
            else if (name=="--target-peers") targetPeers=ParseNumber(value,0,1024);
            else if (name=="--backup-seed") backupPeers.push_back(ParseEndpoint(value));
            else if (name=="--compact-repair-ms") compactRepairMs=ParseNumber(value,20,10000);
            else if (name=="--experiment-index") experimentIndex=ParseNumber(value,0,1)!=0;
            else if (name=="--clock-observe") observeClock=ParseNumber(value,0,1)!=0;
            else if (name=="--clock-sync") { nodeClock.enabled=ParseNumber(value,0,1)!=0; observeClock=true; }
            else if (name=="--clock-offset-ms") nodeClock.offsetUs=int64_t(ParseReal(value,-10000,10000)*1000);
            else if (name=="--clock-drift-ppm") nodeClock.driftPpm=ParseReal(value,-5000,5000);
            else if (name=="--sync-period-ms") nodeClock.periodMs=int(ParseNumber(value,10,10000));
            else if (name=="--sync-gain") nodeClock.gain=ParseReal(value,0.001,1);
            else if (name=="--round-ms") nodeClock.roundMs=int(ParseNumber(value,0,5000));
            else if (name=="--candidate-ms") nodeClock.candidateMs=int(ParseNumber(value,0,5000));
            else throw invalid_argument("Unknown argument: "+name);
        }
        if (ioNum<1||ioNum>64||verifyNum<1||verifyNum>64||blockInterval<1||blockInterval>5000||listenPort==0) throw invalid_argument("Invalid node configuration");
        if (targetPeers>maxPeers||backupPeers.size()>1024) throw invalid_argument("Invalid backup peer configuration");
        if (!candidateNum) candidateNum=min(4,verifyNum);
        if (!blockVerifyCount) blockVerifyCount=min(4,verifyNum);
        if (candidateNum<1||candidateNum>64||blockVerifyCount<1||blockVerifyCount>64||queryNum<1||queryNum>4||computeNum<1||computeNum>64) throw invalid_argument("Invalid worker configuration");
        chain::compute::GetPool().Configure(size_t(computeNum));
        WorkElection::ConfigureProofPool(workVerifyNum);
        chain::tx_postprocess::Configure(txPostProcessNum);
        if (nodeClock.roundMs&&!nodeClock.candidateMs) nodeClock.candidateMs=max(1,nodeClock.roundMs/4);
        if (nodeClock.candidateMs>=nodeClock.roundMs&&nodeClock.candidateMs) throw invalid_argument("Candidate window must be shorter than round");
        InitTime();
        InitSodium();
        VdfConsensus::currentTimeMs=[] { return uint64_t(max(int64_t(0),GetLogicalTimeUs()/1000)); };
        if (!genesisPath.empty()) LoadGenesisUsers(genesisPath);
        optional<nlohmann::json> funding;
        if (!testFundingPath.empty()) {
            auto path=Utf8Path(testFundingPath);
            if (!filesystem::is_regular_file(path)||filesystem::file_size(path)>8*1024*1024)
                throw invalid_argument("Test funding must be a JSON file of at most 8 MiB");
            ifstream input(path); nlohmann::json value;
            if (!(input>>value)) throw runtime_error("Cannot read test funding configuration");
            funding=std::move(value);
        }
        if((fixedStartRound!=UINT64_MAX)!=(fixedStartSlot!=0))
            throw invalid_argument("Fixed schedule requires both start round and start slot");
        WorkRules::fixedSchedule={fixedStartRound,fixedStartSlot};
        WorkRules::deferredStartEpoch=deferredStartRound;
        InitDB(dataPath,sync,funding);
        if (workComputePercent!=100&&(!VdfConsensus::config.workElection||VdfConsensus::config.workProofVersion!=WorkElection::kGroupVersion))
            throw invalid_argument("Work compute percent below 100 requires Work proof version 2");
        string savedDeferredRound;
        const bool savedDeferred=DBGet("WorkDeferredStartRound",savedDeferredRound);
        if(savedDeferred) {
            const auto recorded=ParseNumber(savedDeferredRound,1,UINT64_MAX-2);
            if(deferredStartRound!=UINT64_MAX&&deferredStartRound!=recorded)
                throw invalid_argument("Work upgrade round differs from database");
            deferredStartRound=recorded;
        }
        if(deferredStartRound!=UINT64_MAX) {
            if(!deferredStartRound||deferredStartRound>UINT64_MAX-2)throw invalid_argument("Invalid Work upgrade round");
            if(!VdfConsensus::config.workElection||VdfConsensus::config.workElectionVersion!=2)
                throw invalid_argument("Scheduled Work upgrade requires election version 2");
            if(!savedDeferred&&DBReadBlockHeight()>=2&&
                VdfConsensus::Epoch(DBReadBlockHeight())>=deferredStartRound)
                throw invalid_argument("Work upgrade must start in a future round");
            WorkRules::deferredStartEpoch=deferredStartRound;
        }
        InitWallet();
        GenerateGenesisBlock();
        if(!savedDeferred&&deferredStartRound!=UINT64_MAX) {
            rocksdb::WriteBatch upgrade;upgrade.Put("WorkDeferredStartRound",to_string(deferredStartRound));DBWriteBatch(upgrade);
        }
        if(WorkRules::fixedSchedule.startEpoch!=UINT64_MAX) {
            // Persist the complete upgrade before starting any producer or peer.
            const auto& activation=WorkRules::fixedSchedule;
            rocksdb::WriteBatch upgrade;
            upgrade.Put("WorkFixedSchedule",nlohmann::json{{"start_round",activation.startEpoch},
                {"start_slot",activation.startSlot}}.dump());
            DBWriteBatch(upgrade);
        }
        txpool.reserve(maxPoolTx);
        for (auto& cache:verifiedTransactions) { cache.hashes.reserve(maxVerifiedPerBucket); cache.pending.reserve(32); }
        io_context io;
        nodeIO=&io;
        InitializeVdfRuntime(dataPath,vdfKeyPath);
        compactPeerKnowsTransaction=TxPeerKnowsTransaction;
        relayBeforeExecution=RelayBeforeExecution;
        if(!sharedComputeEnabled)verifyThreads=make_unique<thread_pool>(verifyNum);
        candidateThreads=make_unique<thread_pool>(candidateNum);
        queryThreads=make_unique<thread_pool>(queryNum);
        blockVerifyNum=size_t(blockVerifyCount);
        if(!sharedComputeEnabled)blockVerifyThreads=make_unique<thread_pool>(blockVerifyNum);
        auto guard=make_work_guard(io);
        auto stop=[&] { io.stop(); };
        signal_set signals(io,SIGINT,SIGTERM);
        signals.async_wait([&](const boost::system::error_code& ec,int){if (!ec) stop();});
        steady_timer timer(io);
        if (runSeconds) {
            timer.expires_after(seconds(runSeconds));
            timer.async_wait([&](const boost::system::error_code& ec){if (!ec) stop();});
        }
        steady_timer stopTimer(io);
        function<void()> pollStop;
        if (!stopFile.empty()) {
            pollStop=[&] {
                if (filesystem::exists(Utf8Path(stopFile))) { stop();return; }
                stopTimer.expires_after(milliseconds(200));
                stopTimer.async_wait([&](boost::system::error_code ec){if (!ec) pollStop();});
            };
            pollStop();
        }
        auto onError=[&](exception_ptr error) {
            if (!error) return;
            try { rethrow_exception(error); } catch (const exception& e) { spdlog::error("Node: {}",e.what()); }
            nodeFailed=true;
            io.stop();
        };
        co_spawn(io,Listen(listenPort,listenAddress),onError);
        if (!listenAddressV6.empty()) co_spawn(io,Listen(listenPort,listenAddressV6),onError);
        co_spawn(make_strand(io),OpenDiscoveryMode(),onError);
        co_spawn(make_strand(io),MaintainCompactBlocks(),onError);
        co_spawn(make_strand(io),MaintainTransactionRelay(),onError);
        if (VdfProducerMeshEnabled()) co_spawn(make_strand(io),MaintainVdfProducerPeers(),onError);
        if (observeClock) co_spawn(make_strand(io),SynchronizeClock(),onError);
        spdlog::info("Node ready. IO:{}, Compute:{}, Verify:{}, Candidate:{}, BlockMs:{}, Produce:{}",
            ioNum,computeNum,sharedComputeEnabled?0:verifyNum,candidateNum,blockInterval,produceBlocks);
        thread blockThread(MainLoop);
        vector<thread> threads;
        for (int i=0;i<ioNum;i++) threads.emplace_back([&] {
            try { io.run(); } catch (...) { onError(current_exception()); }
        });
        for (auto& t:threads) t.join();
        // Stop producers before draining shared computation. Keep the candidate
        // executor alive for results posted by asynchronous block verification.
        nodeRunning=false;
        WakeMainLoop();
        blockThread.join();
        StopVdfRuntime();
        if(verifyThreads)verifyThreads->join();
        promise<void> candidateBarrier;
        post(*candidateThreads,[&]{candidateBarrier.set_value();});
        candidateBarrier.get_future().wait();
        WaitAsyncBlocks();
        chain::compute::GetPool().WaitIdle();
        candidateThreads->join();
        queryThreads->join();
        queryThreads.reset();candidateThreads.reset();
        MainLoop(); // Commit blocks whose asynchronous checks finished during shutdown.
        WorkElection::GetProofPool().WaitIdle();
        if(WorkElection::SeparateProofPool())WorkElection::GetProofPool().Join();
        chain::compute::GetPool().WaitIdle();
        chain::tx_postprocess::WaitIdle();
        chain::tx_postprocess::Join();
        chain::compute::GetPool().Join();
        if(blockVerifyThreads)blockVerifyThreads->join();
        blockVerifyThreads.reset();
        // 所有工作线程结束后，在 io_context 析构前释放全局节点连接。
        vector<shared_ptr<Peer>> peers;
        {
            lock_guard lock(peerMutex);
            for (const auto& [key,peer]:peerPool) peers.push_back(peer);
            peerPool.clear();
        }
        for (const auto& peer:peers) ClosePeer(peer);
        peers.clear();
        DBFlush();
        auto stats=GetNodeStats();
        stats["io_threads"]=ioNum;
        stats["verify_threads"]=sharedComputeEnabled?0:verifyNum;
        stats["shared_compute"]=sharedComputeEnabled;
        stats["compute_threads"]=computeNum;
        stats["candidate_threads"]=candidateNum;
        stats["block_verify_threads"]=sharedComputeEnabled?0:blockVerifyCount;
        stats["query_threads"]=queryNum;
        stats["hardware_threads"]=thread::hardware_concurrency();
        stats["block_ms"]=blockInterval;
        stats["max_block_txs"]=maxBlockTx;
        stats["failed"]=nodeFailed.load();
#ifdef _WIN32
        FILETIME created,exited,kernel,user;
        if (GetProcessTimes(GetCurrentProcess(),&created,&exited,&kernel,&user)) {
            ULARGE_INTEGER k,u;
            k.LowPart=kernel.dwLowDateTime; k.HighPart=kernel.dwHighDateTime;
            u.LowPart=user.dwLowDateTime; u.HighPart=user.dwHighDateTime;
            stats["process_cpu_seconds"]=(k.QuadPart+u.QuadPart)/1e7;
        }
        PROCESS_MEMORY_COUNTERS memory{};
        if (GetProcessMemoryInfo(GetCurrentProcess(),&memory,sizeof(memory))) stats["peak_working_set_bytes"]=memory.PeakWorkingSetSize;
#endif
        if (!metricsPath.empty()) {
            ofstream output(Utf8Path(metricsPath));
            if (!output) throw runtime_error("Cannot write metrics file");
            output<<stats.dump(2)<<endl;
            string dbStats;
            db->GetProperty("rocksdb.stats",&dbStats);
            ofstream dbOutput(Utf8Path(metricsPath+".rocksdb.txt"));
            dbOutput<<dbStats<<endl;
        }
        cout<<stats.dump()<<endl;
        verifyThreads.reset();
        nodeIO=nullptr;
        db.reset();
        return nodeFailed?1:0;
    } catch (const exception& e) {
        nodeRunning=false;
        StopVdfRuntime();
        cerr<<"Node failed: "<<e.what()<<endl;
        return 1;
    }
}
