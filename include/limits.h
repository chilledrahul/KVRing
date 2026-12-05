#pragma once
#include <cstddef>
#include <string>

// Size limits shared by the node, the router and the WAL.
//
// A wire line is the *escaped* form of a command, so in the worst case every byte of the
// key/value is doubled: 2 * (1 KiB + 256 KiB) + overhead is comfortably below kMaxLineBytes.
namespace limits {

inline constexpr size_t kMaxKeyBytes = 1024;
inline constexpr size_t kMaxValueBytes = 256 * 1024;
inline constexpr size_t kMaxLineBytes = 1024 * 1024;

// Returns nullptr when the key/value are acceptable, otherwise the protocol error code
// (the part after "ERR|").
inline const char* validate(const std::string& key, const std::string* value) {
    if (key.empty()) return "empty_key";
    if (key.size() > kMaxKeyBytes) return "too_large";
    if (value != nullptr && value->size() > kMaxValueBytes) return "too_large";
    return nullptr;
}

}  // namespace limits
