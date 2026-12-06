#include <utility>

#include "peer.h"

void Peer::record_success() {
    failures_ = 0;
    if (!up_.exchange(true)) needs_repair_ = true;  // down -> up: it may have missed writes
}

void Peer::record_failure() {
    if (failures_.fetch_add(1) + 1 >= options_.fail_threshold) up_ = false;
}

std::optional<net::LineConn> Peer::acquire(bool& from_pool) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!idle_.empty()) {
            net::LineConn conn = std::move(idle_.back());
            idle_.pop_back();
            from_pool = true;
            return conn;
        }
    }
    from_pool = false;
    net::Socket s = net::connect_to(info_.host, info_.port, options_.connect_timeout_ms, options_.io_timeout_ms);
    if (!s.valid()) return std::nullopt;
    return net::LineConn(std::move(s));
}

void Peer::release(net::LineConn&& conn) {
    if (conn.buffered() != 0) return;  // unexpected leftover bytes: don't reuse a desynchronised stream
    std::lock_guard<std::mutex> lock(mu_);
    if (idle_.size() < options_.max_idle) idle_.push_back(std::move(conn));
}

void Peer::close_idle() {
    std::lock_guard<std::mutex> lock(mu_);
    idle_.clear();
}

std::optional<std::string> Peer::call(const std::string& request) {
    const std::string wire = request + "\n";
    // At most two attempts: a pooled connection may have been closed by the node (idle
    // timeout, restart); retrying once on a fresh connection is safe because requests are
    // idempotent. A fresh connection that fails is a real failure.
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool from_pool = false;
        auto conn = acquire(from_pool);
        if (!conn) break;
        std::string response;
        if (conn->write_all(wire) &&
            conn->read_line(response, options_.io_timeout_ms) == net::LineConn::Read::Line) {
            release(std::move(*conn));
            record_success();
            return response;
        }
        if (!from_pool) break;
    }
    record_failure();
    return std::nullopt;
}

bool Peer::stream(const std::string& request, const std::function<bool(const std::string&)>& on_line) {
    net::Socket s = net::connect_to(info_.host, info_.port, options_.connect_timeout_ms, options_.io_timeout_ms);
    if (!s.valid()) {
        record_failure();
        return false;
    }
    net::LineConn conn(std::move(s));
    if (!conn.write_all(request + "\n")) {
        record_failure();
        return false;
    }
    std::string line;
    for (;;) {
        if (conn.read_line(line, options_.io_timeout_ms) != net::LineConn::Read::Line) {
            record_failure();
            return false;
        }
        if (!on_line(line)) {
            record_success();
            return true;
        }
    }
}
