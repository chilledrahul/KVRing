#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

struct NodeInfo {
    std::string id;
    std::string host;
    int port{};
};

class HashRing {
public:
    explicit HashRing(size_t virtual_nodes = 128);

    void add_node(const NodeInfo& node);
    void remove_node(const std::string& id);
    void clear();

    const NodeInfo* primary(const std::string& key) const;
    std::vector<NodeInfo> replicas(const std::string& key, size_t count) const;
    std::vector<NodeInfo> nodes() const;
    bool empty() const;

private:
    uint64_t hash(const std::string& s) const;
    void rebuild();

    size_t virtual_nodes_;
    std::vector<NodeInfo> nodes_;
    std::map<uint64_t, std::string> ring_;
};
