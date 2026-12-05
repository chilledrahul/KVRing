#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "entry.h"
#include "fileio.h"

// On-disk record framing, exposed so tests can craft and corrupt files.
//
//   record  := u32 payload_len | u32 crc32(len_bytes || payload) | payload      (little endian)
//   payload := u8 type | u64 version | u32 key_len | key | u32 value_len | value
//   footer  := u8 3 | u64 record_count            (snapshots only, always the last record)
namespace walfmt {

inline constexpr char kWalMagic[8] = {'K', 'V', 'R', 'W', 'A', 'L', '0', '1'};
inline constexpr char kSnapshotMagic[8] = {'K', 'V', 'R', 'S', 'N', 'A', 'P', '1'};
inline constexpr size_t kMagicSize = 8;
inline constexpr uint32_t kMaxPayload = 4 * 1024 * 1024;

enum RecordType : uint8_t { kPut = 1, kTombstone = 2, kFooter = 3 };

std::string encode_record(const std::string& key, const Entry& entry);
std::string encode_footer(uint64_t record_count);

}  // namespace walfmt

struct WalOptions {
    enum class Fsync {
        Always,    // an acknowledged write has been fsync'd (group commit batches concurrent writers)
        Interval,  // fsync from a background thread every `interval`; a crash may lose that window
        Never      // rely on the OS; survives process crashes only
    };
    Fsync fsync = Fsync::Always;
    std::chrono::milliseconds interval{100};
    uint64_t checkpoint_bytes = 64ull << 20;  // active segment size that triggers a checkpoint

    // Test hooks. sync_override replaces fsync (return false to simulate a failing disk);
    // log receives recovery/maintenance warnings (default: stderr).
    std::function<bool()> sync_override;
    std::function<void(const std::string&)> log;
};

struct RecoveryReport {
    uint64_t snapshot_seq = 0;      // 0 = recovered without a snapshot
    size_t snapshot_records = 0;
    size_t wal_records = 0;
    size_t segments_replayed = 0;
    bool tail_truncated = false;    // a torn/corrupt tail of the last segment was cut off
    uint64_t truncated_bytes = 0;
    std::string truncation_reason;
};

// Segmented write-ahead log with snapshot-based compaction.
//
// Directory layout:  wal-<seq>.log   append-only segments
//                    snapshot-<seq>.snap  full state; covers every segment with seq' < seq
// Recovery = newest valid snapshot, then replay of segments >= its seq. Because Entry
// merging is idempotent, records that are present both in a snapshot and a segment are
// harmless, which is what makes online checkpointing safe.
class Wal {
public:
    using Apply = std::function<void(const std::string& key, const Entry& entry)>;

    Wal(std::string dir, WalOptions options);
    ~Wal();
    Wal(const Wal&) = delete;
    Wal& operator=(const Wal&) = delete;

    // Rebuilds state through `apply`, truncates a torn tail, and opens the active segment.
    // Throws std::runtime_error on corruption that cannot be repaired safely (for example a
    // bad record in a segment that is not the last one, or a missing segment).
    RecoveryReport recover(const Apply& apply);

    // Appends a record and returns its sequence number (LSN), or nullopt if the log has
    // failed. After any write or fsync error the log refuses further writes (sticky), since
    // continuing after a failed fsync could acknowledge data that is not on disk.
    std::optional<uint64_t> append(const std::string& key, const Entry& entry);

    // Blocks until record `lsn` is durable according to the fsync policy (group commit:
    // one fsync serves every writer waiting at that moment). False if the log has failed.
    bool wait_durable(uint64_t lsn);

    // Starts a new active segment (fsyncing the old one). Returns the new segment number,
    // or 0 on failure. The caller must ensure no append() runs concurrently.
    uint64_t rotate();

    // Writes snapshot-<seq>.snap (everything `dump` emits), then deletes superseded files.
    bool write_snapshot(uint64_t seq, const std::function<void(const Apply& emit)>& dump);

    bool needs_checkpoint() const { return active_bytes_.load() >= options_.checkpoint_bytes; }
    bool healthy() const { return !failed_.load(); }
    uint64_t active_seq() const { return active_seq_.load(); }
    uint64_t active_bytes() const { return active_bytes_.load(); }
    void close();  // final fsync, stops the interval thread

    static std::string segment_path(const std::string& dir, uint64_t seq);
    static std::string snapshot_path(const std::string& dir, uint64_t seq);

private:
    bool sync_locked(std::unique_lock<std::mutex>& lock, uint64_t lsn);
    bool do_sync();
    void interval_loop();
    void log(const std::string& message) const;

    const std::string dir_;
    const WalOptions options_;

    std::mutex mu_;                    // guards file_, appended_, synced_, syncing_
    std::condition_variable cv_;
    AppendFile file_;
    uint64_t appended_ = 0;
    uint64_t synced_ = 0;
    bool syncing_ = false;
    std::atomic<bool> failed_{false};
    std::atomic<uint64_t> active_seq_{0};
    std::atomic<uint64_t> active_bytes_{0};

    std::thread interval_thread_;
    std::mutex interval_mu_;
    std::condition_variable interval_cv_;
    bool stop_interval_ = false;
    bool closed_ = false;
};
