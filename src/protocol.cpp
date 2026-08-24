#include "protocol.h"
#include <sstream>

namespace protocol {

std::vector<std::string> split(const std::string& line, char delimiter) {
    std::vector<std::string> parts;
    std::string current;
    bool escaped = false;

    for (char c : line) {
        if (escaped) {
            current.push_back(c);
            escaped = false;
        } else if (c == '\\') {
            escaped = true;
        } else if (c == delimiter) {
            parts.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }

    if (escaped) current.push_back('\\');
    parts.push_back(current);
    return parts;
}

std::string join(const std::vector<std::string>& parts, char delimiter) {
    std::ostringstream out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out << delimiter;
        for (char c : parts[i]) {
            if (c == '\\' || c == delimiter) out << '\\';
            out << c;
        }
    }
    return out.str();
}

std::string encode(const std::string& s) {
    return s;
}

std::string decode(const std::string& s) {
    return s;
}

std::string make_set(const std::string& key, const std::string& value) {
    return "SET|" + join({key, value}, '|');
}

std::string make_get(const std::string& key) {
    return "GET|" + join({key}, '|');
}

std::string make_delete(const std::string& key) {
    return "DELETE|" + join({key}, '|');
}

std::string make_exists(const std::string& key) {
    return "EXISTS|" + join({key}, '|');
}

std::string make_ping() { return "PING"; }
std::string make_dump() { return "DUMP"; }

std::string make_move(const std::string& key, const std::string& value) {
    return "MOVE|" + join({key, value}, '|');
}

std::string make_remove(const std::string& key) {
    return "REMOVE|" + join({key}, '|');
}

}
