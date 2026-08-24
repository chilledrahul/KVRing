#pragma once
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <shared_mutex>

class KVStore {
public:
    bool set(const std::string& key, const std::string& value);
    std::optional<std::string> get(const std::string& key) const;
    bool remove(const std::string& key);
    bool exists(const std::string& key) const;
    std::vector<std::pair<std::string, std::string>> snapshot() const;
    size_t size() const;

private:
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::string> store_;
};
