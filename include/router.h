#pragma once
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "entry.h"
#include "hash_ring.h"
#include "hlc.h"
#include "peer.h"
#include "tcp_server.h"

struct RouterOptions {
    size_t rf = 3;  // replication factor (capped at the number of nodes)
    size_t w = 0;   // replicas that must acknowledge a write; 0 = majority of rf
    size_t r = 0;   // replicas that must answer a read;       0 = majority of rf
    size_t vnodes = 128;
    int health_interval_ms = 500;
    int fail_threshold = 2;
    int connect_timeout_ms = 300;
    int io_timeout_ms = 2000;
    size_t pool_size = 8;
    bool auto_repair = true;  // repair a node automatically after it rejoins
    TcpServerOptions server;
};

struct RepairResult {
    bool ok = false;           // false if any scan or push failed (the node stays flagged)
    size_t keys_examined = 0;
    size_t pushed = 0;         // entries sent to replicas that were missing/stale
};

// Stateless coordinator in front of the storage nodes.
//
//  * Placement:    consistent-hash ring picks `rf` replicas per key.
//  * Writes:       the router stamps a version (hybrid logical clock) and sends the write to
//                  every replica that is up; success needs `w` acknowledgements.
//  * Reads:        ask every live replica, require `r` answers, return the newest entry.
//                  Replicas that were stale or missing are fixed on the spot (read repair).
//  * Failures:     a monitor pings nodes; consecutive failures mark a node down. Requests skip
//                  down nodes (no per-request health check). When a node returns, or a write to
//                  it failed, it is flagged and brought back in sync (anti-entropy scan/push).
//  * Consistency:  with w + r > rf and one router, a read observes every acknowledged write.
//                  A write that fails after reaching some replicas may still become visible
//                  later (outcome unknown, as in any quorum system).
class RouterServer {
public:
    // Throws std::invalid_argument for an impossible configuration.
    RouterServer(std::string host, int port, std::vector<NodeInfo> nodes, RouterOptions options = {});
    ~RouterServer();
    RouterServer(const RouterServer&) = delete;
    RouterServer& operator=(const RouterServer&) = delete;

    bool start(std::string* error = nullptr);
    void stop();
    int run(const std::atomic<bool>& stop_requested);
    int port() const { return server_ ? server_->port() : 0; }

    RepairResult repair();  // full anti-entropy pass over every key (also: REPAIR command)

    size_t rf() const { return rf_; }
    size_t write_quorum() const { return w_; }
    size_t read_quorum() const { return r_; }
    size_t node_count() const { return peers_.size(); }
    bool node_up(size_t index) const { return peers_.at(index)->is_up(); }

private:
    struct Responder {
        size_t node;
        std::optional<Entry> entry;  // nullopt = node answered "MISSING"
    };
    struct ReadOutcome {
        bool ok = false;
        std::optional<Entry> newest;
    };

    bool process(net::LineConn& conn, const std::string& line);
    std::string execute(const std::vector<std::string>& parts);
    std::string coordinate_write(const std::string& key, const std::string* value);
    ReadOutcome coordinate_read(const std::string& key);
    bool push_entry(Peer& peer, const std::string& key, const Entry& entry);
    RepairResult run_repair(std::optional<size_t> target);
    void monitor_loop();

    const std::string host_;
    const int port_;
    const RouterOptions options_;
    HashRing ring_;  // immutable after construction
    std::vector<std::unique_ptr<Peer>> peers_;  // same order as ring_.nodes()
    size_t rf_ = 1, w_ = 1, r_ = 1;
    HybridClock clock_;

    std::unique_ptr<TcpServer> server_;
    std::mutex repair_mu_;  // one repair at a time

    std::thread monitor_;
    std::mutex monitor_mu_;
    std::condition_variable monitor_cv_;
    bool monitor_stop_ = false;
    std::atomic<bool> stopping_{false};
};
