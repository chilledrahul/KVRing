#include "tcp_server.h"

#include <chrono>
#include <exception>
#include <iostream>
#include <system_error>
#include <utility>

TcpServer::TcpServer(std::string host, int port, Handler handler, Options options)
    : host_(std::move(host)),
      requested_port_(port),
      handler_(std::move(handler)),
      options_(options) {}

TcpServer::~TcpServer() { stop(); }

bool TcpServer::start(std::string* error) {
    int bound = 0;
    listener_ = net::listen_on(host_, requested_port_, 128, &bound);
    if (!listener_.valid()) {
        if (error) *error = "failed to listen on " + host_ + ":" + std::to_string(requested_port_);
        return false;
    }
    bound_port_ = bound;
    stopping_ = false;
    acceptor_ = std::thread(&TcpServer::accept_loop, this);
    return true;
}

void TcpServer::stop() {
    stopping_ = true;
    if (acceptor_.joinable()) acceptor_.join();
    listener_.reset();
    reap(/*all=*/true);
}

size_t TcpServer::active_connections() const {
    std::lock_guard<std::mutex> lock(mu_);
    size_t n = 0;
    for (const auto& w : workers_) {
        if (!w->done.load()) ++n;
    }
    return n;
}

void TcpServer::reap(bool all) {
    std::list<std::unique_ptr<Worker>> finished;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto it = workers_.begin(); it != workers_.end();) {
            if (all || (*it)->done.load()) {
                finished.push_back(std::move(*it));
                it = workers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Join outside the lock; workers observe stopping_ within one poll slice.
    for (auto& w : finished) {
        if (w->thread.joinable()) w->thread.join();
    }
}

void TcpServer::accept_loop() {
    while (!stopping_.load()) {
        reap(/*all=*/false);
        if (!net::wait_readable(listener_.get(), 100)) continue;

        net::Socket client = net::accept_on(listener_);
        if (!client.valid()) {
            // e.g. EMFILE: don't spin hot while the condition persists.
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        ++accepted_;
        net::LineConn conn(std::move(client));
        if (active_connections() >= options_.max_connections) {
            conn.write_all("ERR|busy\n");
            continue;  // conn closes on scope exit
        }

        auto worker = std::make_unique<Worker>();
        Worker* raw = worker.get();
        try {
            worker->thread = std::thread([this, raw, c = std::move(conn)]() mutable {
                try {
                    handler_(c, stopping_, options_.idle_timeout_ms);
                } catch (const std::exception& e) {
                    std::cerr << "connection handler error: " << e.what() << '\n';
                } catch (...) {
                    std::cerr << "connection handler error: unknown exception\n";
                }
                c.close();
                raw->done = true;
            });
        } catch (const std::system_error& e) {
            std::cerr << "could not start connection thread: " << e.what() << '\n';
            continue;  // the moved-from lambda state (and socket) is destroyed here
        }
        std::lock_guard<std::mutex> lock(mu_);
        workers_.push_back(std::move(worker));
    }
}

void serve_lines(net::LineConn& conn, const std::atomic<bool>& stopping, int idle_timeout_ms,
                 const std::function<bool(net::LineConn&, const std::string&)>& fn) {
    std::string line;
    for (;;) {
        switch (conn.read_line(line, idle_timeout_ms, &stopping)) {
            case net::LineConn::Read::Line:
                if (!fn(conn, line)) return;
                break;
            case net::LineConn::Read::TooLong:
                conn.write_all("ERR|line_too_long\n");
                return;
            default:
                return;  // EOF, idle timeout, cancel, or error: just close
        }
    }
}
