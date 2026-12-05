#include "benchmark.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "platform.h"
#include "protocol.h"

namespace {

bool roundtrip(net::LineConn& conn, const std::string& request, std::string& response) {
    return conn.write_all(request + "\n") && conn.read_line(response, 10000) == net::LineConn::Read::Line;
}

}  // namespace

int run_benchmark(const std::string& host, int port, int requests, int concurrency, int read_percent) {
    if (requests <= 0 || concurrency <= 0 || read_percent < 0 || read_percent > 100) return 1;

    const int keyspace = std::min(requests, 10000);
    if (read_percent > 0) {  // untimed pre-load so GETs hit existing keys
        net::LineConn conn(net::connect_to(host, port));
        std::string response;
        if (!conn.valid()) {
            std::cout << "Could not connect\n";
            return 1;
        }
        for (int k = 0; k < keyspace; ++k) {
            if (!roundtrip(conn, protocol::make_set("bench:" + std::to_string(k), "value"), response)) {
                std::cout << "Pre-load failed\n";
                return 1;
            }
        }
    }

    std::atomic<int> next{0};
    std::atomic<int> completed{0};
    std::atomic<int> errors{0};
    std::vector<double> latencies;
    std::mutex latency_mutex;
    std::vector<std::thread> workers;

    const auto start = std::chrono::steady_clock::now();
    for (int t = 0; t < concurrency; ++t) {
        workers.emplace_back([&, t] {
            net::LineConn conn(net::connect_to(host, port));
            if (!conn.valid()) return;
            std::mt19937 rng(static_cast<unsigned>(t) + 12345u);
            std::vector<double> local;
            std::string response;
            for (;;) {
                const int i = next.fetch_add(1);
                if (i >= requests) break;
                const bool read = read_percent > 0 && static_cast<int>(rng() % 100) < read_percent;
                const std::string key = "bench:" + std::to_string(read ? static_cast<int>(rng() % keyspace) : i % keyspace);
                const std::string request = read ? protocol::make_get(key) : protocol::make_set(key, "value");

                const auto begin = std::chrono::steady_clock::now();
                if (!roundtrip(conn, request, response)) break;
                const auto end = std::chrono::steady_clock::now();

                if (response != "OK" && response.rfind("VALUE|", 0) != 0 && response != "NOT_FOUND") ++errors;
                local.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
                ++completed;
            }
            std::lock_guard<std::mutex> lock(latency_mutex);
            latencies.insert(latencies.end(), local.begin(), local.end());
        });
    }
    for (auto& w : workers) w.join();

    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (latencies.empty()) {
        std::cout << "No successful requests\n";
        return 1;
    }
    std::sort(latencies.begin(), latencies.end());
    const auto percentile = [&](double p) { return latencies[static_cast<size_t>(p * (latencies.size() - 1))]; };

    std::cout << "\nKVRing benchmark\n"
              << "Requests completed: " << completed.load() << "/" << requests << " (errors: " << errors.load() << ")\n"
              << "Concurrency: " << concurrency << ", reads: " << read_percent << "%\n"
              << "Elapsed: " << seconds << " s\n"
              << "Throughput: " << completed.load() / seconds << " req/s\n"
              << "p50: " << percentile(0.50) << " ms\n"
              << "p95: " << percentile(0.95) << " ms\n"
              << "p99: " << percentile(0.99) << " ms\n";
    return errors.load() == 0 ? 0 : 1;
}
