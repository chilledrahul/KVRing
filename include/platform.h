#pragma once
#include <atomic>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "limits.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace net {

#ifdef _WIN32
using native_t = SOCKET;
inline constexpr native_t kInvalid = INVALID_SOCKET;
#else
using native_t = int;
inline constexpr native_t kInvalid = -1;
#endif

bool init();     // WSAStartup on Windows, no-op elsewhere
void cleanup();

// Owning, move-only socket handle: the descriptor is always closed exactly once.
class Socket {
public:
    Socket() = default;
    explicit Socket(native_t fd) : fd_(fd) {}
    Socket(Socket&& other) noexcept : fd_(other.release()) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = other.release();
        }
        return *this;
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { reset(); }

    bool valid() const { return fd_ != kInvalid; }
    native_t get() const { return fd_; }
    native_t release() {
        native_t f = fd_;
        fd_ = kInvalid;
        return f;
    }
    void reset();

private:
    native_t fd_ = kInvalid;
};

// Waits up to timeout_ms for the descriptor to become readable (or to report an error/hangup,
// which the following recv() will surface). Returns false on timeout.
bool wait_readable(native_t fd, int timeout_ms);

// TCP connect with a bounded connect time. io_timeout_ms bounds each blocking send().
Socket connect_to(const std::string& host, int port, int connect_timeout_ms = 1000,
                  int io_timeout_ms = 5000);

// Binds and listens. Pass port 0 to let the OS choose; the chosen port is written to
// *bound_port. The returned listener is non-blocking (use wait_readable + accept_on).
Socket listen_on(const std::string& host, int port, int backlog = 128, int* bound_port = nullptr);

// Accepts one pending connection; returns an invalid socket if none is ready.
Socket accept_on(const Socket& listener, int io_timeout_ms = 5000);

// Buffered, line-oriented connection. Replaces v1's one-syscall-per-byte reads.
//  * read_line() bounds line length, supports an idle timeout and cooperative cancellation
//    (polls in short slices, so no other thread ever has to touch the descriptor).
//  * write_all() never raises SIGPIPE: it reports failure instead of killing the process.
class LineConn {
public:
    enum class Read { Line, Eof, Timeout, TooLong, Cancelled, Error };

    explicit LineConn(Socket socket, size_t max_line = limits::kMaxLineBytes)
        : sock_(std::move(socket)), max_line_(max_line) {}

    // timeout_ms < 0 waits forever. A trailing '\r' is stripped from the line.
    Read read_line(std::string& out, int timeout_ms, const std::atomic<bool>* cancel = nullptr);
    bool write_all(std::string_view data);
    bool valid() const { return sock_.valid(); }
    void close() { sock_.reset(); }
    size_t buffered() const { return buf_.size() - pos_; }

private:
    Socket sock_;
    std::string buf_;
    size_t pos_ = 0;
    size_t max_line_;
};

}  // namespace net
