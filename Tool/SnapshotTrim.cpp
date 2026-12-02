// Export a stopped, empty test ledger at a complete old Work round.
// The input directory is read-only; every undo is applied to a new copy.
#include "Path.h"
#include <rocksdb/db.h>
#include <rocksdb/write_batch.h>
#include <nlohmann/json.hpp>
#include <sodium.h>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
namespace fs=std::filesystem;
using Json=nlohmann::json;
void Require(bool value,const char* message) { if(!value)throw std::runtime_error(message); }
void Check(const rocksdb::Status& status) { if(!status.ok())throw std::runtime_error(status.ToString()); }
std::string Read(rocksdb::DB& db,const std::string& key) {
    std::string value;Check(db.Get(rocksdb::ReadOptions(),key,&value));return value;
}
std::string Hex(const std::string& bytes) {
    std::string result(bytes.size()*2+1,'\0');
    sodium_bin2hex(result.data(),result.size(),reinterpret_cast<const unsigned char*>(bytes.data()),bytes.size());
    result.pop_back();return result;
}
std::string Unhex(const std::string& text) {
    Require(text.size()==64,"Expected a 32-byte hash");std::string result(32,'\0');std::size_t size=0;
    Require(sodium_hex2bin(reinterpret_cast<unsigned char*>(result.data()),result.size(),text.data(),text.size(),nullptr,&size,nullptr)==0&&size==32,"Invalid hash");
    return result;
}
std::uint64_t Number(const std::string& text) {
    Require(!text.empty()&&text.find_first_not_of("0123456789")==std::string::npos,"Expected unsigned decimal number");
    return std::stoull(text);
}
std::unique_ptr<rocksdb::DB> Open(const fs::path& path,bool readOnly,bool create=false) {
    rocksdb::Options options;options.create_if_missing=create;rocksdb::DB* db=nullptr;
    Check(readOnly?rocksdb::DB::OpenForReadOnly(options,path.string(),&db):rocksdb::DB::Open(options,path.string(),&db));
    return std::unique_ptr<rocksdb::DB>(db);
}
void Write(rocksdb::DB& db,rocksdb::WriteBatch& batch) {
    rocksdb::WriteOptions options;options.sync=true;Check(db.Write(options,&batch));
}
std::string Anchor(rocksdb::DB& db,const std::string& chain,std::uint64_t round) {
    crypto_generichash_state state;crypto_generichash_init(&state,nullptr,0,32);
    const std::string domain="Chain/VdfConsensus/Anchor/v1";
    const auto add=[&](const std::string& data){crypto_generichash_update(&state,reinterpret_cast<const unsigned char*>(data.data()),data.size());};
    add(domain);add(chain);std::string encoded(16,'\0');
    for(unsigned i=0;i<8;++i){encoded[i]=static_cast<char>(round>>(8*i));encoded[8+i]=static_cast<char>(std::uint64_t(160)>>(8*i));}
    add(encoded);
    for(std::uint64_t i=0;i<160;++i){const auto hash=Read(db,"height/"+std::to_string(2+round*160+i));Require(hash.size()==32,"Invalid canonical block hash");add(hash);}
    std::string hash(32,'\0');crypto_generichash_final(&state,reinterpret_cast<unsigned char*>(hash.data()),hash.size());return Hex(hash);
}
void VerifyAnchors(rocksdb::DB& db,const Json& anchors,std::uint64_t target) {
    const auto& rows=anchors.at("anchors");const auto rounds=(target-1)/160;
    Require(rows.is_array()&&rows.size()==rounds,"Anchor count differs from retained complete rounds");
    const auto chain=Unhex(anchors.at("chain_id").get<std::string>());
    for(std::uint64_t round=0;round<rounds;++round)
        Require(rows.at(round).at("round")==round&&rows.at(round).at("anchor")==Anchor(db,chain,round),"A historical Work anchor differs from the ledger");
}
Json Trim(const fs::path& input,const fs::path& output,const Json& anchors,std::uint64_t target) {
    Require(fs::is_directory(input)&&!fs::is_symlink(input),"Input must be an ordinary stopped database directory");
    Require(!fs::exists(output)&&!fs::is_symlink(output)&&fs::is_directory(output.parent_path()),"Output database must be a new directory");
    const auto source=fs::canonical(input),destination=fs::weakly_canonical(output);
    for(auto part=destination;!part.empty()&&part!=part.parent_path();part=part.parent_path())
        Require(part!=source,"Output cannot be inside the source database");
    for(const auto& entry:fs::directory_iterator(source))
        Require(entry.is_regular_file()&&!entry.is_symlink(),"Database input contains a link or directory");
    auto original=Open(source,true);const auto height=Number(Read(*original,"BlockHeight"));
    const auto head=Read(*original,"CurrentBlock"),genesis=Read(*original,"GenesisConfig");
    Require(Read(*original,"SchemaVersion")=="7"&&Read(*original,"ChainTx")=="0","Only schema 7 empty test history can be exported");
    const auto config=Json::parse(genesis).at("vdf");
    Require(config.at("work_election")==true&&config.at("epoch_blocks")==160,"Expected the old 160-block Work schedule");
    std::string fixed;Require(original->Get(rocksdb::ReadOptions(),"WorkFixedSchedule",&fixed).IsNotFound(),"The input already uses fixed slots");
    Require(target>1&&(target-1)%160==0&&target<height&&height-target<=256,"Target must remove 1..256 blocks and end a complete old round");
    Require(anchors.at("height")==height&&anchors.at("head")==Hex(head),"Anchor manifest and ledger head differ");
    VerifyAnchors(*original,anchors,target);
    fs::create_directory(destination);
    for(const auto& entry:fs::directory_iterator(source))fs::copy_file(entry.path(),destination/entry.path().filename());
    auto copy=Open(destination,false);
    for(auto current=height;current>target;--current) {
        const auto hash=Read(*copy,"CurrentBlock");
        Require(Number(Read(*copy,"BlockHeight"))==current&&Read(*copy,"height/"+std::to_string(current))==hash,"Undo starts from a different canonical head");
        const auto parent=Read(*copy,"height/"+std::to_string(current-1));
        const auto header=Read(*copy,"header/"+hash);
        Require(header.size()==112&&header.substr(0,32)==parent,"Detached block parent differs from the canonical predecessor");
        rocksdb::WriteBatch undo(Read(*copy,"undo/"+hash));Write(*copy,undo);
        Require(Number(Read(*copy,"BlockHeight"))==current-1&&Read(*copy,"CurrentBlock")==parent,"Undo did not restore the preceding canonical head");
        std::string removed;Require(copy->Get(rocksdb::ReadOptions(),"height/"+std::to_string(current),&removed).IsNotFound(),"Undo retained the detached height index");
    }
    Require(Read(*copy,"ChainTx")=="0"&&Read(*copy,"GenesisConfig")==genesis,"Undo changed transaction count or genesis");
    VerifyAnchors(*copy,anchors,target);const auto newHead=Read(*copy,"CurrentBlock");
    Require(Read(*copy,"score/"+newHead)==Read(*copy,"ChainTx"),"Restored transaction score differs from the canonical head");
    rocksdb::FlushOptions flush;flush.wait=true;Check(copy->Flush(flush));copy.reset();
    copy=Open(destination,true);Require(Read(*copy,"CurrentBlock")==newHead&&Number(Read(*copy,"BlockHeight"))==target,"Export did not survive database reopen");
    VerifyAnchors(*copy,anchors,target);
    Require(Number(Read(*original,"BlockHeight"))==height&&Read(*original,"CurrentBlock")==head,"Original history changed");
    return {{"source_height",height},{"source_head",Hex(head)},{"height",target},{"head",Hex(newHead)},
            {"rounds",(target-1)/160},{"anchors_verified",(target-1)/160},{"transactions",0}};
}
void SelfTest(const fs::path& root) {
    Require(!fs::exists(root),"Self-test requires a new directory");fs::create_directories(root);
    const auto input=root/"original";auto db=Open(input,false,true);rocksdb::WriteBatch batch;
    const auto hash=[](unsigned n){std::string value(32,'x');for(unsigned i=0;i<4;++i)value[i]=static_cast<char>(n>>(8*i));return value;};
    batch.Put("SchemaVersion","7");batch.Put("GenesisConfig",R"({"vdf":{"work_election":true,"epoch_blocks":160}})");
    batch.Put("BlockHeight","322");batch.Put("CurrentBlock",hash(322));batch.Put("ChainTx","0");
    batch.Put("score/"+hash(321),"0");batch.Put("header/"+hash(322),hash(321)+std::string(80,'\0'));
    batch.Put("user/example","after");batch.Put("tx/example","detached-index");
    for(unsigned n=1;n<=322;++n)batch.Put("height/"+std::to_string(n),hash(n));
    rocksdb::WriteBatch undo;undo.Put("BlockHeight","321");undo.Put("CurrentBlock",hash(321));undo.Delete("height/322");
    undo.Put("user/example","before");undo.Delete("tx/example");batch.Put("undo/"+hash(322),undo.Data());Write(*db,batch);
    Json anchors={{"height",322},{"head",Hex(hash(322))},{"chain_id",Hex(hash(0))},{"anchors",Json::array()}};
    for(unsigned round=0;round<2;++round)anchors["anchors"].push_back({{"round",round},{"anchor",Anchor(*db,hash(0),round)}});
    db.reset();const auto report=Trim(input,root/"export",anchors,321);Require(report.at("anchors_verified")==2,"Missing anchor verification");
    auto exported=Open(root/"export",true);Require(Read(*exported,"user/example")=="before","Account undo was not applied");
    std::string missing;Require(exported->Get(rocksdb::ReadOptions(),"tx/example",&missing).IsNotFound(),"Transaction index undo was not applied");
    db=Open(input,true);Require(Read(*db,"user/example")=="after"&&Read(*db,"BlockHeight")=="322","Original data was overwritten");db.reset();
    auto bad=anchors;bad["anchors"][0]["anchor"]=Hex(hash(99));bool rejected=false;
    try{(void)Trim(input,root/"bad",bad,321);}catch(const std::exception&){rejected=true;}
    Require(rejected&&!fs::exists(root/"bad"),"Changed historical anchor was accepted");
    rejected=false;try{(void)Trim(input,root/"unaligned",anchors,320);}catch(const std::exception&){rejected=true;}
    Require(rejected,"Partial old round was accepted");
}
}
int main(int argc,char** argv) {
    try {
        Require(sodium_init()>=0,"libsodium initialization failed");
        if(argc==3&&std::string(argv[1])=="--self-test") {SelfTest(fs::absolute(Utf8Path(argv[2])));std::cout<<"Snapshot trim preserves source, anchors, accounts and indexes\n";return 0;}
        Require(argc==9,"snapshot_trim --source-db DIR --output-db NEW_DIR --anchors JSON --target-height HEIGHT");
        fs::path input,output,manifest;std::uint64_t target=0;
        for(int i=1;i<argc;i+=2){const std::string name=argv[i];
            if(name=="--source-db")input=fs::absolute(Utf8Path(argv[i+1]));
            else if(name=="--output-db")output=fs::absolute(Utf8Path(argv[i+1]));
            else if(name=="--anchors")manifest=Utf8Path(argv[i+1]);
            else if(name=="--target-height")target=Number(argv[i+1]);
            else throw std::runtime_error("Unknown snapshot trim argument");}
        Require(!input.empty()&&!output.empty()&&!manifest.empty(),"Missing snapshot trim path");
        std::ifstream stream(manifest);Require(bool(stream),"Cannot open anchor manifest");Json anchors;stream>>anchors;
        std::cout<<Trim(input,output,anchors,target).dump()<<'\n';return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
