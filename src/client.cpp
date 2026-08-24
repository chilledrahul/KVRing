#include "client.h"
#include "platform.h"
#include "protocol.h"
#include <iostream>

int run_client(const std::string& host, int port) {
    Socket s = net::connect_to(host, port);
    if (s == INVALID_SOCKET_VALUE) {
        std::cerr << "Could not connect to " << host << ":" << port << '\n';
        return 1;
    }

    std::cout << "Connected to KVRing. Commands: SET key value, GET key, "
                 "DELETE key, EXISTS key, QUIT\n";

    std::string line;
    while (true) {
        std::cout << "> ";
        if (!std::getline(std::cin, line)) break;
        if (line == "QUIT") break;
        if (line.empty()) continue;

        auto parts = protocol::split(line, ' ');
        if (parts.empty()) continue;

        std::string command;
        if (parts[0] == "SET" && parts.size() >= 3) {
            std::string value = parts[2];
            for (size_t i = 3; i < parts.size(); ++i) value += " " + parts[i];
            command = protocol::make_set(parts[1], value);
        } else if (parts[0] == "GET" && parts.size() == 2) {
            command = protocol::make_get(parts[1]);
        } else if (parts[0] == "DELETE" && parts.size() == 2) {
            command = protocol::make_delete(parts[1]);
        } else if (parts[0] == "EXISTS" && parts.size() == 2) {
            command = protocol::make_exists(parts[1]);
        } else {
            std::cout << "Invalid command\n";
            continue;
        }

        if (!net::send_all(s, command + "\n")) break;

        std::string response;
        if (!net::recv_line(s, response)) break;

        if (response.rfind("VALUE|", 0) == 0)
            std::cout << response.substr(6) << '\n';
        else
            std::cout << response << '\n';
    }

    net::close_socket(s);
    return 0;
}
