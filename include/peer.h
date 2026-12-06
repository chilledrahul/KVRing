#pragma once
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "hash_ring.h"
#include "platform.h"

struct PeerOptions {
    int connect_timeout_ms = 300;
    int io_timeout_ms = 2000;
    size_t max_idle = 8;
    int fail_threshold = 2;  // consecutive failures before the peer is considered down
};

// The router's handle on one storage node: a small pool of persistent connections (v1
// opened a new TCP connection per request, twice per request with health checks) plus the
// node's health state. Thread-safe.
//
// Every request the router sends is idempotent (versioned PUT/TOMB, GETV, PING), which is
// what makes the transparent retry on a stale pooled connection safe.
class Peer {
public:
    Peer(NodeInfo info, PeerOptions options) : info_(std::move(info)), options_(options) {}

    const NodeInfo& info() const { return info_; }

    // One request, one response line. Updates health: success clears the failure count,
    // failure increments it. nullopt means the node could not be reached or answered late.
    std::optional<std::string> call(const std::string& request);

    // Sends `request` and feeds each response line to on_line until it returns false (the
    // terminal line was seen). Uses a dedicated connection. True only on clean termination.
    bool stream(const std::string& request, const std::function<bool(const std::string&)>& on_line);

    bool is_up() const { return up_.load(); }
    void record_success();
    void record_failure();

    // Set when this node may have missed writes (it was down, or a write to it failed).
    // The router's monitor repairs the node and clears the flag.
    void mark_needs_repair() { needs_repair_ = true; }
    bool needs_repair() const { return needs_repair_.load(); }
    void clear_needs_repair() { needs_repair_ = false; }

    void close_idle();

private:
    std::optional<net::LineConn> acquire(bool& from_pool);
    void release(net::LineConn&& conn);

    NodeInfo info_;
    PeerOptions options_;
    std::mutex mu_;  // guards idle_
    std::vector<net::LineConn> idle_;
    std::atomic<int> failures_{0};
    std::atomic<bool> up_{true};
    std::atomic<bool> needs_repair_{false};
};
