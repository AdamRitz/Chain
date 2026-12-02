#include "../DB/StorageOptions.h"
#include "../DB/CommitTimes.h"
#include <rocksdb/statistics.h>
#include <rocksdb/write_batch.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <thread>

namespace {
using chain::storage::Check;
void Require(bool value,const char* label) {
    if(!value)throw std::runtime_error(label);
}
std::unique_ptr<rocksdb::DB> Open(const std::string& path,rocksdb::Options& options) {
    options.create_if_missing=true;
    options.write_buffer_size=64*1024*1024;
    options.statistics=rocksdb::CreateDBStatistics();
    rocksdb::DB* raw=nullptr;Check(rocksdb::DB::Open(options,path,&raw));
    return std::unique_ptr<rocksdb::DB>(raw);
}
void WriteState(rocksdb::DB& db,unsigned version) {
    rocksdb::WriteBatch batch;
    const auto value=std::to_string(version);
    for(const auto* key:{"head","height","account/balance","account/nonce","undo"})batch.Put(key,value);
    Check(db.Write(chain::storage::WriteOptions(),&batch));
}
unsigned State(const chain::storage::Snapshot& snapshot) {
    std::string first,value;Require(snapshot.Get("head",first),"missing head");
    for(const auto* key:{"height","account/balance","account/nonce","undo"})
        Require(snapshot.Get(key,value)&&value==first,"snapshot mixed committed batches");
    return std::stoul(first);
}
void TestCommitTimes() {
    chain::measurement::CommitTimes times;
    std::array<std::uint8_t,32> first{},second{},uncommitted{};
    first[0]=1;second[0]=2;uncommitted[0]=3;
    auto bytes=[](const auto& hash){return rocksdb::Slice(reinterpret_cast<const char*>(hash.data()),hash.size());};
    rocksdb::WriteBatch batch;
    batch.Put("height/2",bytes(first));batch.Put("height/2",bytes(second));
    batch.Put("block/uncommitted",bytes(uncommitted));
    batch.Put("height/3",bytes(first));batch.Delete("height/3");
    times.RecordBatch(batch,100);
    Require(!times.Read(first)&&!times.Read(uncommitted)&&times.Read(second)==100,
        "commit times follow final canonical height mappings in an atomic batch");
    for(unsigned i=0;i<12001;++i) {
        rocksdb::WriteBatch repeated;repeated.Put("height/2",bytes(first));times.RecordBatch(repeated,200+i);
    }
    Require(!times.Read(second)&&times.Read(first)==12200,"commit times expire old entries and keep the latest recommit");
    times.Clear();Require(!times.Read(first),"database reopen cannot reuse a previous process timestamp");
}
}

int main(int argc,char** argv) {
    try {
        Require(argc>=2,"storage test needs a directory");
        const std::string mode=argc>2?argv[2]:"normal";
        auto path=std::filesystem::path(argv[1]);
        if(mode=="normal")path/=std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        std::filesystem::create_directories(path);
        rocksdb::Options options;auto db=Open(path.string(),options);
        if(mode=="crash") {
            Require(State(chain::storage::Snapshot(*db))==1,"durable initial state");
            WriteState(*db,2);
            Require(State(chain::storage::Snapshot(*db))==2,"unflushed state visible");
            Require(options.statistics->getTickerCount(rocksdb::WAL_FILE_BYTES)==0,"WAL bytes written");
            std::_Exit(0);
        }
        if(mode=="seed") {
            WriteState(*db,1);chain::storage::Flush(*db);return 0;
        }
        if(mode=="recover") {
            Require(State(chain::storage::Snapshot(*db))==1,"restart must use the complete flushed state");
            WriteState(*db,2);chain::storage::Flush(*db);db.reset();db=Open(path.string(),options);
            Require(State(chain::storage::Snapshot(*db))==2,"replayed state survives restart");return 0;
        }
        Require(mode=="normal","unknown storage test mode");
        TestCommitTimes();
        WriteState(*db,1);
        {
            chain::storage::Snapshot old(*db);
            WriteState(*db,2);
            Require(State(old)==1,"snapshot remains stable after commit");
            Require(State(chain::storage::Snapshot(*db))==2,"new snapshot sees committed batch");
        }
        std::atomic<bool> done=false;std::exception_ptr failure;
        std::thread writer([&] {
            try {for(unsigned i=3;i<=1002;++i)WriteState(*db,i);}
            catch(...){failure=std::current_exception();}
            done=true;
        });
        try {do {State(chain::storage::Snapshot(*db));}while(!done.load());}
        catch(...){writer.join();throw;}
        writer.join();if(failure)std::rethrow_exception(failure);
        Require(options.statistics->getTickerCount(rocksdb::WAL_FILE_BYTES)==0,"normal writes used WAL");
        chain::storage::Flush(*db);db.reset();db=Open(path.string(),options);
        Require(State(chain::storage::Snapshot(*db))==1002,"flushed complete state survives reopen");
        db.reset();std::filesystem::remove_all(path);
        std::cout<<"Storage snapshots, no WAL and flush recovery passed\n";
        return 0;
    } catch(const std::exception& error) {
        std::cerr<<error.what()<<'\n';return 1;
    }
}
