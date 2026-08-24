#include "hash_ring.h"
#include <algorithm>
#include <functional>
#include <unordered_set>

HashRing::HashRing(size_t virtual_nodes)
    : virtual_nodes_(virtual_nodes) {}

uint64_t HashRing::hash(const std::string& s) const {
    // SplitMix64 applied to std::hash gives a stable-enough 64-bit ring hash
    // for this educational implementation.
    uint64_t x = static_cast<uint64_t>(std::hash<std::string>{}(s));
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

void HashRing::add_node(const NodeInfo& node) {
    auto it = std::find_if(nodes_.begin(), nodes_.end(),
        [&](const NodeInfo& n) { return n.id == node.id; });
    if (it == nodes_.end()) nodes_.push_back(node);
    rebuild();
}

void HashRing::remove_node(const std::string& id) {
    nodes_.erase(std::remove_if(nodes_.begin(), nodes_.end(),
        [&](const NodeInfo& n) { return n.id == id; }), nodes_.end());
    rebuild();
}

void HashRing::clear() {
    nodes_.clear();
    ring_.clear();
}

void HashRing::rebuild() {
    ring_.clear();
    for (const auto& node : nodes_) {
        for (size_t i = 0; i < virtual_nodes_; ++i) {
            ring_[hash(node.id + "#" + std::to_string(i))] = node.id;
        }
    }
}

const NodeInfo* HashRing::primary(const std::string& key) const {
    if (ring_.empty()) return nullptr;

    const uint64_t h = hash(key);
    auto it = ring_.lower_bound(h);
    if (it == ring_.end()) it = ring_.begin();

    for (const auto& n : nodes_) {
        if (n.id == it->second) return &n;
    }
    return nullptr;
}

std::vector<NodeInfo> HashRing::replicas(const std::string& key, size_t count) const {
    std::vector<NodeInfo> result;
    if (ring_.empty() || count == 0) return result;

    const uint64_t h = hash(key);
    auto it = ring_.lower_bound(h);
    if (it == ring_.end()) it = ring_.begin();

    std::unordered_set<std::string> seen;
    size_t scanned = 0;

    while (scanned < ring_.size() && result.size() < count) {
        const std::string& id = it->second;
        if (seen.insert(id).second) {
            auto node_it = std::find_if(nodes_.begin(), nodes_.end(),
                [&](const NodeInfo& n) { return n.id == id; });
            if (node_it != nodes_.end()) result.push_back(*node_it);
        }

        ++it;
        if (it == ring_.end()) it = ring_.begin();
        ++scanned;
    }

    return result;
}

std::vector<NodeInfo> HashRing::nodes() const {
    return nodes_;
}

bool HashRing::empty() const {
    return ring_.empty();
}
