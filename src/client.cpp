#include "client.h"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <sstream>

#include "platform.h"
#include "protocol.h"

namespace {

// "SET key some value" -> {"SET", "key", "some value"}; the value keeps its inner spacing.
std::vector<std::string> tokenize(const std::string& line, size_t max_fields) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < line.size() && out.size() + 1 < max_fields) {
        while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
        if (i >= line.size()) break;
        size_t j = i;
        while (j < line.size() && !std::isspace(static_cast<unsigned char>(line[j]))) ++j;
        out.push_back(line.substr(i, j - i));
        i = j;
    }
    while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
    if (i < line.size()) out.push_back(line.substr(i));
    return out;
}

}  // namespace

int run_client(const std::string& host, int port) {
    net::LineConn conn(net::connect_to(host, port, 2000, 5000));
    if (!conn.valid()) {
        std::cerr << "Could not connect to " << host << ":" << port << '\n';
        return 1;
    }

    std::cout << "Connected to KVRing. Commands: SET key value, GET key, DELETE key, EXISTS key,\n"
                 "PING, STATUS, REPAIR, INFO, QUIT\n";

    std::string line;
    while (true) {
        std::cout << "> " << std::flush;
        if (!std::getline(std::cin, line)) break;

        auto tokens = tokenize(line, 3);
        if (tokens.empty()) continue;
        std::string cmd = tokens[0];
        std::transform(cmd.begin(), cmd.end(), cmd.begin(), [](unsigned char c) { return std::toupper(c); });
        if (cmd == "QUIT" || cmd == "EXIT") break;

        std::string request;
        if (cmd == "SET" && tokens.size() == 3) request = protocol::join({cmd, tokens[1], tokens[2]});
        else if ((cmd == "GET" || cmd == "DELETE" || cmd == "EXISTS") && tokens.size() == 2)
            request = protocol::join({cmd, tokens[1]});
        else if ((cmd == "PING" || cmd == "STATUS" || cmd == "REPAIR" || cmd == "INFO") && tokens.size() == 1)
            request = cmd;
        else {
            std::cout << "Invalid command\n";
            continue;
        }

        std::string response;
        if (!conn.write_all(request + "\n") ||
            conn.read_line(response, 10000) != net::LineConn::Read::Line) {
            std::cerr << "Connection lost\n";
            return 1;
        }

        auto fields = protocol::split(response);
        if (fields && fields->size() == 2 && (*fields)[0] == "VALUE") std::cout << (*fields)[1] << '\n';
        else std::cout << response << '\n';
    }
    return 0;
}
