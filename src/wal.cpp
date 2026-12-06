#include "wal.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

#include "crc32.h"

namespace fs = std::filesystem;

namespace {

void put32(std::string& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
void put64(std::string& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
uint32_t get32(const unsigned char* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
uint64_t get64(const unsigned char* p) {
    return static_cast<uint64_t>(get32(p)) | (static_cast<uint64_t>(get32(p + 4)) << 32);
}

std::string frame(const std::string& payload) {
    std::string len_bytes;
    put32(len_bytes, static_cast<uint32_t>(payload.size()));
    uint32_t crc = crc32(len_bytes.data(), len_bytes.size());
    crc = crc32(payload.data(), payload.size(), crc);
    std::string out = len_bytes;
    put32(out, crc);
    out += payload;
    return out;
}

struct ScanResult {
    bool header_ok = false;   // file has at least the 8-byte magic
    bool bad_magic = false;   // 8 bytes present but not ours
    bool clean = false;       // parsed to EOF exactly on a record boundary
    uint64_t file_size = 0;
    uint64_t good_end = 0;    // offset just after the last valid record
    size_t records = 0;       // data records (footer not counted)
    bool has_footer = false;
    uint64_t footer_count = 0;
    std::string reason;       // why scanning stopped early
};

// Decodes one payload into (key, entry). Returns false if the structure is inconsistent.
bool decode_payload(const std::string& p, std::string& key, Entry& entry) {
    const auto* b = reinterpret_cast<const unsigned char*>(p.data());
    if (p.size() < 1 + 8 + 4 + 4) return false;
    const uint8_t type = b[0];
    if (type != walfmt::kPut && type != walfmt::kTombstone) return false;
    entry.version = get64(b + 1);
    entry.tombstone = (type == walfmt::kTombstone);
    const uint32_t klen = get32(b + 9);
    if (static_cast<uint64_t>(13) + klen + 4 > p.size()) return false;
    key.assign(p, 13, klen);
    const uint32_t vlen = get32(b + 13 + klen);
    if (static_cast<uint64_t>(13) + klen + 4 + vlen != p.size()) return false;
    if (entry.tombstone && vlen != 0) return false;
    entry.value.assign(p, 13 + klen + 4, vlen);
    return true;
}

ScanResult scan_file(const std::string& path, const char* magic, bool allow_footer,
                     const Wal::Apply& fn) {
    ScanResult r;
    std::error_code ec;
    r.file_size = fs::file_size(path, ec);
    if (ec) {
        r.reason = "cannot stat file";
        return r;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        r.reason = "cannot open file";
        return r;
    }
    if (r.file_size < walfmt::kMagicSize) {
        r.reason = "truncated file header";
        return r;
    }
    char m[walfmt::kMagicSize];
    in.read(m, walfmt::kMagicSize);
    if (!in || std::memcmp(m, magic, walfmt::kMagicSize) != 0) {
        r.bad_magic = true;
        r.reason = "bad magic";
        return r;
    }
    r.header_ok = true;
    uint64_t pos = walfmt::kMagicSize;
    r.good_end = pos;

    std::string payload, key;
    Entry entry;
    for (;;) {
        if (pos == r.file_size) {
            r.clean = true;
            break;
        }
        if (r.file_size - pos < 8) {
            r.reason = "truncated record header";
            break;
        }
        unsigned char hdr[8];
        in.read(reinterpret_cast<char*>(hdr), 8);
        if (!in) {
            r.reason = "read error";
            break;
        }
        const uint32_t len = get32(hdr);
        const uint32_t crc = get32(hdr + 4);
        if (len < 9 || len > walfmt::kMaxPayload) {
            r.reason = "implausible record length";
            break;
        }
        if (r.file_size - pos - 8 < len) {
            r.reason = "truncated record payload";
            break;
        }
        payload.resize(len);
        in.read(payload.data(), static_cast<std::streamsize>(len));
        if (!in) {
            r.reason = "read error";
            break;
        }
        uint32_t c = crc32(hdr, 4);
        c = crc32(payload.data(), len, c);
        if (c != crc) {
            r.reason = "checksum mismatch";
            break;
        }
        const auto type = static_cast<uint8_t>(payload[0]);
        if (type == walfmt::kFooter) {
            if (!allow_footer || len != 9 || pos + 8 + len != r.file_size) {
                r.reason = "unexpected footer";
                break;
            }
            r.has_footer = true;
            r.footer_count = get64(reinterpret_cast<const unsigned char*>(payload.data()) + 1);
            pos += 8 + len;
            r.good_end = pos;
            r.clean = true;
            break;
        }
        if (!decode_payload(payload, key, entry)) {
            r.reason = "malformed record";
            break;
        }
        fn(key, entry);
        ++r.records;
        pos += 8 + len;
        r.good_end = pos;
    }
    return r;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool parse_numbered(const std::string& name, const std::string& prefix, const std::string& suffix,
                    uint64_t& seq) {
    if (name.size() <= prefix.size() + suffix.size()) return false;
    if (name.compare(0, prefix.size(), prefix) != 0 || !ends_with(name, suffix)) return false;
    const std::string digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (digits.empty() || digits.size() > 18) return false;
    for (char c : digits) {
        if (c < '0' || c > '9') return false;
    }
    seq = std::stoull(digits);
    return true;
}

std::string numbered(const std::string& dir, const char* prefix, uint64_t seq, const char* suffix) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%010llu", static_cast<unsigned long long>(seq));
    return (fs::path(dir) / (std::string(prefix) + buf + suffix)).string();
}

}  // namespace

namespace walfmt {

std::string encode_record(const std::string& key, const Entry& entry) {
    std::string payload;
    payload.reserve(1 + 8 + 4 + key.size() + 4 + entry.value.size());
    payload.push_back(static_cast<char>(entry.tombstone ? kTombstone : kPut));
    put64(payload, entry.version);
    put32(payload, static_cast<uint32_t>(key.size()));
    payload += key;
    put32(payload, static_cast<uint32_t>(entry.value.size()));
    payload += entry.value;
    return frame(payload);
}

std::string encode_footer(uint64_t record_count) {
    std::string payload;
    payload.push_back(static_cast<char>(kFooter));
    put64(payload, record_count);
    return frame(payload);
}

}  // namespace walfmt

std::string Wal::segment_path(const std::string& dir, uint64_t seq) {
    return numbered(dir, "wal-", seq, ".log");
}
std::string Wal::snapshot_path(const std::string& dir, uint64_t seq) {
    return numbered(dir, "snapshot-", seq, ".snap");
}

Wal::Wal(std::string dir, WalOptions options) : dir_(std::move(dir)), options_(std::move(options)) {}

Wal::~Wal() { close(); }

void Wal::log(const std::string& message) const {
    if (options_.log) {
        options_.log(message);
    } else {
        std::cerr << "[wal] " << message << '\n';
    }
}

RecoveryReport Wal::recover(const Apply& apply) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (ec) throw std::runtime_error("cannot create data directory " + dir_ + ": " + ec.message());

    RecoveryReport report;
    std::map<uint64_t, std::string> segments, snapshots;
    for (const auto& de : fs::directory_iterator(dir_, ec)) {
        const std::string name = de.path().filename().string();
        if (ends_with(name, ".tmp")) {  // leftover from an interrupted snapshot
            std::error_code rm_ec;
            fs::remove(de.path(), rm_ec);
            continue;
        }
        if (name == "wal.log") {
            log("warning: legacy v1 'wal.log' found and ignored (v2 uses a different, checksummed format)");
            continue;
        }
        uint64_t seq = 0;
        if (parse_numbered(name, "wal-", ".log", seq)) segments[seq] = de.path().string();
        else if (parse_numbered(name, "snapshot-", ".snap", seq)) snapshots[seq] = de.path().string();
    }

    // 1. Newest valid snapshot. Records of an invalid snapshot may have been applied before
    //    it was rejected; that is harmless (they are genuine, checksummed entries and merging
    //    is idempotent) and older files are only deleted after a newer snapshot is complete.
    uint64_t start = 0;
    for (auto it = snapshots.rbegin(); it != snapshots.rend(); ++it) {
        ScanResult r = scan_file(it->second, walfmt::kSnapshotMagic, true, apply);
        if (r.clean && r.has_footer && r.footer_count == r.records) {
            start = it->first;
            report.snapshot_seq = start;
            report.snapshot_records = r.records;
            break;
        }
        log("warning: ignoring invalid snapshot " + it->second + " (" + r.reason + ")");
    }

    // 2. Segments to replay must be contiguous and begin where the snapshot says.
    std::vector<uint64_t> seqs;
    for (const auto& [seq, path] : segments) {
        if (seq >= start) seqs.push_back(seq);
    }
    if (start == 0 && !snapshots.empty() && (seqs.empty() || seqs.front() != 1)) {
        throw std::runtime_error("no valid snapshot and the segments it replaced are gone: data directory is damaged");
    }
    if (!seqs.empty()) {
        if (start == 0 && seqs.front() != 1) {
            throw std::runtime_error("WAL segments before " + std::to_string(seqs.front()) + " are missing");
        }
        if (start != 0 && seqs.front() != start) {
            throw std::runtime_error("WAL segment " + std::to_string(start) + " (required by the snapshot) is missing");
        }
        for (size_t i = 1; i < seqs.size(); ++i) {
            if (seqs[i] != seqs[i - 1] + 1) {
                throw std::runtime_error("gap in WAL segments between " + std::to_string(seqs[i - 1]) +
                                         " and " + std::to_string(seqs[i]));
            }
        }
    }

    // 3. Replay. Only the last segment may have a damaged tail (a crash mid-append); damage
    //    anywhere else means real corruption, which we refuse to paper over.
    for (size_t i = 0; i < seqs.size(); ++i) {
        const bool last = (i + 1 == seqs.size());
        const std::string& path = segments[seqs[i]];
        ScanResult r = scan_file(path, walfmt::kWalMagic, false, apply);
        report.wal_records += r.records;
        ++report.segments_replayed;
        if (r.clean) continue;
        if (!last || r.bad_magic || (r.file_size == 0)) {
            if (last && r.file_size == 0) continue;  // freshly created, header not written yet
            throw std::runtime_error("corrupt WAL segment " + path + ": " + r.reason +
                                     (last ? "" : " (not the last segment; refusing to guess)"));
        }
        const uint64_t keep = r.header_ok ? r.good_end : 0;
        fs::resize_file(path, keep, ec);
        if (ec) throw std::runtime_error("cannot truncate " + path + ": " + ec.message());
        report.tail_truncated = true;
        report.truncated_bytes = r.file_size - keep;
        report.truncation_reason = r.reason;
        log("warning: truncated " + std::to_string(report.truncated_bytes) + " damaged byte(s) from " + path +
            " (" + r.reason + ")");
    }

    // 4. Everything validated: remove files the snapshot superseded.
    for (const auto& [seq, path] : segments) {
        if (seq < start) fs::remove(path, ec);
    }
    for (const auto& [seq, path] : snapshots) {
        if (seq < start) fs::remove(path, ec);
    }

    // 5. Open the active segment.
    const uint64_t active = seqs.empty() ? std::max<uint64_t>(start, 1) : seqs.back();
    AppendFile file;
    std::string error;
    if (!AppendFile::open(segment_path(dir_, active), file, &error)) throw std::runtime_error(error);
    if (file.size() == 0) {
        if (!file.write_all(walfmt::kWalMagic, walfmt::kMagicSize) || !file.sync()) {
            throw std::runtime_error("cannot initialise WAL segment " + segment_path(dir_, active));
        }
        sync_directory(dir_);
    } else if (report.tail_truncated) {
        file.sync();  // make the truncation itself durable
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        file_ = std::move(file);
        appended_ = synced_ = 0;
        syncing_ = false;
        failed_ = false;
        closed_ = false;
        active_seq_ = active;
        active_bytes_ = file_.size();
    }
    if (options_.fsync == WalOptions::Fsync::Interval) {
        stop_interval_ = false;
        interval_thread_ = std::thread(&Wal::interval_loop, this);
    }
    return report;
}

std::optional<uint64_t> Wal::append(const std::string& key, const Entry& entry) {
    const std::string record = walfmt::encode_record(key, entry);  // CPU work outside the lock
    std::lock_guard<std::mutex> lock(mu_);
    if (failed_.load() || !file_.is_open()) return std::nullopt;
    if (!file_.write_all(record.data(), record.size())) {
        // A partial record may now sit in the file. Appending after it would hide later,
        // acknowledged records behind a corrupt one, so stop accepting writes; recovery on
        // restart truncates the damaged tail.
        failed_ = true;
        cv_.notify_all();
        return std::nullopt;
    }
    active_bytes_ = file_.size();
    return ++appended_;
}

bool Wal::do_sync() {
    if (options_.sync_override) return options_.sync_override();
    return file_.sync();
}

// Leader/follower group commit. Precondition: `lock` holds mu_.
bool Wal::sync_locked(std::unique_lock<std::mutex>& lock, uint64_t lsn) {
    while (synced_ < lsn) {
        if (failed_.load()) return false;
        if (syncing_) {
            cv_.wait(lock);
            continue;
        }
        syncing_ = true;
        const uint64_t target = appended_;  // everything written so far rides on this fsync
        lock.unlock();
        const bool ok = do_sync();
        lock.lock();
        syncing_ = false;
        if (ok) {
            synced_ = std::max(synced_, target);
        } else {
            failed_ = true;  // after a failed fsync the page-cache state is unknowable: never retry
        }
        cv_.notify_all();
    }
    return true;
}

bool Wal::wait_durable(uint64_t lsn) {
    if (options_.fsync != WalOptions::Fsync::Always) return !failed_.load();
    std::unique_lock<std::mutex> lock(mu_);
    return sync_locked(lock, lsn);
}

void Wal::interval_loop() {
    std::unique_lock<std::mutex> wait_lock(interval_mu_);
    while (!stop_interval_) {
        interval_cv_.wait_for(wait_lock, options_.interval, [this] { return stop_interval_; });
        if (stop_interval_) break;
        wait_lock.unlock();
        {
            std::unique_lock<std::mutex> lock(mu_);
            if (!failed_.load() && file_.is_open() && synced_ < appended_) sync_locked(lock, appended_);
        }
        wait_lock.lock();
    }
}

uint64_t Wal::rotate() {
    std::unique_lock<std::mutex> lock(mu_);
    if (failed_.load() || !file_.is_open()) return 0;
    if (!sync_locked(lock, appended_)) return 0;  // the old segment must be fully durable first

    const uint64_t next = active_seq_.load() + 1;
    AppendFile fresh;
    std::string error;
    if (!AppendFile::open(segment_path(dir_, next), fresh, &error)) {
        log("rotate failed: " + error);
        return 0;
    }
    if (fresh.size() == 0 &&
        (!fresh.write_all(walfmt::kWalMagic, walfmt::kMagicSize) || !fresh.sync())) {
        log("rotate failed: cannot initialise segment " + std::to_string(next));
        return 0;
    }
    sync_directory(dir_);
    file_.close();
    file_ = std::move(fresh);
    active_seq_ = next;
    active_bytes_ = file_.size();
    return next;
}

bool Wal::write_snapshot(uint64_t seq, const std::function<void(const Apply& emit)>& dump) {
    const std::string final_path = snapshot_path(dir_, seq);
    const std::string tmp_path = final_path + ".tmp";
    std::error_code ec;
    fs::remove(tmp_path, ec);

    AppendFile out;
    std::string error;
    if (!AppendFile::open(tmp_path, out, &error)) {
        log("snapshot failed: " + error);
        return false;
    }
    bool ok = out.write_all(walfmt::kSnapshotMagic, walfmt::kMagicSize);
    uint64_t count = 0;
    std::string buffer;
    const auto flush = [&] {
        if (ok && !buffer.empty()) ok = out.write_all(buffer.data(), buffer.size());
        buffer.clear();
    };
    dump([&](const std::string& key, const Entry& entry) {
        buffer += walfmt::encode_record(key, entry);
        ++count;
        if (buffer.size() >= (1u << 20)) flush();
    });
    buffer += walfmt::encode_footer(count);
    flush();
    ok = ok && out.sync();
    out.close();
    if (ok) {
        fs::rename(tmp_path, final_path, ec);
        ok = !ec;
    }
    if (!ok) {
        log("snapshot " + std::to_string(seq) + " failed; keeping existing WAL segments");
        fs::remove(tmp_path, ec);
        return false;
    }
    sync_directory(dir_);

    // The new snapshot is durable: older segments and snapshots are now redundant.
    for (const auto& de : fs::directory_iterator(dir_, ec)) {
        const std::string name = de.path().filename().string();
        uint64_t n = 0;
        std::error_code rm_ec;
        if ((parse_numbered(name, "wal-", ".log", n) || parse_numbered(name, "snapshot-", ".snap", n)) && n < seq) {
            fs::remove(de.path(), rm_ec);
        }
    }
    return true;
}

void Wal::close() {
    {
        std::lock_guard<std::mutex> lock(interval_mu_);
        stop_interval_ = true;
    }
    interval_cv_.notify_all();
    if (interval_thread_.joinable()) interval_thread_.join();

    std::unique_lock<std::mutex> lock(mu_);
    if (closed_) return;
    closed_ = true;
    if (file_.is_open()) {
        if (!failed_.load() && synced_ < appended_) sync_locked(lock, appended_);
        file_.close();
    }
}
