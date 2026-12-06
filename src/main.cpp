#include <atomic>
#include <csignal>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "benchmark.h"
#include "client.h"
#include "node.h"
#include "platform.h"
#include "router.h"

namespace {

std::atomic<bool> g_stop{false};
extern "C" void on_signal(int) { g_stop.store(true); }  // lock-free atomic store is signal-safe

void usage(const char* program) {
    std::cout <<
        "KVRing v2\n\n"
        "Usage:\n"
        "  " << program << " node HOST PORT DATA_DIR [--id NAME] [--fsync always|interval|never]\n"
        "        [--fsync-interval-ms N] [--checkpoint-mb N] [--tombstone-grace-s N]\n"
        "        [--max-connections N] [--idle-timeout-s N]\n"
        "  " << program << " router HOST PORT [--rf N] [--w N] [--r N] [--health-ms N]\n"
        "        [--io-timeout-ms N] [--no-auto-repair] NODE_HOST:PORT [NODE_HOST:PORT ...]\n"
        "  " << program << " client HOST PORT\n"
        "  " << program << " bench HOST PORT REQUESTS CONCURRENCY [READ_PERCENT]\n";
}

long parse_int(const std::string& text, long lo, long hi, const std::string& what) {
    size_t used = 0;
    long value = 0;
    try {
        value = std::stol(text, &used);
    } catch (const std::exception&) {
        used = 0;
    }
    if (used != text.size() || text.empty() || value < lo || value > hi) {
        throw std::runtime_error("invalid " + what + ": '" + text + "' (expected " + std::to_string(lo) + ".." +
                                 std::to_string(hi) + ")");
    }
    return value;
}

NodeInfo parse_node(const std::string& text, size_t index) {
    const auto pos = text.rfind(':');
    if (pos == std::string::npos || pos == 0) throw std::runtime_error("invalid node '" + text + "' (expected HOST:PORT)");
    NodeInfo n;
    n.host = text.substr(0, pos);
    n.port = static_cast<int>(parse_int(text.substr(pos + 1), 1, 65535, "node port"));
    n.id = n.host + ":" + std::to_string(n.port) + "#" + std::to_string(index);
    return n;
}

int run_node(const std::vector<std::string>& a) {
    if (a.size() < 3) throw std::runtime_error("node needs HOST PORT DATA_DIR");
    NodeOptions o;
    o.host = a[0];
    o.port = static_cast<int>(parse_int(a[1], 0, 65535, "port"));
    o.engine.dir = a[2];
    o.id = a[0] + ":" + a[1];
    for (size_t i = 3; i < a.size(); ++i) {
        const std::string& flag = a[i];
        const auto value = [&]() -> const std::string& {
            if (++i >= a.size()) throw std::runtime_error("missing value for " + flag);
            return a[i];
        };
        if (flag == "--id") o.id = value();
        else if (flag == "--fsync") {
            const std::string& v = value();
            if (v == "always") o.engine.wal.fsync = WalOptions::Fsync::Always;
            else if (v == "interval") o.engine.wal.fsync = WalOptions::Fsync::Interval;
            else if (v == "never") o.engine.wal.fsync = WalOptions::Fsync::Never;
            else throw std::runtime_error("--fsync must be always, interval or never");
        } else if (flag == "--fsync-interval-ms")
            o.engine.wal.interval = std::chrono::milliseconds(parse_int(value(), 1, 60000, flag));
        else if (flag == "--checkpoint-mb")
            o.engine.wal.checkpoint_bytes = static_cast<uint64_t>(parse_int(value(), 1, 1 << 20, flag)) << 20;
        else if (flag == "--tombstone-grace-s")
            o.engine.tombstone_grace = std::chrono::seconds(parse_int(value(), 0, 31536000L, flag));
        else if (flag == "--max-connections")
            o.server.max_connections = static_cast<size_t>(parse_int(value(), 1, 100000, flag));
        else if (flag == "--idle-timeout-s")
            o.server.idle_timeout_ms = static_cast<int>(parse_int(value(), 1, 86400, flag)) * 1000;
        else throw std::runtime_error("unknown option " + flag);
    }
    NodeServer node(o);
    return node.run(g_stop);
}

int run_router(const std::vector<std::string>& a) {
    if (a.size() < 3) throw std::runtime_error("router needs HOST PORT and at least one node");
    RouterOptions o;
    const std::string host = a[0];
    const int port = static_cast<int>(parse_int(a[1], 0, 65535, "port"));
    std::vector<NodeInfo> nodes;
    for (size_t i = 2; i < a.size(); ++i) {
        const std::string& arg = a[i];
        if (arg.rfind("--", 0) != 0) {
            nodes.push_back(parse_node(arg, nodes.size()));
            continue;
        }
        const auto value = [&]() -> const std::string& {
            if (++i >= a.size()) throw std::runtime_error("missing value for " + arg);
            return a[i];
        };
        if (arg == "--rf") o.rf = static_cast<size_t>(parse_int(value(), 1, 64, arg));
        else if (arg == "--w") o.w = static_cast<size_t>(parse_int(value(), 1, 64, arg));
        else if (arg == "--r") o.r = static_cast<size_t>(parse_int(value(), 1, 64, arg));
        else if (arg == "--health-ms") o.health_interval_ms = static_cast<int>(parse_int(value(), 10, 600000, arg));
        else if (arg == "--io-timeout-ms") o.io_timeout_ms = static_cast<int>(parse_int(value(), 10, 600000, arg));
        else if (arg == "--no-auto-repair") o.auto_repair = false;
        else throw std::runtime_error("unknown option " + arg);
    }
    RouterServer router(host, port, nodes, o);
    return router.run(g_stop);
}

}  // namespace

int main(int argc, char** argv) {
    if (!net::init()) {
        std::cerr << "Socket initialization failed\n";
        return 1;
    }
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);  // belt and braces; sockets already use MSG_NOSIGNAL
#endif

    int result = 0;
    try {
        if (argc < 2) {
            usage(argv[0]);
            result = 1;
        } else {
            const std::string mode = argv[1];
            const std::vector<std::string> args(argv + 2, argv + argc);
            if (mode == "node") {
                result = run_node(args);
            } else if (mode == "router") {
                result = run_router(args);
            } else if (mode == "client" && args.size() == 2) {
                result = run_client(args[0], static_cast<int>(parse_int(args[1], 1, 65535, "port")));
            } else if (mode == "bench" && (args.size() == 4 || args.size() == 5)) {
                result = run_benchmark(args[0], static_cast<int>(parse_int(args[1], 1, 65535, "port")),
                                       static_cast<int>(parse_int(args[2], 1, 100000000, "requests")),
                                       static_cast<int>(parse_int(args[3], 1, 10000, "concurrency")),
                                       args.size() == 5 ? static_cast<int>(parse_int(args[4], 0, 100, "read percent")) : 0);
            } else {
                usage(argv[0]);
                result = 1;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << '\n';
        result = 1;
    }
    net::cleanup();
    return result;
}
