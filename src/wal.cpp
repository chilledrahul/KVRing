#include "wal.h"
#include "protocol.h"
#include <filesystem>
#include <fstream>
#include <mutex>

namespace {
std::mutex wal_mutex;
}

WAL::WAL(std::string path) : path_(std::move(path)) {
    std::filesystem::path p(path_);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path());
    std::ofstream touch(path_, std::ios::app);
}

bool WAL::appendSet(const std::string& key, const std::string& value) {
    std::lock_guard lock(wal_mutex);
    std::ofstream out(path_, std::ios::app);
    if (!out) return false;
    out << "SET|" << protocol::join({key, value}, '|') << '\n';
    out.flush();
    return static_cast<bool>(out);
}

bool WAL::appendDelete(const std::string& key) {
    std::lock_guard lock(wal_mutex);
    std::ofstream out(path_, std::ios::app);
    if (!out) return false;
    out << "DELETE|" << protocol::join({key}, '|') << '\n';
    out.flush();
    return static_cast<bool>(out);
}

bool WAL::replay(const std::function<void(const std::string&, const std::string*, bool)>& fn) {
    std::lock_guard lock(wal_mutex);
    std::ifstream in(path_);
    if (!in) return true;

    std::string line;
    while (std::getline(in, line)) {
        auto parts = protocol::split(line, '|');
        if (parts.empty()) continue;

        if (parts[0] == "SET" && parts.size() == 3) {
            fn(parts[1], &parts[2], false);
        } else if (parts[0] == "DELETE" && parts.size() == 2) {
            fn(parts[1], nullptr, true);
        }
    }
    return true;
}
