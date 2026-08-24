#include "router.h"
#include "protocol.h"
#include <iostream>
#include <thread>
#include <chrono>

RouterServer::RouterServer(std::string host, int port, std::vector<NodeInfo> nodes,
                           size_t replication_factor)
    : host_(std::move(host)),
      port_(port),
      ring_(128),
      replication_factor_(replication_factor) {
    for (const auto& node : nodes) ring_.add_node(node);
}

std::string RouterServer::forward(const NodeInfo& node, const std::string& command) {
    Socket s = net::connect_to(node.host, node.port);
    if (s == INVALID_SOCKET_VALUE) return "ERR|unavailable";

    if (!net::send_all(s, command + "\n")) {
        net::close_socket(s);
        return "ERR|send";
    }

    std::string response;
    bool ok = net::recv_line(s, response);
    net::close_socket(s);
    return ok ? response : "ERR|receive";
}

std::vector<NodeInfo> RouterServer::healthy_replicas(const std::string& key) {
    auto candidates = ring_.replicas(key, replication_factor_);
    std::vector<NodeInfo> healthy;

    for (const auto& node : candidates) {
        std::string pong = forward(node, "PING");
        if (pong == "PONG") healthy.push_back(node);
    }
    return healthy;
}

std::string RouterServer::execute(const std::string& line) {
    auto parts = protocol::split(line, '|');
    if (parts.empty()) return "ERR|bad_command";

    const std::string& cmd = parts[0];

    if (cmd == "PING") return "PONG";

    if (cmd == "SET") {
        if (parts.size() != 3) return "ERR|usage";
        auto nodes = healthy_replicas(parts[1]);
        if (nodes.empty()) return "ERR|no_nodes";

        bool primary_ok = false;
        for (size_t i = 0; i < nodes.size(); ++i) {
            std::string r = forward(nodes[i], protocol::make_set(parts[1], parts[2]));
            if (r == "OK" && i == 0) primary_ok = true;
            if (r != "OK" && i == 0) break;
        }
        return primary_ok ? "OK" : "ERR|write_failed";
    }

    if (cmd == "GET") {
        if (parts.size() != 2) return "ERR|usage";
        auto nodes = healthy_replicas(parts[1]);

        for (const auto& node : nodes) {
            std::string r = forward(node, protocol::make_get(parts[1]));
            if (r.rfind("VALUE|", 0) == 0) return r;
        }
        return "NOT_FOUND";
    }

    if (cmd == "DELETE") {
        if (parts.size() != 2) return "ERR|usage";
        auto nodes = healthy_replicas(parts[1]);
        if (nodes.empty()) return "ERR|no_nodes";

        bool any = false;
        for (const auto& node : nodes) {
            std::string r = forward(node, protocol::make_delete(parts[1]));
            if (r == "OK" || r == "NOT_FOUND") any = true;
        }
        return any ? "OK" : "ERR|delete_failed";
    }

    if (cmd == "EXISTS") {
        if (parts.size() != 2) return "ERR|usage";
        auto nodes = healthy_replicas(parts[1]);
        for (const auto& node : nodes) {
            std::string r = forward(node, protocol::make_exists(parts[1]));
            if (r == "YES") return "YES";
        }
        return "NO";
    }

    return "ERR|unknown_command";
}

void RouterServer::handle(Socket client) {
    std::string line;
    while (net::recv_line(client, line)) {
        auto response = execute(line) + "\n";
        if (!net::send_all(client, response)) break;
    }
    net::close_socket(client);
}

int RouterServer::run() {
    Socket server = net::listen_on(host_, port_);
    if (server == INVALID_SOCKET_VALUE) {
        std::cerr << "Router failed to listen on " << host_ << ":" << port_ << '\n';
        return 1;
    }

    std::cout << "Router listening on " << host_ << ":" << port_ << '\n';

    while (true) {
        sockaddr_storage addr{};
        socklen_t len = sizeof(addr);
        Socket client = accept(server, reinterpret_cast<sockaddr*>(&addr), &len);
        if (client == INVALID_SOCKET_VALUE) continue;
        std::thread(&RouterServer::handle, this, client).detach();
    }
}
