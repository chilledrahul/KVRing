#pragma once
#include "kv_store.h"
#include "wal.h"
#include "platform.h"
#include <string>

class NodeServer {
public:
    NodeServer(std::string id, std::string host, int port, std::string data_dir);
    int run();

private:
    void handle(Socket client);
    std::string execute(const std::string& line);

    std::string id_;
    std::string host_;
    int port_;
    KVStore store_;
    WAL wal_;
};
