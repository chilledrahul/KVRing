#include "router.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include "limits.h"
#include "protocol.h"

RouterServer::RouterServer(std::string host, int port, std::vector<NodeInfo> nodes, RouterOptions options)
    : host_(std::move(host)), port_(port), options_(options), ring_(options.vnodes) {
    if (nodes.empty()) throw std::invalid_argument("router needs at least one node");
    for (const auto& node : nodes) ring_.add_node(node);

    const size_t n = ring_.nodes().size();  // duplicates (same id) collapse
    rf_ = std::min(std::max<size_t>(options.rf, 1), n);
    const size_t majority = rf_ / 2 + 1;
    w_ = options.w != 0 ? options.w : majority;
    r_ = options.r != 0 ? options.r : majority;
    if (w_ > rf_ || r_ > rf_) throw std::invalid_argument("w and r must not exceed the replication factor");

    PeerOptions po;
    po.connect_timeout_ms = options.connect_timeout_ms;
    po.io_timeout_ms = options.io_timeout_ms;
    po.max_idle = options.pool_size;
    po.fail_threshold = options.fail_threshold;
    for (const auto& node : ring_.nodes()) peers_.push_back(std::make_unique<Peer>(node, po));
}

RouterServer::~RouterServer() { stop(); }

bool RouterServer::start(std::string* error) {
    for (auto& peer : peers_) peer->call("PING");  // know who is alive before taking traffic
    stopping_ = false;
    monitor_stop_ = false;
    monitor_ = std::thread(&RouterServer::monitor_loop, this);

    server_ = std::make_unique<TcpServer>(
        host_, port_,
        [this](net::LineConn& conn, const std::atomic<bool>& stopping, int idle_ms) {
            serve_lines(conn, stopping, idle_ms,
                        [this](net::LineConn& c, const std::string& line) { return process(c, line); });
        },
        options_.server);
    if (!server_->start(error)) {
        server_.reset();
        stop();
        return false;
    }
    return true;
}

void RouterServer::stop() {
    stopping_ = true;
    if (server_) server_->stop();  // client handlers finish first
    {
        std::lock_guard<std::mutex> lock(monitor_mu_);
        monitor_stop_ = true;
    }
    monitor_cv_.notify_all();
    if (monitor_.joinable()) monitor_.join();
    for (auto& peer : peers_) peer->close_idle();
}

