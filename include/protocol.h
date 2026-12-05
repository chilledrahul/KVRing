#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Line-based text protocol. A command is one line of '|'-separated fields.
//
// Escaping (applied to every field): '\' -> "\\", '|' -> "\|", LF -> "\n", CR -> "\r".
// Because a raw LF/CR can never appear inside an escaped field, values may contain any
// byte and still travel on a single line. Parsing is strict: an unknown or dangling escape
// makes split() fail, so malformed input is rejected instead of silently altered.
namespace protocol {

std::string escape(std::string_view field);
std::string join(const std::vector<std::string>& fields);
std::optional<std::vector<std::string>> split(std::string_view line);
std::optional<uint64_t> parse_u64(std::string_view text);  // strict decimal, no sign/space

// --- client commands (also understood by the router) ---
std::string make_set(const std::string& key, const std::string& value);
std::string make_get(const std::string& key);
std::string make_delete(const std::string& key);
std::string make_exists(const std::string& key);
std::string make_ping();

// --- internal node commands: carry an explicit version so they are idempotent ---
std::string make_put(const std::string& key, const std::string& value, uint64_t version);
std::string make_tomb(const std::string& key, uint64_t version);
std::string make_getv(const std::string& key);

}  // namespace protocol
