#pragma once
#include <string>
#include <functional>

class WAL {
public:
    explicit WAL(std::string path);

    bool appendSet(const std::string& key, const std::string& value);
    bool appendDelete(const std::string& key);
    bool replay(const std::function<void(const std::string&, const std::string*, bool)>& fn);

private:
    std::string path_;
};
