#include "engine.h"

#include <iostream>

#include "limits.h"

void Engine::WriteGate::enter() {
    std::unique_lock<std::mutex> lock(m_);
    cv_.wait(lock, [this] { return !exclusive_; });
    ++active_;
}

void Engine::WriteGate::leave() {
    std::lock_guard<std::mutex> lock(m_);
    if (--active_ == 0) cv_.notify_all();
}

void Engine::WriteGate::enter_exclusive() {
    std::unique_lock<std::mutex> lock(m_);
    cv_.wait(lock, [this] { return !exclusive_; });
    exclusive_ = true;  // from here no new writer can enter, so the wait below cannot starve
    cv_.wait(lock, [this] { return active_ == 0; });
}

void Engine::WriteGate::leave_exclusive() {
    std::lock_guard<std::mutex> lock(m_);
    exclusive_ = false;
    cv_.notify_all();
}

Engine::Engine(EngineOptions options)
    : options_(std::move(options)), wal_(options_.dir, options_.wal) {}

Engine::~Engine() { close(); }

const RecoveryReport& Engine::open() {
    recovery_ = wal_.recover([this](const std::string& key, const Entry& entry) {
        clock_.observe(entry.version);  // never hand out a version older than recovered data
        store_.apply(key, entry);
    });
    opened_ = true;
    maintenance_ = std::thread(&Engine::maintenance_loop, this);
    return recovery_;
}

void Engine::close() {
    {
        std::lock_guard<std::mutex> lock(maint_mu_);
        stop_ = true;
    }
    maint_cv_.notify_all();
    if (maintenance_.joinable()) maintenance_.join();
    wal_.close();
}

Engine::Status Engine::commit(const std::string& key, Entry entry) {
    clock_.observe(entry.version);

    // Cheap pre-check: skip logging writes we would ignore anyway (idempotent retries,
    // repair pushes of data the replica already has). Racy by design and safe, because the
    // final decision is made by the version-ordered merge in apply().
    if (auto current = store_.get_entry(key); current && !entry_newer(entry, *current)) {
        return Status::Ignored;
    }

    gate_.enter();
    Status result;
    if (auto lsn = wal_.append(key, entry); !lsn || !wal_.wait_durable(*lsn)) {
        result = Status::IoError;
    } else {
        result = store_.apply(key, std::move(entry)) ? Status::Applied : Status::Ignored;
    }
    gate_.leave();

    if (result == Status::Applied && wal_.needs_checkpoint()) maint_cv_.notify_one();
    return result;
}

Engine::Status Engine::put(const std::string& key, const std::string& value, uint64_t version,
                           uint64_t* assigned_version) {
    if (limits::validate(key, &value) != nullptr) return Status::Invalid;
    Entry entry;
    entry.version = version != 0 ? version : clock_.next();
    entry.value = value;
    if (assigned_version) *assigned_version = entry.version;
    return commit(key, std::move(entry));
}

Engine::Status Engine::remove(const std::string& key, uint64_t version, uint64_t* assigned_version) {
    if (limits::validate(key, nullptr) != nullptr) return Status::Invalid;
    Entry entry;
    entry.version = version != 0 ? version : clock_.next();
    entry.tombstone = true;
    if (assigned_version) *assigned_version = entry.version;
    return commit(key, std::move(entry));
}

bool Engine::checkpoint() {
    std::lock_guard<std::mutex> serial(checkpoint_mu_);
    if (!wal_.healthy()) return false;

    uint64_t seq = 0;
    gate_.enter_exclusive();
    seq = wal_.rotate();
    gate_.leave_exclusive();
    if (seq == 0) return false;

    // Drop tombstones past the grace period (they stay in any segment >= seq and are simply
    // re-applied and re-purged on a later checkpoint).
    const uint64_t now = HybridClock::system_now_ms();
    const uint64_t grace = static_cast<uint64_t>(options_.tombstone_grace.count());
    if (now > grace) store_.purge_tombstones(HybridClock::from_ms(now - grace));

    const bool ok = wal_.write_snapshot(seq, [this](const Wal::Apply& emit) { store_.for_each(emit); });
    if (ok) ++checkpoints_;
    return ok;
}

void Engine::maintenance_loop() {
    using namespace std::chrono;
    steady_clock::time_point retry_after{};
    std::unique_lock<std::mutex> lock(maint_mu_);
    while (!stop_) {
        maint_cv_.wait_for(lock, seconds(1), [this] { return stop_; });
        if (stop_) break;
        if (!wal_.needs_checkpoint() || steady_clock::now() < retry_after) continue;
        lock.unlock();
        if (!checkpoint()) {
            std::cerr << "[engine] checkpoint failed; will retry later\n";
            retry_after = steady_clock::now() + seconds(10);
        }
        lock.lock();
    }
}

Engine::Stats Engine::stats() const {
    Stats s;
    const auto counts = store_.counts();
    s.live_keys = counts.live;
    s.tombstones = counts.tombstones;
    s.wal_seq = wal_.active_seq();
    s.wal_bytes = wal_.active_bytes();
    s.wal_healthy = wal_.healthy();
    s.checkpoints = checkpoints_.load();
    s.recovery = recovery_;
    return s;
}
