#include "node.h"
#include "protocol.h"
#include <iostream>
#include <thread>

NodeServer::NodeServer(std::string id, std::string host, int port, std::string data_dir)
    : id_(std::move(id)),
      host_(std::move(host)),
      port_(port),
      wal_(data_dir + "/wal.log") {
    wal_.replay([this](const std::string& key, const std::string* value, bool deleted) {
        if (deleted) store_.remove(key);
        else if (value) store_.set(key, *value);
    });
}

std::string NodeServer::execute(const std::string& line) {
    auto parts = protocol::split(line, '|');
    if (parts.empty()) return "ERR|bad_command";

    const std::string& cmd = parts[0];

    if (cmd == "PING") return "PONG";

    if (cmd == "SET" || cmd == "MOVE") {
        if (parts.size() != 3 || parts[1].empty()) return "ERR|usage";
        if (!wal_.appendSet(parts[1], parts[2])) return "ERR|wal";
        return store_.set(parts[1], parts[2]) ? "OK" : "ERR|set";
    }

    if (cmd == "GET") {
        if (parts.size() != 2) return "ERR|usage";
        auto value = store_.get(parts[1]);
        if (!value) return "NOT_FOUND";
        return "VALUE|" + protocol::join({*value}, '|');
    }

    if (cmd == "DELETE" || cmd == "REMOVE") {
        if (parts.size() != 2) return "ERR|usage";
        bool existed = store_.exists(parts[1]);
        if (existed && !wal_.appendDelete(parts[1])) return "ERR|wal";
        store_.remove(parts[1]);
        return existed ? "OK" : "NOT_FOUND";
    }

    if (cmd == "EXISTS") {
        if (parts.size() != 2) return "ERR|usage";
        return store_.exists(parts[1]) ? "YES" : "NO";
    }

    if (cmd == "DUMP") {
        auto snapshot = store_.snapshot();
        std::string result = "DUMP|" + std::to_string(snapshot.size());
        for (const auto& [k, v] : snapshot) {
            result += "|" + protocol::join({k, v}, ':');
        }
        return result;
    }

    return "ERR|unknown_command";
}

void NodeServer::handle(Socket client) {
    std::string line;
    while (net::recv_line(client, line)) {
        std::string response = execute(line) + "\n";
        if (!net::send_all(client, response)) break;
    }
    net::close_socket(client);
}

int NodeServer::run() {
    Socket server = net::listen_on(host_, port_);
    if (server == INVALID_SOCKET_VALUE) {
        std::cerr << "Failed to listen on " << host_ << ":" << port_ << '\n';
        return 1;
    }

    std::cout << "Node " << id_ << " listening on " << host_ << ":" << port_
              << " with " << store_.size() << " recovered keys\n";

    while (true) {
        sockaddr_storage addr{};
        socklen_t len = sizeof(addr);
        Socket client = accept(server, reinterpret_cast<sockaddr*>(&addr), &len);
        if (client == INVALID_SOCKET_VALUE) continue;
        std::thread(&NodeServer::handle, this, client).detach();
    }
}
