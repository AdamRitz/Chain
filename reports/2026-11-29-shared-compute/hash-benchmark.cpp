#include "../../Crypto/WorkBatchVdf.h"
#include <nlohmann/json.hpp>
#include <chrono>
#include <iostream>
#include <vector>
#include <windows.h>
namespace b = chain::work_batch_vdf;
std::string hex(const b::Element& e) { const char* d="0123456789abcdef";std::string s;for(auto x:e){s+=d[x>>4];s+=d[x&15];}return s; }
double cpu(){ FILETIME a,b,c,d;GetProcessTimes(GetCurrentProcess(),&a,&b,&c,&d);auto v=[](FILETIME f){return (uint64_t(f.dwHighDateTime)<<32)|f.dwLowDateTime;};return double(v(c)+v(d))/1e4; }
int main(){ b::Context c; c.chainId[0]=51;c.publicKey[0]=86;c.iterations=3000000;c.groupSize=16;b::Engine engine(c);b::Element previous=engine.HashToGroup({0,{},{}}); std::vector<b::Input> inputs;for(uint64_t i=1;i<=256;++i){b::Input v{i,{},previous}; v.anchor[0]=uint8_t(i);v.anchor[1]=uint8_t(i>>8);inputs.push_back(v);} nlohmann::json out;for(unsigned r=0;r<3;++r){auto t=std::chrono::steady_clock::now();auto p=cpu();std::vector<std::string> outputs;for(auto& in:inputs)outputs.push_back(hex(engine.HashToGroup(in)));out["times"].push_back({{"cpu_ms",cpu()-p},{"wall_ms",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count()}});if(r==0)out["outputs"]=outputs;else if(out["outputs"]!=outputs)return 1;} std::cout<<out.dump()<<'\n'; }
