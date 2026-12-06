#include "platform.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <utility>

#ifndef _WIN32
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // Windows has no SIGPIPE; macOS uses SO_NOSIGPIPE (set in configure()).
#endif

namespace net {

namespace {

#ifdef _WIN32
int last_error() { return WSAGetLastError(); }
bool is_interrupted(int e) { return e == WSAEINTR; }
bool is_would_block(int e) { return e == WSAEWOULDBLOCK; }
bool is_in_progress(int e) { return e == WSAEWOULDBLOCK; }
#else
int last_error() { return errno; }
bool is_interrupted(int e) { return e == EINTR; }
bool is_would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
bool is_in_progress(int e) { return e == EINPROGRESS; }
#endif

// > 0 ready, 0 timeout, < 0 error/interrupted.
int poll_one(native_t fd, bool for_write, int timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD p{};
    p.fd = fd;
    p.events = for_write ? POLLWRNORM : POLLRDNORM;
    return ::WSAPoll(&p, 1, timeout_ms);
#else
    pollfd p{};
    p.fd = fd;
    p.events = for_write ? POLLOUT : POLLIN;
    return ::poll(&p, 1, timeout_ms);
#endif
}

void set_nonblocking(native_t fd, bool on) {
#ifdef _WIN32
    u_long mode = on ? 1 : 0;
    ::ioctlsocket(fd, FIONBIO, &mode);
#else
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
#endif
}

void configure(native_t fd, int io_timeout_ms) {
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (io_timeout_ms > 0) {
#ifdef _WIN32
        DWORD ms = static_cast<DWORD>(io_timeout_ms);
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
#else
        timeval tv{};
        tv.tv_sec = io_timeout_ms / 1000;
        tv.tv_usec = (io_timeout_ms % 1000) * 1000;
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    }
}

}  // namespace

bool init() {
#ifdef _WIN32
    WSADATA data{};
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
#else
    return true;
#endif
}

void cleanup() {
#ifdef _WIN32
    WSACleanup();
#endif
}

void Socket::reset() {
    if (fd_ != kInvalid) {
#ifdef _WIN32
        ::closesocket(fd_);
#else
        ::close(fd_);
#endif
        fd_ = kInvalid;
    }
}

bool wait_readable(native_t fd, int timeout_ms) { return poll_one(fd, false, timeout_ms) > 0; }

Socket connect_to(const std::string& host, int port, int connect_timeout_ms, int io_timeout_ms) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    const std::string service = std::to_string(port);
    if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &result) != 0) return Socket();

    Socket connected;
    for (addrinfo* rp = result; rp != nullptr && !connected.valid(); rp = rp->ai_next) {
        Socket s(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
        if (!s.valid()) continue;
        set_nonblocking(s.get(), true);
        if (::connect(s.get(), rp->ai_addr, static_cast<int>(rp->ai_addrlen)) != 0) {
            if (!is_in_progress(last_error())) continue;
            if (poll_one(s.get(), true, connect_timeout_ms) <= 0) continue;
            int err = 0;
            socklen_t len = sizeof(err);
            if (::getsockopt(s.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) != 0 ||
                err != 0) {
                continue;
            }
        }
        set_nonblocking(s.get(), false);
        configure(s.get(), io_timeout_ms);
        connected = std::move(s);
    }
    ::freeaddrinfo(result);
    return connected;
}

Socket listen_on(const std::string& host, int port, int backlog, int* bound_port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* result = nullptr;
    const std::string service = std::to_string(port);
    if (::getaddrinfo(host.empty() ? nullptr : host.c_str(), service.c_str(), &hints, &result) != 0) {
        return Socket();
    }

    Socket listener;
    for (addrinfo* rp = result; rp != nullptr && !listener.valid(); rp = rp->ai_next) {
        Socket s(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
        if (!s.valid()) continue;
#ifndef _WIN32
        int yes = 1;
        ::setsockopt(s.get(), SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
        if (::bind(s.get(), rp->ai_addr, static_cast<int>(rp->ai_addrlen)) != 0) continue;
        if (::listen(s.get(), backlog) != 0) continue;
        listener = std::move(s);
    }
    ::freeaddrinfo(result);
    if (!listener.valid()) return listener;

    set_nonblocking(listener.get(), true);
    if (bound_port != nullptr) {
        sockaddr_storage addr{};
        socklen_t len = sizeof(addr);
        *bound_port = 0;
        if (::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            if (addr.ss_family == AF_INET) {
                *bound_port = ntohs(reinterpret_cast<sockaddr_in*>(&addr)->sin_port);
            } else if (addr.ss_family == AF_INET6) {
                *bound_port = ntohs(reinterpret_cast<sockaddr_in6*>(&addr)->sin6_port);
            }
        }
    }
    return listener;
}

Socket accept_on(const Socket& listener, int io_timeout_ms) {
    native_t fd = ::accept(listener.get(), nullptr, nullptr);
    if (fd == kInvalid) return Socket();
    Socket s(fd);
    set_nonblocking(s.get(), false);  // some platforms inherit O_NONBLOCK from the listener
    configure(s.get(), io_timeout_ms);
    return s;
}

LineConn::Read LineConn::read_line(std::string& out, int timeout_ms, const std::atomic<bool>* cancel) {
    using clock = std::chrono::steady_clock;
    out.clear();
    const auto deadline = clock::now() + std::chrono::milliseconds(std::max(timeout_ms, 0));
    constexpr int kSliceMs = 100;  // how often we re-check `cancel` while idle

    for (;;) {
        const size_t nl = buf_.find('\n', pos_);
        if (nl != std::string::npos) {
            size_t len = nl - pos_;
            if (len > max_line_) return Read::TooLong;
            out.assign(buf_, pos_, len);
            if (!out.empty() && out.back() == '\r') out.pop_back();
            pos_ = nl + 1;
            if (pos_ == buf_.size()) {
                buf_.clear();
                pos_ = 0;
            } else if (pos_ > 64 * 1024) {
                buf_.erase(0, pos_);
                pos_ = 0;
            }
            return Read::Line;
        }
        if (buf_.size() - pos_ > max_line_) return Read::TooLong;
        if (!sock_.valid()) return Read::Error;
        if (cancel != nullptr && cancel->load()) return Read::Cancelled;

        int wait_ms = kSliceMs;
        if (timeout_ms >= 0) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now());
            if (left.count() <= 0) return Read::Timeout;
            wait_ms = static_cast<int>(std::min<long long>(left.count(), kSliceMs));
        }
        if (!wait_readable(sock_.get(), wait_ms)) continue;

        char tmp[8192];
        const int n = static_cast<int>(::recv(sock_.get(), tmp, sizeof(tmp), 0));
        if (n > 0) {
            buf_.append(tmp, static_cast<size_t>(n));
        } else if (n == 0) {
            return Read::Eof;
        } else {
            const int e = last_error();
            if (is_interrupted(e) || is_would_block(e)) continue;
            return Read::Error;
        }
    }
}

bool LineConn::write_all(std::string_view data) {
    if (!sock_.valid()) return false;
    size_t sent = 0;
    while (sent < data.size()) {
        const size_t chunk = std::min<size_t>(data.size() - sent, 1u << 20);
        const int n = static_cast<int>(::send(sock_.get(), data.data() + sent,
#ifdef _WIN32
                                              static_cast<int>(chunk),
#else
                                              chunk,
#endif
                                              MSG_NOSIGNAL));
        if (n < 0) {
            if (is_interrupted(last_error())) continue;
            return false;  // includes EPIPE/ECONNRESET and send timeouts: never raises SIGPIPE
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

}  // namespace net
