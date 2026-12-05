#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

struct NodeInfo {
    std::string id;
    std::string host;
    int port{};
};

// Consistent-hash ring with virtual nodes.
//
// The hash is a fixed, documented function (FNV-1a + SplitMix64 finalizer), NOT std::hash:
// std::hash<std::string> differs between standard libraries and versions, so two processes
// built differently would disagree about where a key lives.
//
// Thread-safety: build the ring once, then share it read-only. Mutation (add/remove/clear)
// is not synchronized.
class HashRing {
public:
    explicit HashRing(size_t virtual_nodes = 128);

    void add_node(const NodeInfo& node);
    void remove_node(const std::string& id);
    void clear();

    static uint64_t hash(std::string_view s);

    const NodeInfo* primary(const std::string& key) const;
    // Up to `count` distinct physical nodes, walking clockwise from the key's position.
    std::vector<NodeInfo> replicas(const std::string& key, size_t count) const;
    // Same walk, returning indices into nodes() (cheap; used on the router's hot path).
    std::vector<size_t> replica_indices(const std::string& key, size_t count) const;

    const std::vector<NodeInfo>& nodes() const { return nodes_; }
    bool empty() const { return ring_.empty(); }

private:
    void rebuild();

    size_t virtual_nodes_;
    std::vector<NodeInfo> nodes_;
    std::map<uint64_t, size_t> ring_;  // ring position -> index into nodes_
};
