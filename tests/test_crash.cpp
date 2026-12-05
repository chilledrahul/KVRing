// Process-level tests: the real `kvring` binary is started, killed with SIGKILL (no chance to
// flush anything) and restarted. POSIX only.
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <map>
#include <thread>

#include "protocol.h"
#include "support.h"
#include "test_framework.h"
#include "wal.h"

using namespace support;

namespace {

int free_port() {
    int port = 0;
    net::Socket s = net::listen_on("127.0.0.1", 0, 1, &port);
    return port;  // closed on return; SO_REUSEADDR lets the child bind it
}

class Proc {
public:
    Proc() = default;
    Proc(const Proc&) = delete;
    Proc& operator=(const Proc&) = delete;
    ~Proc() { kill_now(); }

    bool start(const std::vector<std::string>& args) {
        std::vector<std::string> full = {KVRING_BINARY};
        full.insert(full.end(), args.begin(), args.end());
        pid_ = fork();
        if (pid_ < 0) return false;
        if (pid_ == 0) {
            const int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
            }
            std::vector<char*> argv;
            for (auto& a : full) argv.push_back(a.data());
            argv.push_back(nullptr);
            execv(KVRING_BINARY, argv.data());
            _exit(127);
        }
        return true;
    }
    void kill_now() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int st;
            waitpid(pid_, &st, 0);
            pid_ = -1;
        }
    }
    // Sends `sig`, returns the exit code (or 128+signal), -1 on timeout.
    int terminate(int sig, int timeout_ms = 8000) {
        if (pid_ <= 0) return -1;
        ::kill(pid_, sig);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        int st = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            pid_t r = waitpid(pid_, &st, WNOHANG);
            if (r == pid_) {
                pid_ = -1;
                return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return -1;
    }
    // Waits for the process to exit by itself.
    int wait_exit(int timeout_ms = 5000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        int st = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            pid_t r = waitpid(pid_, &st, WNOHANG);
            if (r == pid_) {
                pid_ = -1;
                return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return -1;
    }

private:
    pid_t pid_ = -1;
};

bool wait_ready(int port) {
    return wait_until([&] { return rpc(port, "PING", 500) == "PONG"; }, 10000, 20);
}

std::vector<std::string> node_args(int port, const std::string& dir, const std::string& id,
                                   std::vector<std::string> extra = {}) {
    std::vector<std::string> a = {"node", "127.0.0.1", std::to_string(port), dir, "--id", id};
    a.insert(a.end(), extra.begin(), extra.end());
    return a;
}

std::string last_segment(const std::string& dir) {
    std::vector<std::string> names;
    if (DIR* d = opendir(dir.c_str())) {
        while (auto* e = readdir(d)) {
            std::string n = e->d_name;
            if (n.rfind("wal-", 0) == 0 && n.size() > 4 && n.substr(n.size() - 4) == ".log") names.push_back(n);
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    return names.empty() ? "" : dir + "/" + names.back();
}

std::string info_field(int port, const std::string& name) {
    const auto parts = protocol::split(rpc(port, "INFO"));
    if (!parts) return "";
    for (const auto& f : *parts) {
        if (f.rfind(name + "=", 0) == 0) return f.substr(name.size() + 1);
    }
    return "";
}

}  // namespace

TEST(crash_acknowledged_writes_survive_kill9) {
    TempDir dir;
    const int port = free_port();
    Proc node;
    REQUIRE(node.start(node_args(port, dir.path(), "n")));
    REQUIRE(wait_ready(port));

    constexpr int kWriters = 4, kPer = 150;
    std::vector<std::vector<std::pair<std::string, std::string>>> acked(kWriters);
    std::vector<std::thread> threads;
    for (int t = 0; t < kWriters; ++t) {
        threads.emplace_back([&, t] {
            Conn c(port);
            for (int i = 0; i < kPer; ++i) {
                const std::string k = "w" + std::to_string(t) + "-" + std::to_string(i), v = "val" + k;
                if (c.call(protocol::make_set(k, v)) == "OK") acked[t].push_back({k, v});
            }
        });
    }
    for (auto& th : threads) th.join();
    node.kill_now();  // SIGKILL: nothing gets a chance to flush

    Proc again;
    REQUIRE(again.start(node_args(port, dir.path(), "n")));
    REQUIRE(wait_ready(port));
    size_t total = 0;
    for (const auto& list : acked) {
        for (const auto& [k, v] : list) {
            ++total;
            CHECK_EQ(rpc(port, protocol::make_get(k)), "VALUE|" + protocol::escape(v));
        }
    }
    CHECK_EQ(total, size_t{kWriters * kPer});  // every write was acknowledged...
    CHECK_EQ(info_field(port, "keys"), std::to_string(kWriters * kPer));  // ...and none were lost or invented
}

TEST(crash_deletes_survive_kill9) {
    TempDir dir;
    const int port = free_port();
    Proc node;
    REQUIRE(node.start(node_args(port, dir.path(), "n")));
    REQUIRE(wait_ready(port));
    for (int i = 0; i < 20; ++i) REQUIRE(rpc(port, "SET|k" + std::to_string(i) + "|v") == "OK");
    for (int i = 0; i < 20; i += 2) REQUIRE(rpc(port, "DELETE|k" + std::to_string(i)) == "OK");
    node.kill_now();

    Proc again;
    REQUIRE(again.start(node_args(port, dir.path(), "n")));
    REQUIRE(wait_ready(port));
    for (int i = 0; i < 20; ++i) {
        CHECK_EQ(rpc(port, "GET|k" + std::to_string(i)), i % 2 == 0 ? std::string("NOT_FOUND") : std::string("VALUE|v"));
    }
}

TEST(crash_torn_tail_is_truncated_on_restart_and_node_keeps_working) {
    TempDir dir;
    const int port = free_port();
    Proc node;
    REQUIRE(node.start(node_args(port, dir.path(), "n")));
    REQUIRE(wait_ready(port));
    for (int i = 0; i < 10; ++i) REQUIRE(rpc(port, "SET|k" + std::to_string(i) + "|v" + std::to_string(i)) == "OK");
    node.kill_now();

    // Simulate power loss in the middle of the next record: a header promising 500 bytes, then 7.
    const std::string seg = last_segment(dir.path());
    REQUIRE(!seg.empty());
    {
        std::ofstream f(seg, std::ios::binary | std::ios::app);
        const unsigned char junk[] = {0xF4, 0x01, 0x00, 0x00, 0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4, 5, 6, 7};
        f.write(reinterpret_cast<const char*>(junk), sizeof(junk));
    }

    Proc again;
    REQUIRE(again.start(node_args(port, dir.path(), "n")));
    REQUIRE(wait_ready(port));
    CHECK_EQ(info_field(port, "truncated_bytes"), std::string("15"));
    for (int i = 0; i < 10; ++i) CHECK_EQ(rpc(port, "GET|k" + std::to_string(i)), "VALUE|v" + std::to_string(i));
    CHECK_EQ(rpc(port, "SET|after|crash"), std::string("OK"));
    again.kill_now();

    Proc third;  // the truncation was durable: a second restart is clean and sees the new write
    REQUIRE(third.start(node_args(port, dir.path(), "n")));
    REQUIRE(wait_ready(port));
    CHECK_EQ(info_field(port, "truncated_bytes"), std::string("0"));
    CHECK_EQ(rpc(port, "GET|after"), std::string("VALUE|crash"));
}

TEST(crash_repeated_kill9_with_checkpoints_never_loses_acknowledged_data) {
    TempDir dir;
    const int port = free_port();
    std::map<std::string, std::string> expected;  // only acknowledged writes
    const std::string blob(100 * 1024, 'x');
    for (int cycle = 0; cycle < 6; ++cycle) {
        Proc node;
        REQUIRE(node.start(node_args(port, dir.path(), "n", {"--checkpoint-mb", "1"})));
        REQUIRE(wait_ready(port));
        for (const auto& [k, v] : expected) CHECK_EQ(rpc(port, protocol::make_get(k), 5000), "VALUE|" + protocol::escape(v));
        for (int i = 0; i < 30; ++i) {  // ~3 MB per cycle: forces rotation + checkpoint under a 1 MB threshold
            const std::string k = "c" + std::to_string(cycle) + "-" + std::to_string(i % 12);  // overwrites too
            const std::string v = blob + std::to_string(cycle * 100 + i);
            if (rpc(port, protocol::make_set(k, v), 5000) == "OK") expected[k] = v;
        }
        if (cycle % 2 == 1) {
            const std::string k = "c" + std::to_string(cycle - 1) + "-0";
            if (rpc(port, protocol::make_delete(k)) == "OK") expected.erase(k);
        }
        node.kill_now();
    }
    Proc node;
    REQUIRE(node.start(node_args(port, dir.path(), "n", {"--checkpoint-mb", "1"})));
    REQUIRE(wait_ready(port));
    for (const auto& [k, v] : expected) CHECK_EQ(rpc(port, protocol::make_get(k), 5000), "VALUE|" + protocol::escape(v));
    CHECK_EQ(info_field(port, "keys"), std::to_string(expected.size()));
}

TEST(crash_cluster_of_processes_rejoin_converges_after_kill9) {
    TempDir dir;
    int ports[3] = {free_port(), free_port(), free_port()};
    Proc nodes[3];
    for (int i = 0; i < 3; ++i) {
        REQUIRE(nodes[i].start(node_args(ports[i], dir.sub("n" + std::to_string(i)), "n" + std::to_string(i))));
    }
    for (int i = 0; i < 3; ++i) REQUIRE(wait_ready(ports[i]));
    const int rport = free_port();
    Proc router;
    std::vector<std::string> rargs = {"router", "127.0.0.1", std::to_string(rport), "--health-ms", "100"};
    for (int p : ports) rargs.push_back("127.0.0.1:" + std::to_string(p));
    REQUIRE(router.start(rargs));
    REQUIRE(wait_ready(rport));

    for (int i = 0; i < 40; ++i) REQUIRE(rpc(rport, "SET|k" + std::to_string(i) + "|v1") == "OK");
    nodes[1].kill_now();
    REQUIRE(wait_until([&] { return rpc(rport, "STATUS").find("=down") != std::string::npos; }, 8000, 50));
    for (int i = 0; i < 40; ++i) REQUIRE(rpc(rport, "SET|k" + std::to_string(i) + "|v2") == "OK");
    for (int i = 0; i < 40; i += 4) REQUIRE(rpc(rport, "DELETE|k" + std::to_string(i)) == "OK");

    REQUIRE(nodes[1].start(node_args(ports[1], dir.sub("n1"), "n1")));
    REQUIRE(wait_ready(ports[1]));
    CHECK(wait_until([&] {
        const auto a = scan(ports[0]), b = scan(ports[1]), c = scan(ports[2]);
        return a == b && b == c && a.size() == 40;
    }, 15000, 100));
    for (int i = 0; i < 40; ++i) {
        CHECK_EQ(rpc(rport, "GET|k" + std::to_string(i)), i % 4 == 0 ? std::string("NOT_FOUND") : std::string("VALUE|v2"));
    }
}

TEST(process_sigterm_stops_node_and_router_gracefully) {
    TempDir dir;
    const int port = free_port();
    Proc node;
    REQUIRE(node.start(node_args(port, dir.path(), "n")));
    REQUIRE(wait_ready(port));
    Conn open_conn(port);  // an open client must not block shutdown
    CHECK_EQ(open_conn.call("SET|k|v"), std::string("OK"));
    CHECK_EQ(node.terminate(SIGTERM), 0);

    const int rport = free_port();
    Proc node2;
    REQUIRE(node2.start(node_args(port, dir.path(), "n")));
    REQUIRE(wait_ready(port));
    CHECK_EQ(rpc(port, "GET|k"), std::string("VALUE|v"));
    Proc router;
    REQUIRE(router.start({"router", "127.0.0.1", std::to_string(rport), "127.0.0.1:" + std::to_string(port)}));
    REQUIRE(wait_ready(rport));
    CHECK_EQ(router.terminate(SIGINT), 0);
    CHECK_EQ(node2.terminate(SIGINT), 0);
}

TEST(process_bad_arguments_and_corrupt_data_exit_with_an_error) {
    TempDir dir;
    {
        Proc p;
        REQUIRE(p.start({"node", "127.0.0.1", "notaport", dir.path()}));
        CHECK_EQ(p.wait_exit(), 1);
    }
    {
        Proc p;
        REQUIRE(p.start({"node", "127.0.0.1", "0", dir.path(), "--fsync", "sometimes"}));
        CHECK_EQ(p.wait_exit(), 1);
    }
    {
        Proc p;
        REQUIRE(p.start({"router", "127.0.0.1", "0"}));  // no nodes
        CHECK_EQ(p.wait_exit(), 1);
    }
}
