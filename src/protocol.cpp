#include "protocol.h"

#include <limits>
#include <utility>

namespace protocol {

std::string escape(std::string_view field) {
    std::string out;
    out.reserve(field.size());
    for (char c : field) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '|':  out += "\\|"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default:   out.push_back(c);
        }
    }
    return out;
}

std::string join(const std::vector<std::string>& fields) {
    std::string out;
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i) out.push_back('|');
        out += escape(fields[i]);
    }
    return out;
}

std::optional<std::vector<std::string>> split(std::string_view line) {
    std::vector<std::string> fields;
    std::string current;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\\') {
            if (++i >= line.size()) return std::nullopt;  // dangling backslash
            switch (line[i]) {
                case '\\': current.push_back('\\'); break;
                case '|':  current.push_back('|'); break;
                case 'n':  current.push_back('\n'); break;
                case 'r':  current.push_back('\r'); break;
                default:   return std::nullopt;  // unknown escape
            }
        } else if (c == '|') {
            fields.push_back(std::move(current));
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    fields.push_back(std::move(current));
    return fields;
}

std::optional<uint64_t> parse_u64(std::string_view text) {
    if (text.empty() || text.size() > 20) return std::nullopt;
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) return std::nullopt;
        value = value * 10 + digit;
    }
    return value;
}

std::string make_set(const std::string& key, const std::string& value) {
    return join({"SET", key, value});
}
std::string make_get(const std::string& key) { return join({"GET", key}); }
std::string make_delete(const std::string& key) { return join({"DELETE", key}); }
std::string make_exists(const std::string& key) { return join({"EXISTS", key}); }
std::string make_ping() { return "PING"; }

std::string make_put(const std::string& key, const std::string& value, uint64_t version) {
    return join({"PUT", key, value, std::to_string(version)});
}
std::string make_tomb(const std::string& key, uint64_t version) {
    return join({"TOMB", key, std::to_string(version)});
}
std::string make_getv(const std::string& key) { return join({"GETV", key}); }

}  // namespace protocol