int RouterServer::run(const std::atomic<bool>& stop_requested) {
    std::string error;
    if (!start(&error)) {
        std::cerr << "Router: " << error << '\n';
        return 1;
    }
    std::cout << "Router listening on " << host_ << ":" << port() << " (rf=" << rf_ << " w=" << w_
              << " r=" << r_ << ", " << peers_.size() << " nodes)" << std::endl;
    while (!stop_requested.load()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::cout << "Router shutting down" << std::endl;
    stop();
    return 0;
}

// ---------------------------------------------------------------- failure detection

void RouterServer::monitor_loop() {
    std::unique_lock<std::mutex> lock(monitor_mu_);
    while (!monitor_stop_) {
        monitor_cv_.wait_for(lock, std::chrono::milliseconds(options_.health_interval_ms),
                             [this] { return monitor_stop_; });
        if (monitor_stop_) break;
        lock.unlock();

        for (auto& peer : peers_) peer->call("PING");  // success/failure feeds the health state
        if (options_.auto_repair) {
            for (size_t i = 0; i < peers_.size() && !stopping_.load(); ++i) {
                if (peers_[i]->is_up() && peers_[i]->needs_repair()) run_repair(i);
            }
        }
        lock.lock();
    }
}

// ---------------------------------------------------------------- data path

bool RouterServer::push_entry(Peer& peer, const std::string& key, const Entry& entry) {
    const std::string request = entry.tombstone ? protocol::make_tomb(key, entry.version)
                                                : protocol::make_put(key, entry.value, entry.version);
    auto response = peer.call(request);
    if (response && *response == "OK") return true;
    peer.mark_needs_repair();
    return false;
}

std::string RouterServer::coordinate_write(const std::string& key, const std::string* value) {
    if (const char* bad = limits::validate(key, value)) return std::string("ERR|") + bad;

    const auto replicas = ring_.replica_indices(key, rf_);
    size_t live = 0;
    for (size_t i : replicas) live += peers_[i]->is_up() ? 1 : 0;
    if (live < w_) {
        for (size_t i : replicas) peers_[i]->mark_needs_repair();
        return "ERR|unavailable";  // refuse up front: nothing was written
    }

    const uint64_t version = clock_.next();
    const std::string request = value != nullptr ? protocol::make_put(key, *value, version)
                                                 : protocol::make_tomb(key, version);
    size_t acks = 0;
    for (size_t i : replicas) {
        Peer& peer = *peers_[i];
        if (!peer.is_up()) {
            peer.mark_needs_repair();  // it will miss this write; repair it when it returns
            continue;
        }
        auto response = peer.call(request);
        if (response && *response == "OK") {
            ++acks;
        } else {
            peer.mark_needs_repair();
        }
    }
    return acks >= w_ ? "OK" : "ERR|quorum_failed";  // may have reached some replicas
}

RouterServer::ReadOutcome RouterServer::coordinate_read(const std::string& key) {
    const auto replicas = ring_.replica_indices(key, rf_);
    const std::string request = protocol::make_getv(key);

    std::vector<Responder> answers;
    for (size_t i : replicas) {
        Peer& peer = *peers_[i];
        if (!peer.is_up()) continue;
        auto response = peer.call(request);
        if (!response) continue;
        auto parts = protocol::split(*response);
        if (!parts || parts->empty()) continue;
        if ((*parts)[0] == "MISSING") {
            answers.push_back({i, std::nullopt});
        } else if ((*parts)[0] == "ENTRY" && parts->size() == 4) {
            auto version = protocol::parse_u64((*parts)[1]);
            if (!version) continue;
            Entry e;
            e.version = *version;
            e.tombstone = (*parts)[2] == "T";
            e.value = (*parts)[3];
            answers.push_back({i, std::move(e)});
        }
    }

    ReadOutcome outcome;
    if (answers.size() < r_) return outcome;  // not enough replicas answered: say so, don't guess
    outcome.ok = true;
    for (const auto& a : answers) {
        if (a.entry && (!outcome.newest || entry_newer(*a.entry, *outcome.newest))) outcome.newest = a.entry;
    }
    if (outcome.newest) {
        clock_.observe(outcome.newest->version);
        for (const auto& a : answers) {  // read repair
            if (!a.entry || entry_newer(*outcome.newest, *a.entry)) push_entry(*peers_[a.node], key, *outcome.newest);
        }
    }
    return outcome;
}

// ---------------------------------------------------------------- anti-entropy

RepairResult RouterServer::repair() { return run_repair(std::nullopt); }

RepairResult RouterServer::run_repair(std::optional<size_t> target) {
    std::lock_guard<std::mutex> guard(repair_mu_);
    RepairResult result;
    const size_t n = peers_.size();
    // Cleared first so that any failure below can set it again.
    if (target) peers_[*target]->clear_needs_repair();
    const auto fail = [&]() {
        if (target) peers_[*target]->mark_needs_repair();
        return result;
    };

    // 1. Gather every node's view: key -> (entry per node).
    std::unordered_map<std::string, std::vector<std::optional<Entry>>> table;
    for (size_t i = 0; i < n; ++i) {
        if (!peers_[i]->is_up()) continue;
        bool saw_end = false, malformed = false;
        const bool streamed = peers_[i]->stream("SCAN", [&](const std::string& line) {
            auto parts = protocol::split(line);
            if (!parts || parts->empty()) return malformed = true, false;
            if ((*parts)[0] == "END") return saw_end = true, false;
            auto version = protocol::parse_u64(parts->size() == 5 ? (*parts)[2] : "");
            if ((*parts)[0] != "ROW" || !version) return malformed = true, false;
            Entry e;
            e.version = *version;
            e.tombstone = (*parts)[3] == "T";
            e.value = (*parts)[4];
            auto& row = table[(*parts)[1]];
            if (row.empty()) row.resize(n);
            row[i] = std::move(e);
            return true;
        });
        if (!streamed || !saw_end || malformed) return fail();
    }

    // 2. For every key, bring each live replica up to the newest entry any replica has.
    bool all_ok = true;
    for (const auto& [key, row] : table) {
        if (stopping_.load()) return fail();
        const auto replicas = ring_.replica_indices(key, rf_);
        if (target && std::find(replicas.begin(), replicas.end(), *target) == replicas.end()) continue;
        ++result.keys_examined;

        const Entry* newest = nullptr;
        for (size_t j : replicas) {
            if (row[j] && (!newest || entry_newer(*row[j], *newest))) newest = &*row[j];
        }
        if (newest == nullptr) continue;
        for (size_t j : replicas) {
            if (!peers_[j]->is_up()) continue;  // flagged on its way back up instead
            if (row[j] && !entry_newer(*newest, *row[j])) continue;
            if (push_entry(*peers_[j], key, *newest)) ++result.pushed;
            else all_ok = false;
        }
    }
    result.ok = all_ok;
    if (!all_ok && target) peers_[*target]->mark_needs_repair();
    return result;
}

// ---------------------------------------------------------------- client commands

bool RouterServer::process(net::LineConn& conn, const std::string& line) {
    auto parts = protocol::split(line);
    if (!parts) return conn.write_all("ERR|bad_escape\n");
    if (parts->empty() || (*parts)[0].empty()) return conn.write_all("ERR|bad_command\n");
    return conn.write_all(execute(*parts) + "\n");
}

std::string RouterServer::execute(const std::vector<std::string>& p) {
    const std::string& cmd = p[0];

    if (cmd == "PING") return "PONG";

    if (cmd == "SET") {
        if (p.size() != 3) return "ERR|usage";
        return coordinate_write(p[1], &p[2]);
    }

    if (cmd == "DELETE") {
        if (p.size() != 2) return "ERR|usage";
        return coordinate_write(p[1], nullptr);  // idempotent: deleting a missing key is OK
    }

    if (cmd == "GET" || cmd == "EXISTS") {
        if (p.size() != 2) return "ERR|usage";
        if (const char* bad = limits::validate(p[1], nullptr)) return std::string("ERR|") + bad;
        const auto outcome = coordinate_read(p[1]);
        if (!outcome.ok) return "ERR|unavailable";  // never answer NOT_FOUND when we could not ask enough replicas
        const bool live = outcome.newest && !outcome.newest->tombstone;
        if (cmd == "EXISTS") return live ? "YES" : "NO";
        return live ? "VALUE|" + protocol::escape(outcome.newest->value) : "NOT_FOUND";
    }

    if (cmd == "STATUS") {
        std::vector<std::string> fields{"STATUS", "rf=" + std::to_string(rf_), "w=" + std::to_string(w_),
                                        "r=" + std::to_string(r_)};
        for (const auto& peer : peers_) {
            fields.push_back(peer->info().host + ":" + std::to_string(peer->info().port) + "=" +
                             (peer->is_up() ? "up" : "down"));
        }
        return protocol::join(fields);
    }

    if (cmd == "REPAIR") {
        const auto r = repair();
        return protocol::join({r.ok ? "OK" : "ERR", "keys=" + std::to_string(r.keys_examined),
                               "pushed=" + std::to_string(r.pushed)});
    }

    return "ERR|unknown_command";
}
