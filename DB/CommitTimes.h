#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <rocksdb/write_batch.h>

namespace chain::measurement {
// Experimental timing only; these values do not affect block validity or state.
// The clock is the same logical UTC clock returned by protocol message 27.
class CommitTimes {
    using Hash=std::array<std::uint8_t,32>;
    struct Record {std::int64_t time;std::uint64_t generation;};
    std::mutex mutex_;
    std::map<Hash,Record> records_;
    std::deque<std::pair<Hash,std::uint64_t>> order_;
    std::uint64_t generation_=0;
    static constexpr std::size_t capacity_=12000;
public:
    void Clear() {std::lock_guard lock(mutex_);records_.clear();order_.clear();generation_=0;}
    void RecordBatch(const rocksdb::WriteBatch& batch,std::int64_t time) {
        struct Heights:rocksdb::WriteBatch::Handler {
            std::map<std::string,Hash> values;
            void Put(const rocksdb::Slice& key,const rocksdb::Slice& value) override {
                if(!key.starts_with("height/")||value.size()!=32)return;
                Hash hash;std::memcpy(hash.data(),value.data(),hash.size());values[key.ToString()]=hash;
            }
            void Delete(const rocksdb::Slice& key) override {if(key.starts_with("height/"))values.erase(key.ToString());}
        } heights;
        const auto status=batch.Iterate(&heights);
        if(!status.ok())throw std::runtime_error(status.ToString());
        std::lock_guard lock(mutex_);
        for(const auto& [height,hash]:heights.values) {
            const auto generation=++generation_;
            records_[hash]={time,generation};order_.emplace_back(hash,generation);
        }
        while(order_.size()>capacity_) {
            const auto [hash,generation]=order_.front();order_.pop_front();
            auto found=records_.find(hash);
            if(found!=records_.end()&&found->second.generation==generation)records_.erase(found);
        }
    }
    std::optional<std::int64_t> Read(const Hash& hash) {
        std::lock_guard lock(mutex_);const auto found=records_.find(hash);
        return found==records_.end()?std::nullopt:std::optional(found->second.time);
    }
};
inline CommitTimes commitTimes;
} // namespace chain::measurement
