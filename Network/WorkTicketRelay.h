#pragma once

#include "WorkTicketQueue.h"
#include <map>

namespace chain::work_relay {
using work_election::Digest;
inline constexpr std::size_t kInventoryLimit=256,kRequestLimit=16,kCapacity=2048,kSources=4;
inline constexpr std::size_t kHeaderBytes=34;
inline constexpr std::uint64_t kRetryNs=500'000'000ULL,kAnnounceNs=1'000'000'000ULL;

inline Digest ContextHash(const work_election::Context& context) {
    work_election::detail::Writer out;
    out.Header({'W','R','L','Y'});out.U16(context.proofVersion);
    work_election::detail::WriteContext(out,context);
    Digest hash{};crypto_generichash(hash.data(),hash.size(),out.bytes.data(),out.bytes.size(),nullptr,0);return hash;
}
inline Digest MessageHash(std::span<const std::uint8_t> bytes) {
    Digest hash{};crypto_generichash_state state;const std::uint8_t type=62;
    crypto_generichash_init(&state,nullptr,0,hash.size());crypto_generichash_update(&state,&type,1);
    crypto_generichash_update(&state,bytes.data(),bytes.size());crypto_generichash_final(&state,hash.data(),hash.size());return hash;
}
inline bool ValidSize(std::size_t size,std::size_t limit) {
    return size>=kHeaderBytes&&size<=kHeaderBytes+32*limit&&(size-kHeaderBytes)%32==0;
}
inline std::vector<std::uint8_t> Encode(const Digest& context,std::span<const Digest> hashes,std::size_t limit) {
    if(hashes.size()>limit) throw std::invalid_argument("Too many Work ticket hashes");
    work_election::detail::Writer out;out.Bytes(context);out.U16(static_cast<std::uint16_t>(hashes.size()));
    for(const auto& hash:hashes) out.Bytes(hash);
    return out.bytes;
}
inline bool Decode(std::span<const std::uint8_t> bytes,std::size_t limit,Digest& context,std::vector<Digest>& hashes) {
    if(!ValidSize(bytes.size(),limit)) return false;
    work_election::detail::Reader in(bytes);std::uint64_t count=0;
    if(!in.Bytes(context)||!in.U64(count,2)||count>limit||bytes.size()!=kHeaderBytes+32*count) return false;
    hashes.resize(static_cast<std::size_t>(count));std::set<Digest> unique;
    for(auto& hash:hashes) if(!in.Bytes(hash)||!unique.insert(hash).second) return false;
    return in.Done();
}

// All access is serialized by the connection strand. A failed queue operation
// must not call Mark; receiving an inventory never changes these send records.
class PeerState {
    std::optional<Digest> context_;
    std::map<Digest,std::uint64_t> inventories_,bodies_;
public:
    void SetContext(const Digest& context) {
        if(!context_||*context_!=context) {context_=context;inventories_.clear();bodies_.clear();}
    }
    bool Due(const Digest& hash,std::uint64_t now,bool body) const {
        const auto& records=body?bodies_:inventories_;auto it=records.find(hash);
        return it==records.end()||now-it->second>=(body?kRetryNs:kAnnounceNs);
    }
    void Mark(const Digest& hash,std::uint64_t now,bool body) {
        auto& records=body?bodies_:inventories_;
        if(records.size()>=kCapacity&&!records.contains(hash)) records.erase(records.begin());
        records[hash]=now;
    }
};

struct Request {Digest hash{};std::uint64_t peer=0,token=0;};
class State {
    struct Missing {
        std::vector<std::uint64_t> sources;
        std::uint64_t peer=0,at=0,token=0,lastPeer=0,created=0;
    };
    std::optional<Digest> context_;
    std::map<Digest,std::shared_ptr<const std::vector<std::uint8_t>>> bodies_;
    std::map<Digest,Missing> missing_;
    std::map<std::uint64_t,std::size_t> perPeer_;
    std::size_t bytes_=0;
    std::uint64_t nextToken_=1;
    void RemoveSource(std::uint64_t peer) {
        auto it=perPeer_.find(peer);if(it!=perPeer_.end()&&--it->second==0) perPeer_.erase(it);
    }
    auto EraseMissing(std::map<Digest,Missing>::iterator it) {
        for(auto peer:it->second.sources) RemoveSource(peer);
        return missing_.erase(it);
    }
public:
    void Reset(const std::optional<Digest>& context) {
        if(context_==context) return;
        context_=context;bodies_.clear();missing_.clear();perPeer_.clear();bytes_=0;
    }
    bool Matches(const Digest& context) const {return context_&&*context_==context;}
    bool Store(const Digest& context,const Digest& hash,std::shared_ptr<const std::vector<std::uint8_t>> body) {
        if(!Matches(context)||!body||body->size()>work_queue::kMaxTicketMessageBytes||MessageHash(*body)!=hash) return false;
        if(bodies_.contains(hash)) {if(auto it=missing_.find(hash);it!=missing_.end()) EraseMissing(it);return true;}
        if(bodies_.size()>=kCapacity||body->size()>work_queue::kCollectionByteLimit-bytes_) return false;
        bytes_+=body->size();bodies_.emplace(hash,std::move(body));
        if(auto it=missing_.find(hash);it!=missing_.end()) EraseMissing(it);
        return true;
    }
    std::shared_ptr<const std::vector<std::uint8_t>> Body(const Digest& context,const Digest& hash) const {
        if(!Matches(context)) return {};
        const auto it=bodies_.find(hash);return it==bodies_.end()?nullptr:it->second;
    }
    std::vector<Digest> Hashes(const Digest& context) const {
        std::vector<Digest> hashes;
        if(Matches(context)) for(const auto& [hash,body]:bodies_) hashes.push_back(hash);
        return hashes;
    }
    void Observe(const Digest& context,const Digest& hash,std::uint64_t peer,std::uint64_t now) {
        if(!Matches(context)||!peer||bodies_.contains(hash)) return;
        auto it=missing_.find(hash);
        if(it!=missing_.end()&&now-it->second.created>=4*kRetryNs) {
            EraseMissing(it);it=missing_.end();
        }
        const auto count=perPeer_.find(peer);
        if(count!=perPeer_.end()&&count->second>=kInventoryLimit) return;
        if(it==missing_.end()) {
            if(missing_.size()>=kCapacity) return;
            it=missing_.try_emplace(hash).first;it->second.created=now;
        }
        auto& sources=it->second.sources;
        if(std::find(sources.begin(),sources.end(),peer)==sources.end()&&sources.size()<kSources) {sources.push_back(peer);++perPeer_[peer];}
    }
    template<class Known> std::vector<Request> Requests(const Digest& context,std::uint64_t now,
            const std::set<std::uint64_t>& live,Known known) {
        std::vector<Request> result;if(!Matches(context)) return result;
        for(auto it=missing_.begin();it!=missing_.end();) {
            auto& [hash,item]=*it;
            std::erase_if(item.sources,[&](auto peer){if(live.contains(peer)) return false;RemoveSource(peer);return true;});
            if(item.sources.empty()||now-item.created>=4*kRetryNs) {it=EraseMissing(it);continue;}
            if(known(hash)) {++it;continue;}
            if(item.token&&(!item.peer||live.contains(item.peer))&&now-item.at<kRetryNs) {++it;continue;}
            auto source=std::find_if(item.sources.begin(),item.sources.end(),[&](auto peer){return peer!=item.lastPeer;});
            if(source==item.sources.end()) source=item.sources.begin();
            item.peer=*source;item.lastPeer=item.peer;item.at=now;item.token=nextToken_++;
            result.push_back({hash,item.peer,item.token});++it;
            if(result.size()>=kRequestLimit) break;
        }
        return result;
    }
    bool Current(const Digest& context,const Request& request) const {
        if(!Matches(context)) return false;
        auto it=missing_.find(request.hash);
        return it!=missing_.end()&&it->second.peer==request.peer&&it->second.token==request.token;
    }
    void Failed(const Digest& context,const Request& request) {
        if(!Current(context,request)) return;
        missing_.at(request.hash).peer=0;
    }
    std::size_t Pending() const {return missing_.size();}
    std::size_t Bytes() const {return bytes_;}
};
}
