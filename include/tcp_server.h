#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "platform.h"

// Thread-per-connection TCP server with *managed* lifetimes:
//  * every connection thread is tracked and joined (v1 detached them and leaked on shutdown),
//  * the number of simultaneous connections is bounded,
//  * stop() is graceful and idempotent: no thread ever touches a descriptor owned by another.
struct TcpServerOptions {
    size_t max_connections = 1024;
    int idle_timeout_ms = 60000;  // a connection silent for this long is closed
};

class TcpServer {
public:
    using Options = TcpServerOptions;
    using Handler = std::function<void(net::LineConn&, const std::atomic<bool>& stopping, int idle_timeout_ms)>;

    TcpServer(std::string host, int port, Handler handler, Options options = {});
    ~TcpServer();
    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    bool start(std::string* error = nullptr);  // bind + listen + spawn the accept thread
    void stop();                               // closes the listener, drains and joins all workers
    int port() const { return bound_port_; }   // valid after start()
    size_t active_connections() const;
    uint64_t accepted_total() const { return accepted_.load(); }  // lifetime count (metrics/tests)

private:
    struct Worker {
        std::thread thread;
        std::atomic<bool> done{false};
    };

    void accept_loop();
    void reap(bool all);

    const std::string host_;
    const int requested_port_;
    const Handler handler_;
    const Options options_;

    net::Socket listener_;
    int bound_port_ = 0;
    std::atomic<bool> stopping_{false};
    std::atomic<uint64_t> accepted_{0};
    std::thread acceptor_;
    mutable std::mutex mu_;  // guards workers_
    std::list<std::unique_ptr<Worker>> workers_;
};

// Standard request loop shared by node and router: reads lines until EOF/idle timeout/stop,
// answers an oversized line with ERR|line_too_long and closes. `fn` returns false to close.
void serve_lines(net::LineConn& conn, const std::atomic<bool>& stopping, int idle_timeout_ms,
                 const std::function<bool(net::LineConn&, const std::string&)>& fn);
