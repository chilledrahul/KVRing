#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "entry.h"
#include "hlc.h"
#include "kv_store.h"
#include "wal.h"

struct EngineOptions {
    std::string dir;
    WalOptions wal;
    // Tombstones older than this are dropped at checkpoint time. A replica that was offline
    // longer than this must be wiped before rejoining, or deleted keys could reappear.
    std::chrono::milliseconds tombstone_grace{std::chrono::hours(24)};
};

// Durable, versioned key-value state: KVStore + Wal + clock, plus background checkpointing.
//
// Commit protocol for every write:   [gate shared] append -> wait durable -> apply [release]
//  * the record is on disk (per the fsync policy) before it is acknowledged or visible,
//  * apply is a version-ordered merge, so log order and memory order can never disagree
//    (v1 logged and applied under different locks and could diverge after a restart),
//  * a checkpoint takes the gate exclusively just long enough to rotate the log, which
//    guarantees every record in the retired segments has already been applied to memory.
class Engine {
public:
    enum class Status {
        Applied,   // stored (newer than what we had)
        Ignored,   // an equal-or-newer entry already exists; nothing to do
        Invalid,   // key/value violates limits
        IoError    // the WAL failed; the write is NOT acknowledged
    };

    struct Stats {
        size_t live_keys = 0;
        size_t tombstones = 0;
        uint64_t wal_seq = 0;
        uint64_t wal_bytes = 0;
        bool wal_healthy = true;
        uint64_t checkpoints = 0;
        RecoveryReport recovery;
    };

    explicit Engine(EngineOptions options);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Replays the on-disk state and starts background maintenance. Throws on unrepairable
    // corruption. Must be called exactly once, before any other member.
    const RecoveryReport& open();
    void close();

    // version == 0 assigns a fresh local version; otherwise the given version is used (this
    // is how replicas apply writes coordinated elsewhere) and the local clock is advanced.
    Status put(const std::string& key, const std::string& value, uint64_t version = 0,
               uint64_t* assigned_version = nullptr);
    Status remove(const std::string& key, uint64_t version = 0, uint64_t* assigned_version = nullptr);

    std::optional<std::string> get(const std::string& key) const { return store_.get(key); }
    std::optional<Entry> get_entry(const std::string& key) const { return store_.get_entry(key); }
    const KVStore& store() const { return store_; }
    HybridClock& clock() { return clock_; }

    bool checkpoint();  // synchronous; also run automatically when the log grows large
    Stats stats() const;

private:
    // Blocks new writers and waits for in-flight ones, so rotation is atomic w.r.t. commits.
    class WriteGate {
    public:
        void enter();
        void leave();
        void enter_exclusive();
        void leave_exclusive();

    private:
        std::mutex m_;
        std::condition_variable cv_;
        int active_ = 0;
        bool exclusive_ = false;
    };

    Status commit(const std::string& key, Entry entry);
    void maintenance_loop();

    EngineOptions options_;
    HybridClock clock_;
    KVStore store_;
    Wal wal_;
    WriteGate gate_;
    RecoveryReport recovery_;

    std::mutex checkpoint_mu_;  // one checkpoint at a time
    std::atomic<uint64_t> checkpoints_{0};

    std::thread maintenance_;
    std::mutex maint_mu_;
    std::condition_variable maint_cv_;
    bool stop_ = false;
    bool opened_ = false;
};
