#include "benchmark.h"
#include "client.h"
#include "node.h"
#include "platform.h"
#include "router.h"
#include <iostream>
#include <sstream>
#include <vector>

static void usage(const char* program) {
    std::cout <<
        "KVRing\n\n"
        "Usage:\n"
        "  " << program << " node HOST PORT DATA_DIR\n"
        "  " << program << " router HOST PORT NODE_HOST:PORT [NODE_HOST:PORT ...]\n"
        "  " << program << " client HOST PORT\n"
        "  " << program << " bench HOST PORT REQUESTS CONCURRENCY\n";
}

static bool parse_node(const std::string& text, NodeInfo& out, int index) {
    auto pos = text.rfind(':');
    if (pos == std::string::npos) return false;

    out.host = text.substr(0, pos);
    out.port = std::stoi(text.substr(pos + 1));
    out.id = out.host + ":" + std::to_string(out.port) + "#" + std::to_string(index);
    return !out.host.empty() && out.port > 0 && out.port < 65536;
}

int main(int argc, char** argv) {
    if (!net::init()) {
        std::cerr << "Socket initialization failed\n";
        return 1;
    }

    int result = 0;

    try {
        if (argc < 2) {
            usage(argv[0]);
            net::cleanup();
            return 1;
        }

        std::string mode = argv[1];

        if (mode == "node" && argc == 5) {
            NodeServer node(
                argv[2],
                argv[2],
                std::stoi(argv[3]),
                argv[4]
            );
            result = node.run();
        }
        else if (mode == "router" && argc >= 5) {
            std::vector<NodeInfo> nodes;
            for (int i = 4; i < argc; ++i) {
                NodeInfo n;
                if (!parse_node(argv[i], n, i - 4)) {
                    throw std::runtime_error("Invalid node: " + std::string(argv[i]));
                }
                nodes.push_back(n);
            }

            RouterServer router(argv[2], std::stoi(argv[3]), nodes, 2);
            result = router.run();
        }
        else if (mode == "client" && argc == 4) {
            result = run_client(argv[2], std::stoi(argv[3]));
        }
        else if (mode == "bench" && argc == 6) {
            result = run_benchmark(
                argv[2],
                std::stoi(argv[3]),
                std::stoi(argv[4]),
                std::stoi(argv[5])
            );
        }
        else {
            usage(argv[0]);
            result = 1;
        }
    }
    catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << '\n';
        result = 1;
    }

    net::cleanup();
    return result;
}
