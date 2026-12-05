#pragma once
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "entry.h"
#include "hash_ring.h"
#include "node.h"
#include "platform.h"
#include "router.h"

namespace support {

// Unique scratch directory removed on destruction.
class TempDir {
public:
    TempDir();
    ~TempDir();
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    const std::string& path() const { return path_; }
    std::string sub(const std::string& name) const { return path_ + "/" + name; }

private:
    std::string path_;
};

bool wait_until(const std::function<bool()>& pred, int timeout_ms = 5000, int step_ms = 10);

// A persistent test connection (request/response).
class Conn {
public:
    explicit Conn(int port);
    bool ok() const { return conn_.valid(); }
    std::string call(const std::string& line, int timeout_ms = 3000);  // "<io-error>" on failure
    bool send_raw(const std::string& bytes) { return conn_.write_all(bytes); }
    net::LineConn::Read read(std::string& out, int timeout_ms = 3000) { return conn_.read_line(out, timeout_ms); }

private:
    net::LineConn conn_;
};

// One-shot request on a fresh connection.
std::string rpc(int port, const std::string& line, int timeout_ms = 3000);

// Node-level helpers (talk the internal protocol directly to a node).
std::optional<Entry> getv(int port, const std::string& key);       // nullopt = MISSING
std::map<std::string, Entry> scan(int port);                        // full dump incl. tombstones
std::string put(int port, const std::string& key, const std::string& value, uint64_t version);
std::string tomb(int port, const std::string& key, uint64_t version);

// Node options with quiet logging.
NodeOptions node_options(const std::string& dir, const std::string& id = "test");
RouterOptions fast_router_options();

struct ClusterConfig {
    size_t nodes = 3;
    RouterOptions router = fast_router_options();
    int node_idle_timeout_ms = 60000;
    bool start_router = true;
};

// N in-process nodes + an in-process router, each on an ephemeral 127.0.0.1 port. Nodes can
// be stopped and restarted (same port, same data directory) to simulate failures.
class TestCluster {
public:
    explicit TestCluster(ClusterConfig config = {});
    ~TestCluster();

    void start_node(size_t i);
    void stop_node(size_t i);
    bool running(size_t i) const { return nodes_[i] != nullptr; }
    NodeServer& node(size_t i) { return *nodes_[i]; }
    int node_port(size_t i) const { return ports_[i]; }
    std::string node_dir(size_t i) const { return dir_.sub("node" + std::to_string(i)); }
    std::vector<NodeInfo> infos() const;

    void start_router();
    void stop_router();
    RouterServer& router() { return *router_; }
    int router_port() const { return router_port_; }
    std::string cmd(const std::string& line) { return rpc(router_port_, line); }

    // Waits until the router's health state for node i matches `up`.
    bool wait_router_sees(size_t i, bool up, int timeout_ms = 5000);

private:
    ClusterConfig config_;
    TempDir dir_;
    std::vector<std::unique_ptr<NodeServer>> nodes_;
    std::vector<int> ports_;
    std::unique_ptr<RouterServer> router_;
    int router_port_ = 0;
};

}  // namespace support
