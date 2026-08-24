#include <algorithm>
#include <mutex>

#include "benchmark.h"
#include "platform.h"
#include "protocol.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>

int run_benchmark(const std::string& host, int port, int requests, int concurrency) {
    if (requests <= 0 || concurrency <= 0) return 1;

    std::atomic<int> next{0};
    std::atomic<int> completed{0};
    std::vector<double> latencies;
    std::mutex latency_mutex;
    std::vector<std::thread> workers;

    const auto start = std::chrono::steady_clock::now();

    for (int t = 0; t < concurrency; ++t) {
        workers.emplace_back([&] {
            Socket s = net::connect_to(host, port);
            if (s == INVALID_SOCKET_VALUE) return;

            std::vector<double> local;
            while (true) {
                int i = next.fetch_add(1);
                if (i >= requests) break;

                auto begin = std::chrono::steady_clock::now();
                std::string key = "bench:" + std::to_string(i);
                std::string command = protocol::make_set(key, "value") + "\n";

                if (!net::send_all(s, command)) break;

                std::string response;
                if (!net::recv_line(s, response)) break;

                auto end = std::chrono::steady_clock::now();
                local.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
                completed.fetch_add(1);
            }

            net::close_socket(s);

            std::lock_guard lock(latency_mutex);
            latencies.insert(latencies.end(), local.begin(), local.end());
        });
    }

    for (auto& t : workers) t.join();

    const auto end = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(end - start).count();

    if (latencies.empty()) {
        std::cout << "No successful requests\n";
        return 1;
    }

    std::sort(latencies.begin(), latencies.end());

    auto percentile = [&](double p) {
        size_t idx = static_cast<size_t>(p * (latencies.size() - 1));
        return latencies[idx];
    };

    std::cout << "\nKVRing benchmark\n";
    std::cout << "Requests completed: " << completed << "/" << requests << '\n';
    std::cout << "Concurrency: " << concurrency << '\n';
    std::cout << "Elapsed: " << seconds << " s\n";
    std::cout << "Throughput: " << completed / seconds << " req/s\n";
    std::cout << "p50: " << percentile(0.50) << " ms\n";
    std::cout << "p95: " << percentile(0.95) << " ms\n";
    std::cout << "p99: " << percentile(0.99) << " ms\n";

    return 0;
}
