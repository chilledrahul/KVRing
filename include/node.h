#pragma once
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "engine.h"
#include "tcp_server.h"

struct NodeOptions {
    std::string id;
    std::string host = "127.0.0.1";
    int port = 0;  // 0 = pick a free port (see NodeServer::port())
    EngineOptions engine;
    TcpServer::Options server;
};

// One storage node: a durable Engine behind a TCP line protocol.
//
// Client commands:  PING | SET|k|v | GET|k | DELETE|k | EXISTS|k
// Replication:      PUT|k|v|version | TOMB|k|version | GETV|k | SCAN | INFO
// (the router speaks the replication commands; they are idempotent and version-ordered)
class NodeServer {
public:
    explicit NodeServer(NodeOptions options);
    ~NodeServer();
    NodeServer(const NodeServer&) = delete;
    NodeServer& operator=(const NodeServer&) = delete;

    // Recovers durable state first, then starts listening (so a node never serves before
    // it has replayed its log). Returns false and fills *error on failure.
    bool start(std::string* error = nullptr);
    void stop();                       // graceful, idempotent
    int run(const std::atomic<bool>& stop_requested);  // CLI entry: start, block, stop
    int port() const { return server_ ? server_->port() : 0; }
    Engine& engine() { return engine_; }
    size_t active_connections() const { return server_ ? server_->active_connections() : 0; }
    uint64_t accepted_connections() const { return server_ ? server_->accepted_total() : 0; }

private:
    bool process(net::LineConn& conn, const std::string& line);
    std::string execute(const std::vector<std::string>& parts);
    bool scan(net::LineConn& conn);

    NodeOptions options_;
    Engine engine_;
    std::unique_ptr<TcpServer> server_;
    bool started_ = false;
};
