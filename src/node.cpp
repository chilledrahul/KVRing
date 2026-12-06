#include "node.h"

#include <chrono>
#include <exception>
#include <iostream>
#include <thread>

#include "limits.h"
#include "protocol.h"

namespace {

const char* status_reply(Engine::Status s) {
    switch (s) {
        case Engine::Status::Applied:
        case Engine::Status::Ignored: return "OK";  // idempotent: "already have it" is success
        case Engine::Status::Invalid: return "ERR|too_large";
        case Engine::Status::IoError: return "ERR|wal_failed";
    }
    return "ERR|internal";
}

}  // namespace

NodeServer::NodeServer(NodeOptions options) : options_(std::move(options)), engine_(options_.engine) {}

NodeServer::~NodeServer() { stop(); }

bool NodeServer::start(std::string* error) {
    try {
        engine_.open();
    } catch (const std::exception& e) {
        if (error) *error = std::string("recovery failed: ") + e.what();
        return false;
    }
    server_ = std::make_unique<TcpServer>(
        options_.host, options_.port,
        [this](net::LineConn& conn, const std::atomic<bool>& stopping, int idle_ms) {
            serve_lines(conn, stopping, idle_ms,
                        [this](net::LineConn& c, const std::string& line) { return process(c, line); });
        },
        options_.server);
    if (!server_->start(error)) {
        server_.reset();
        engine_.close();
        return false;
    }
    started_ = true;
    return true;
}

void NodeServer::stop() {
    if (server_) server_->stop();  // joins every connection thread before the engine goes away
    engine_.close();
    started_ = false;
}

int NodeServer::run(const std::atomic<bool>& stop_requested) {
    std::string error;
    if (!start(&error)) {
        std::cerr << "Node " << options_.id << ": " << error << '\n';
        return 1;
    }
    const auto stats = engine_.stats();
    std::cout << "Node " << options_.id << " listening on " << options_.host << ":" << port()
              << " (" << stats.live_keys << " keys recovered, " << stats.tombstones << " tombstones, "
              << stats.recovery.wal_records << " log records";
    if (stats.recovery.tail_truncated) {
        std::cout << ", truncated " << stats.recovery.truncated_bytes << " damaged tail byte(s)";
    }
    std::cout << ")" << std::endl;
    while (!stop_requested.load()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::cout << "Node " << options_.id << " shutting down" << std::endl;
    stop();
    return 0;
}

bool NodeServer::process(net::LineConn& conn, const std::string& line) {
    auto parts = protocol::split(line);
    if (!parts) return conn.write_all("ERR|bad_escape\n");
    if (parts->empty() || (*parts)[0].empty()) return conn.write_all("ERR|bad_command\n");
    if ((*parts)[0] == "SCAN") {
        if (parts->size() != 1) return conn.write_all("ERR|usage\n");
        return scan(conn);
    }
    return conn.write_all(execute(*parts) + "\n");
}

std::string NodeServer::execute(const std::vector<std::string>& p) {
    const std::string& cmd = p[0];

    if (cmd == "PING") return "PONG";

    if (cmd == "SET") {
        if (p.size() != 3) return "ERR|usage";
        if (const char* bad = limits::validate(p[1], &p[2])) return std::string("ERR|") + bad;
        return status_reply(engine_.put(p[1], p[2]));
    }

    if (cmd == "GET") {
        if (p.size() != 2) return "ERR|usage";
        auto value = engine_.get(p[1]);
        return value ? "VALUE|" + protocol::escape(*value) : "NOT_FOUND";
    }

    if (cmd == "DELETE") {
        if (p.size() != 2) return "ERR|usage";
        if (limits::validate(p[1], nullptr)) return std::string("ERR|") + limits::validate(p[1], nullptr);
        if (!engine_.get(p[1])) return "NOT_FOUND";
        const auto status = engine_.remove(p[1]);
        return status == Engine::Status::Applied || status == Engine::Status::Ignored ? "OK" : status_reply(status);
    }

    if (cmd == "EXISTS") {
        if (p.size() != 2) return "ERR|usage";
        return engine_.get(p[1]) ? "YES" : "NO";
    }

    // --- replication commands (idempotent, carry an explicit version) ---
    if (cmd == "PUT") {
        if (p.size() != 4) return "ERR|usage";
        auto version = protocol::parse_u64(p[3]);
        if (!version || *version == 0) return "ERR|bad_version";
        if (const char* bad = limits::validate(p[1], &p[2])) return std::string("ERR|") + bad;
        return status_reply(engine_.put(p[1], p[2], *version));
    }

    if (cmd == "TOMB") {
        if (p.size() != 3) return "ERR|usage";
        auto version = protocol::parse_u64(p[2]);
        if (!version || *version == 0) return "ERR|bad_version";
        if (const char* bad = limits::validate(p[1], nullptr)) return std::string("ERR|") + bad;
        return status_reply(engine_.remove(p[1], *version));
    }

    if (cmd == "GETV") {
        if (p.size() != 2) return "ERR|usage";
        auto entry = engine_.get_entry(p[1]);
        if (!entry) return "MISSING";
        return protocol::join({"ENTRY", std::to_string(entry->version), entry->tombstone ? "T" : "V", entry->value});
    }

    if (cmd == "INFO") {
        const auto s = engine_.stats();
        return protocol::join({"INFO", "id=" + options_.id, "keys=" + std::to_string(s.live_keys),
                               "tombstones=" + std::to_string(s.tombstones),
                               "wal_seq=" + std::to_string(s.wal_seq), "wal_bytes=" + std::to_string(s.wal_bytes),
                               "wal_healthy=" + std::string(s.wal_healthy ? "1" : "0"),
                               "checkpoints=" + std::to_string(s.checkpoints),
                               "recovered_records=" + std::to_string(s.recovery.wal_records + s.recovery.snapshot_records),
                               "truncated_bytes=" + std::to_string(s.recovery.truncated_bytes)});
    }

    return "ERR|unknown_command";
}

// Streams every entry (including tombstones) as ROW lines, then END|<count>. Shards are
// copied one at a time so no lock is held while writing to the network.
bool NodeServer::scan(net::LineConn& conn) {
    size_t count = 0;
    std::string batch;
    for (size_t shard = 0; shard < KVStore::kShards; ++shard) {
        for (const auto& [key, entry] : engine_.store().snapshot_shard(shard)) {
            batch += protocol::join({"ROW", key, std::to_string(entry.version), entry.tombstone ? "T" : "V", entry.value});
            batch += '\n';
            ++count;
            if (batch.size() >= 64 * 1024) {
                if (!conn.write_all(batch)) return false;
                batch.clear();
            }
        }
    }
    batch += "END|" + std::to_string(count) + "\n";
    return conn.write_all(batch);
}
