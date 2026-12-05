#pragma once
#include <cstdint>
#include <string>

// A stored value together with the metadata that makes replicas convergent.
//
//  * version   - hybrid-logical-clock stamp (see hlc.h). Higher version == newer write.
//  * tombstone - true when the entry records a DELETE. Deletes must be *stored* (not just
//                erased) so that a replica which missed the delete cannot resurrect the key.
struct Entry {
    uint64_t version = 0;  // 0 means "never written"
    bool tombstone = false;
    std::string value;     // empty for tombstones
};

// Total order used for last-write-wins conflict resolution. Returns true when `a` should
// replace `b`. The order is deterministic even for equal versions, so every replica that
// sees the same set of writes ends in the same state regardless of arrival order.
inline bool entry_newer(const Entry& a, const Entry& b) {
    if (a.version != b.version) return a.version > b.version;
    if (a.tombstone != b.tombstone) return a.tombstone;  // a delete beats a write on a tie
    return a.value > b.value;
}

inline bool operator==(const Entry& a, const Entry& b) {
    return a.version == b.version && a.tombstone == b.tombstone && a.value == b.value;
}
