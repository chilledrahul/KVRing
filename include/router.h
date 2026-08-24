#pragma once
#include "hash_ring.h"
#include "platform.h"
#include <string>
#include <vector>

class RouterServer {
public:
    RouterServer(std::string host, int port, std::vector<NodeInfo> nodes,
                 size_t replication_factor = 2);
    int run();

private:
    void handle(Socket client);
    std::string execute(const std::string& line);
    std::string forward(const NodeInfo& node, const std::string& command);
    std::vector<NodeInfo> healthy_replicas(const std::string& key);

    std::string host_;
    int port_;
    HashRing ring_;
    size_t replication_factor_;
};
