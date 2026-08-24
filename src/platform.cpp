#include "platform.h"
#include <cstring>
#include <sstream>

namespace net {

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

void close_socket(Socket s) {
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}

bool send_all(Socket s, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
#ifdef _WIN32
        int n = ::send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
#else
        ssize_t n = ::send(s, data.data() + sent, data.size() - sent, 0);
#endif
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_line(Socket s, std::string& out) {
    out.clear();
    char c;
    while (true) {
#ifdef _WIN32
        int n = ::recv(s, &c, 1, 0);
#else
        ssize_t n = ::recv(s, &c, 1, 0);
#endif
        if (n <= 0) return false;
        if (c == '\n') return true;
        if (c != '\r') out.push_back(c);
        if (out.size() > 1024 * 1024) return false;
    }
}

Socket connect_to(const std::string& host, int port) {
    addrinfo hints{}, *result = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    const std::string p = std::to_string(port);
    if (getaddrinfo(host.c_str(), p.c_str(), &hints, &result) != 0) {
        return INVALID_SOCKET_VALUE;
    }

    Socket s = INVALID_SOCKET_VALUE;
    for (addrinfo* rp = result; rp; rp = rp->ai_next) {
        s = static_cast<Socket>(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
        if (s == INVALID_SOCKET_VALUE) continue;
        if (::connect(s, rp->ai_addr, static_cast<int>(rp->ai_addrlen)) == 0) break;
        close_socket(s);
        s = INVALID_SOCKET_VALUE;
    }

    freeaddrinfo(result);
    return s;
}

Socket listen_on(const std::string& host, int port, int backlog) {
    addrinfo hints{}, *result = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    const std::string p = std::to_string(port);
    if (getaddrinfo(host.empty() ? nullptr : host.c_str(), p.c_str(), &hints, &result) != 0) {
        return INVALID_SOCKET_VALUE;
    }

    Socket server = INVALID_SOCKET_VALUE;

    for (addrinfo* rp = result; rp; rp = rp->ai_next) {
        server = static_cast<Socket>(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
        if (server == INVALID_SOCKET_VALUE) continue;

#ifndef _WIN32
        int yes = 1;
        setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif

        if (::bind(server, rp->ai_addr, static_cast<int>(rp->ai_addrlen)) == 0 &&
            ::listen(server, backlog) == 0) {
            break;
        }

        close_socket(server);
        server = INVALID_SOCKET_VALUE;
    }

    freeaddrinfo(result);
    return server;
}

std::string peer(Socket s) {
    sockaddr_storage addr{};
    socklen_t len = sizeof(addr);
    if (getpeername(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return "?";

    char host[NI_MAXHOST]{};
    if (getnameinfo(reinterpret_cast<sockaddr*>(&addr), len, host, sizeof(host),
                    nullptr, 0, NI_NUMERICHOST) != 0) {
        return "?";
    }
    return host;
}

}
