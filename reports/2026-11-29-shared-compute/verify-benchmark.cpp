#include "../../Crypto/WorkBatchVdf.h"
#include <nlohmann/json.hpp>
#include <chrono>
#include <iostream>
#include <fstream>
#include <vector>
#include <windows.h>
namespace b = chain::work_batch_vdf;
template<size_t N> std::array<uint8_t,N> bytes(std::string s){std::array<uint8_t,N> a{};for(size_t i=0;i<N;++i)a[i]=uint8_t(std::stoul(s.substr(2*i,2),nullptr,16));return a;}
double cpu(){FILETIME a,b,c,d;GetProcessTimes(GetCurrentProcess(),&a,&b,&c,&d);auto v=[](FILETIME f){return (uint64_t(f.dwHighDateTime)<<32)|f.dwLowDateTime;};return double(v(c)+v(d))/1e4;}
int main(int argc,char**argv){SetProcessAffinityMask(GetCurrentProcess(),1);std::ifstream in(argv[1]);nlohmann::json data;in>>data;auto&v=data["config"];b::Context c{bytes<32>(v["chain_id"]),bytes<32>(v["public_key"]),v["iterations"],v["group_size"]};b::Engine engine(c);std::vector<b::Record> records;for(auto&r:data["records"])records.push_back({{r["round"],bytes<32>(r["anchor"]),bytes<100>(r["previous_output"])},bytes<100>(r["output"])});auto proof=bytes<100>(data["group_proof"]["proof"]);nlohmann::json out;out["iterations"]=c.iterations;out["group_size"]=c.groupSize;for(unsigned round=0;round<5;++round){auto t=std::chrono::steady_clock::now();auto p=cpu();b::Timings stages;for(unsigned i=0;i<20;++i)if(!engine.VerifyGroup(0,records,proof,&stages))return 1;out["times"].push_back({{"cpu_ms_per_group",(cpu()-p)/20},{"wall_ms_per_group",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count()/20},{"hash_ms_per_group",stages.hash_ms/20}});}std::cout<<out.dump()<<'\n';}
