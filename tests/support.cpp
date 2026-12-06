#include "support.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <thread>

#include "protocol.h"

namespace fs = std::filesystem;

namespace support {

TempDir::TempDir() {
    std::string pattern = (fs::temp_directory_path() / "kvring-test-XXXXXX").string();
    std::vector<char> buf(pattern.begin(), pattern.end());
    buf.push_back('\0');
    if (::mkdtemp(buf.data()) == nullptr) throw std::runtime_error("mkdtemp failed");
    path_ = buf.data();
}

TempDir::~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
}

bool wait_until(const std::function<bool()>& pred, int timeout_ms, int step_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
    }
    return pred();
}

Conn::Conn(int port) : conn_(net::connect_to("127.0.0.1", port, 2000, 5000)) {}

std::string Conn::call(const std::string& line, int timeout_ms) {
    std::string response;
    if (!conn_.write_all(line + "\n")) return "<io-error>";
    if (conn_.read_line(response, timeout_ms) != net::LineConn::Read::Line) return "<io-error>";
    return response;
}

std::string rpc(int port, const std::string& line, int timeout_ms) {
    Conn c(port);
    if (!c.ok()) return "<io-error>";
    return c.call(line, timeout_ms);
}

std::optional<Entry> getv(int port, const std::string& key) {
    const std::string response = rpc(port, protocol::make_getv(key));
    auto parts = protocol::split(response);
    if (!parts || parts->empty() || (*parts)[0] != "ENTRY" || parts->size() != 4) return std::nullopt;
    Entry e;
    e.version = protocol::parse_u64((*parts)[1]).value_or(0);
    e.tombstone = (*parts)[2] == "T";
    e.value = (*parts)[3];
    return e;
}

std::map<std::string, Entry> scan(int port) {
    std::map<std::string, Entry> out;
    Conn c(port);
    if (!c.ok() || !c.send_raw("SCAN\n")) return out;
    std::string line;
    while (c.read(line, 5000) == net::LineConn::Read::Line) {
        auto parts = protocol::split(line);
        if (!parts || parts->empty()) break;
        if ((*parts)[0] == "END") break;
        if ((*parts)[0] != "ROW" || parts->size() != 5) break;
        Entry e;
        e.version = protocol::parse_u64((*parts)[2]).value_or(0);
        e.tombstone = (*parts)[3] == "T";
        e.value = (*parts)[4];
        out[(*parts)[1]] = std::move(e);
    }
    return out;
}

std::string put(int port, const std::string& key, const std::string& value, uint64_t version) {
    return rpc(port, protocol::make_put(key, value, version));
}

std::string tomb(int port, const std::string& key, uint64_t version) {
    return rpc(port, protocol::make_tomb(key, version));
}

NodeOptions node_options(const std::string& dir, const std::string& id) {
    NodeOptions o;
    o.id = id;
    o.host = "127.0.0.1";
    o.port = 0;
    o.engine.dir = dir;
    o.engine.wal.log = [](const std::string&) {};
    return o;
}

RouterOptions fast_router_options() {
    RouterOptions o;
    o.health_interval_ms = 40;
    o.fail_threshold = 2;
    o.connect_timeout_ms = 300;
    o.io_timeout_ms = 1500;
    return o;
}

TestCluster::TestCluster(ClusterConfig config) : config_(std::move(config)) {
    nodes_.resize(config_.nodes);
    ports_.assign(config_.nodes, 0);
    for (size_t i = 0; i < config_.nodes; ++i) start_node(i);
    if (config_.start_router) start_router();
}

TestCluster::~TestCluster() {
    stop_router();
    for (size_t i = 0; i < nodes_.size(); ++i) stop_node(i);
}

void TestCluster::start_node(size_t i) {
    if (nodes_[i]) return;
    NodeOptions o = node_options(node_dir(i), "n" + std::to_string(i));
    o.port = ports_[i];  // 0 the first time, then the remembered port on restarts
    o.server.idle_timeout_ms = config_.node_idle_timeout_ms;
    auto node = std::make_unique<NodeServer>(o);
    std::string error;
    if (!node->start(&error)) throw std::runtime_error("node start failed: " + error);
    ports_[i] = node->port();
    nodes_[i] = std::move(node);
}

void TestCluster::stop_node(size_t i) {
    if (nodes_[i]) {
        nodes_[i]->stop();
        nodes_[i].reset();
    }
}

std::vector<NodeInfo> TestCluster::infos() const {
    std::vector<NodeInfo> v;
    for (size_t i = 0; i < ports_.size(); ++i) {
        v.push_back({"127.0.0.1:" + std::to_string(ports_[i]) + "#" + std::to_string(i), "127.0.0.1", ports_[i]});
    }
    return v;
}

void TestCluster::start_router() {
    if (router_) return;
    auto router = std::make_unique<RouterServer>("127.0.0.1", router_port_, infos(), config_.router);
    std::string error;
    if (!router->start(&error)) throw std::runtime_error("router start failed: " + error);
    router_port_ = router->port();
    router_ = std::move(router);
}

void TestCluster::stop_router() {
    if (router_) {
        router_->stop();
        router_.reset();
    }
}

bool TestCluster::wait_router_sees(size_t i, bool up, int timeout_ms) {
    return wait_until([&] { return router_->node_up(i) == up; }, timeout_ms);
}

}  // namespace support
