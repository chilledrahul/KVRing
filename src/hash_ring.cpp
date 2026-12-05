#include "hash_ring.h"

#include <algorithm>

HashRing::HashRing(size_t virtual_nodes) : virtual_nodes_(std::max<size_t>(virtual_nodes, 1)) {}

uint64_t HashRing::hash(std::string_view s) {
    uint64_t h = 14695981039346656037ULL;  // FNV-1a 64
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    // FNV alone leaves similar keys ("node#1", "node#2") clustered; SplitMix64 spreads them.
    h += 0x9e3779b97f4a7c15ULL;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
    return h ^ (h >> 31);
}

void HashRing::add_node(const NodeInfo& node) {
    const bool known = std::any_of(nodes_.begin(), nodes_.end(),
                                   [&](const NodeInfo& n) { return n.id == node.id; });
    if (!known) nodes_.push_back(node);
    rebuild();
}

void HashRing::remove_node(const std::string& id) {
    nodes_.erase(std::remove_if(nodes_.begin(), nodes_.end(),
                                [&](const NodeInfo& n) { return n.id == id; }),
                 nodes_.end());
    rebuild();
}

void HashRing::clear() {
    nodes_.clear();
    ring_.clear();
}

void HashRing::rebuild() {
    ring_.clear();
    for (size_t idx = 0; idx < nodes_.size(); ++idx) {
        for (size_t v = 0; v < virtual_nodes_; ++v) {
            const uint64_t pos = hash(nodes_[idx].id + "#" + std::to_string(v));
            auto [it, inserted] = ring_.emplace(pos, idx);
            // Position collisions are astronomically rare; resolve them deterministically
            // (smaller id wins) instead of letting insertion order decide.
            if (!inserted && nodes_[idx].id < nodes_[it->second].id) it->second = idx;
        }
    }
}

const NodeInfo* HashRing::primary(const std::string& key) const {
    if (ring_.empty()) return nullptr;
    auto it = ring_.lower_bound(hash(key));
    if (it == ring_.end()) it = ring_.begin();
    return &nodes_[it->second];
}

std::vector<size_t> HashRing::replica_indices(const std::string& key, size_t count) const {
    std::vector<size_t> result;
    if (ring_.empty() || count == 0) return result;
    count = std::min(count, nodes_.size());

    auto it = ring_.lower_bound(hash(key));
    if (it == ring_.end()) it = ring_.begin();
    for (size_t scanned = 0; scanned < ring_.size() && result.size() < count; ++scanned) {
        const size_t idx = it->second;
        if (std::find(result.begin(), result.end(), idx) == result.end()) result.push_back(idx);
        if (++it == ring_.end()) it = ring_.begin();
    }
    return result;
}

std::vector<NodeInfo> HashRing::replicas(const std::string& key, size_t count) const {
    std::vector<NodeInfo> result;
    for (size_t idx : replica_indices(key, count)) result.push_back(nodes_[idx]);
    return result;
}
