#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>

namespace chain {
// A signed successor can still be waiting for transaction/account checks.
// One parent gets at most one bounded wait, even if more packets arrive.
class PendingSuccessors {
    using Key=std::pair<std::uint64_t,std::array<std::uint8_t,32>>;
    struct Entry {
        std::atomic<unsigned> pending{0};
        std::uint64_t deadline=0;
        bool expired=false;
    };
    std::mutex mutex_;
    std::map<Key,std::shared_ptr<Entry>> entries_;
public:
    std::atomic<std::uint64_t> waits{0},timeouts{0};
    struct Reservation {
        std::shared_ptr<Entry> entry;
        explicit Reservation(std::shared_ptr<Entry> value):entry(std::move(value)){++entry->pending;}
        ~Reservation(){--entry->pending;}
    };
    std::shared_ptr<Reservation> Track(std::uint64_t version,const std::array<std::uint8_t,32>& parent) {
        std::lock_guard lock(mutex_);
        const Key key{version,parent};
        auto& entry=entries_[key];if(!entry)entry=std::make_shared<Entry>();
        auto result=std::make_shared<Reservation>(entry);
        while(entries_.size()>64)entries_.erase(entries_.begin());
        return result;
    }
    bool Wait(std::uint64_t version,const std::array<std::uint8_t,32>& parent,
              std::uint64_t now,std::uint64_t duration) {
        std::lock_guard lock(mutex_);
        const auto it=entries_.find({version,parent});
        if(it==entries_.end()||!it->second->pending.load()||!duration)return false;
        auto& entry=*it->second;
        if(!entry.deadline){entry.deadline=now>UINT64_MAX-duration?UINT64_MAX:now+duration;++waits;}
        if(now>=entry.deadline&&!entry.expired){entry.expired=true;++timeouts;}
        return now<entry.deadline;
    }
    void Clear(){std::lock_guard lock(mutex_);entries_.clear();}
};
} // namespace chain
