#pragma once
#include <string>
#include <vector>

namespace protocol {

std::vector<std::string> split(const std::string& line, char delimiter);
std::string join(const std::vector<std::string>& parts, char delimiter);
std::string encode(const std::string& s);
std::string decode(const std::string& s);

std::string make_set(const std::string& key, const std::string& value);
std::string make_get(const std::string& key);
std::string make_delete(const std::string& key);
std::string make_exists(const std::string& key);
std::string make_ping();
std::string make_dump();
std::string make_move(const std::string& key, const std::string& value);
std::string make_remove(const std::string& key);

}
