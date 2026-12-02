#pragma once

#include <rocksdb/db.h>
#include <rocksdb/options.h>
#include <stdexcept>
#include <string>

namespace chain::storage {

inline rocksdb::WriteOptions WriteOptions() {
    rocksdb::WriteOptions options;
    options.disableWAL = true;
    options.sync = false;
    return options;
}

inline void Check(const rocksdb::Status& status) {
    if (!status.ok()) throw std::runtime_error("RocksDB: " + status.ToString());
}

inline void Flush(rocksdb::DB& database) {
    rocksdb::FlushOptions options;
    options.wait = true;
    Check(database.Flush(options));
}

// A query sees one committed WriteBatch sequence while writers continue.
// The database must outlive this object; shutdown joins query workers first.
class Snapshot {
    rocksdb::DB& database_;
    const rocksdb::Snapshot* snapshot_;
    rocksdb::ReadOptions options_;
public:
    explicit Snapshot(rocksdb::DB& database)
        : database_(database), snapshot_(database.GetSnapshot()) {
        if (!snapshot_) throw std::runtime_error("RocksDB snapshot unavailable");
        options_.snapshot = snapshot_;
    }
    ~Snapshot() { database_.ReleaseSnapshot(snapshot_); }
    Snapshot(const Snapshot&) = delete;
    Snapshot& operator=(const Snapshot&) = delete;
    bool Get(const rocksdb::Slice& key, std::string& value) const {
        const auto status = database_.Get(options_, key, &value);
        if (status.IsNotFound()) return false;
        Check(status);
        return true;
    }
    const rocksdb::ReadOptions& Options() const { return options_; }
};

} // namespace chain::storage
