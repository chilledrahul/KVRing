#pragma once

#ifdef _WIN32
    #ifndef NOMINMAX
    #define NOMINMAX
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    using Socket = SOCKET;
    constexpr Socket INVALID_SOCKET_VALUE = INVALID_SOCKET;
#else
    #include <arpa/inet.h>
    #include <netdb.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <sys/types.h>
    #include <unistd.h>
    using Socket = int;
    constexpr Socket INVALID_SOCKET_VALUE = -1;
#endif

#include <string>

namespace net {
bool init();
void cleanup();
void close_socket(Socket s);
bool send_all(Socket s, const std::string& data);
bool recv_line(Socket s, std::string& out);
Socket connect_to(const std::string& host, int port);
Socket listen_on(const std::string& host, int port, int backlog = 128);
std::string peer(Socket s);
}
