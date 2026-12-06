#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>

#include "limits.h"
#include "protocol.h"
#include "support.h"
#include "test_framework.h"

using namespace support;

namespace {

// A node on an ephemeral port with its own scratch directory.
struct TestNode {
    TempDir dir;
    std::unique_ptr<NodeServer> node;
    explicit TestNode(TcpServerOptions server = {}, int port = 0) { start(server, port); }
    void start(TcpServerOptions server = {}, int port = 0) {
        NodeOptions o = node_options(dir.sub("data"), "t");
        o.port = port;
        o.server = server;
        node = std::make_unique<NodeServer>(o);
        std::string error;
        if (!node->start(&error)) throw std::runtime_error(error);
    }
    int port() const { return node->port(); }
};

std::string value_of(const std::string& response) {
    auto parts = protocol::split(response);
    return parts && parts->size() == 2 && (*parts)[0] == "VALUE" ? (*parts)[1] : "<not-a-value:" + response + ">";
}

struct SocketPair {
    int fd[2] = {-1, -1};
    SocketPair() { ::socketpair(AF_UNIX, SOCK_STREAM, 0, fd); }
    ~SocketPair() {
        for (int f : fd) if (f >= 0) ::close(f);
    }
};

}  // namespace

// ------------------------------------------------------------------ LineConn (buffered I/O)

TEST(lineconn_reassembles_lines_split_across_writes_and_strips_crlf) {
    SocketPair sp;
    net::LineConn reader{net::Socket(sp.fd[0])};
    sp.fd[0] = -1;  // ownership moved
    std::thread writer([fd = sp.fd[1]] {
        const char* chunks[] = {"HEL", "LO\r\nsec", "ond\nthi", "rd\n"};
        for (const char* c : chunks) {
            ::send(fd, c, std::char_traits<char>::length(c), 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    });
    std::string line;
    CHECK(reader.read_line(line, 2000) == net::LineConn::Read::Line);
    CHECK_EQ(line, std::string("HELLO"));
    CHECK(reader.read_line(line, 2000) == net::LineConn::Read::Line);
    CHECK_EQ(line, std::string("second"));
    CHECK(reader.read_line(line, 2000) == net::LineConn::Read::Line);
    CHECK_EQ(line, std::string("third"));
    writer.join();
}

TEST(lineconn_reports_too_long_timeout_eof_and_cancel) {
    {  // too long: unbounded line without newline must not grow the buffer forever
        SocketPair sp;
        net::LineConn c{net::Socket(sp.fd[0]), /*max_line=*/16};
        sp.fd[0] = -1;
        const std::string junk(100, 'x');
        ::send(sp.fd[1], junk.data(), junk.size(), 0);
        std::string line;
        CHECK(c.read_line(line, 1000) == net::LineConn::Read::TooLong);
    }
    {  // timeout
        SocketPair sp;
        net::LineConn c{net::Socket(sp.fd[0])};
        sp.fd[0] = -1;
        std::string line;
        const auto start = std::chrono::steady_clock::now();
        CHECK(c.read_line(line, 150) == net::LineConn::Read::Timeout);
        CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(140));
    }
    {  // EOF; a trailing partial line is discarded rather than delivered
        SocketPair sp;
        net::LineConn c{net::Socket(sp.fd[0])};
        sp.fd[0] = -1;
        ::send(sp.fd[1], "partial-no-newline", 18, 0);
        ::close(sp.fd[1]);
        sp.fd[1] = -1;
        std::string line;
        CHECK(c.read_line(line, 1000) == net::LineConn::Read::Eof);
    }
    {  // cooperative cancel
        SocketPair sp;
        net::LineConn c{net::Socket(sp.fd[0])};
        sp.fd[0] = -1;
        std::atomic<bool> cancel{false};
        std::thread t([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            cancel = true;
        });
        std::string line;
        CHECK(c.read_line(line, -1, &cancel) == net::LineConn::Read::Cancelled);
        t.join();
    }
}

TEST(lineconn_writing_to_a_closed_peer_fails_instead_of_killing_the_process) {
    // v1 used send(..., 0): this raised SIGPIPE and terminated the whole server.
    SocketPair sp;
    net::LineConn c{net::Socket(sp.fd[0])};
    sp.fd[0] = -1;
    ::close(sp.fd[1]);
    sp.fd[1] = -1;
    bool failed = false;
    for (int i = 0; i < 100 && !failed; ++i) failed = !c.write_all("data that nobody will read\n");
    CHECK(failed);  // and we are still alive to say so
}

TEST(lineconn_handles_many_pipelined_lines) {
    SocketPair sp;
    net::LineConn c{net::Socket(sp.fd[0])};
    sp.fd[0] = -1;
    std::thread writer([fd = sp.fd[1]] {
        std::string batch;
        for (int i = 0; i < 20000; ++i) batch += "line" + std::to_string(i) + "\n";
        size_t sent = 0;
        while (sent < batch.size()) {
            const auto n = ::send(fd, batch.data() + sent, batch.size() - sent, 0);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
    });
    std::string line;
    for (int i = 0; i < 20000; ++i) {
        REQUIRE(c.read_line(line, 3000) == net::LineConn::Read::Line);
        if (line != "line" + std::to_string(i)) {
            CHECK_EQ(line, "line" + std::to_string(i));
            break;
        }
    }
    writer.join();
}

// ------------------------------------------------------------------ node protocol

TEST(node_basic_set_get_exists_delete) {
    TestNode n;
    Conn c(n.port());
    REQUIRE(c.ok());
    CHECK_EQ(c.call("PING"), std::string("PONG"));
    CHECK_EQ(c.call("GET|k"), std::string("NOT_FOUND"));
    CHECK_EQ(c.call("EXISTS|k"), std::string("NO"));
    CHECK_EQ(c.call("SET|k|v1"), std::string("OK"));
    CHECK_EQ(c.call("GET|k"), std::string("VALUE|v1"));
    CHECK_EQ(c.call("EXISTS|k"), std::string("YES"));
    CHECK_EQ(c.call("SET|k|v2"), std::string("OK"));  // overwrite
    CHECK_EQ(c.call("GET|k"), std::string("VALUE|v2"));
    CHECK_EQ(c.call("DELETE|k"), std::string("OK"));
    CHECK_EQ(c.call("GET|k"), std::string("NOT_FOUND"));
    CHECK_EQ(c.call("EXISTS|k"), std::string("NO"));
    CHECK_EQ(c.call("DELETE|k"), std::string("NOT_FOUND"));  // already gone
    CHECK_EQ(c.call("SET|k|again"), std::string("OK"));      // can be re-created after delete
    CHECK_EQ(c.call("GET|k"), std::string("VALUE|again"));
    CHECK_EQ(c.call("SET|empty|"), std::string("OK"));       // empty value is a valid value
    CHECK_EQ(c.call("GET|empty"), std::string("VALUE|"));
    CHECK_EQ(c.call("EXISTS|empty"), std::string("YES"));
}

TEST(node_values_can_contain_any_byte) {
    // v1 silently dropped '\r' and corrupted values containing backslashes or '|'.
    TestNode n;
    Conn c(n.port());
    const std::vector<std::string> values = {"a|b", "back\\slash", "line1\nline2", "cr\rhere", "\r\n\r\n",
                                             std::string("nul\0byte", 8), "\xff\xfe", "|||", "\\n literal", ""};
    int i = 0;
    for (const auto& v : values) {
        const std::string key = "k|" + std::to_string(i++);  // keys may contain separators too
        CHECK_EQ(c.call(protocol::make_set(key, v)), std::string("OK"));
        CHECK_EQ(value_of(c.call(protocol::make_get(key))), v);
    }
}

TEST(node_rejects_malformed_requests_without_dying) {
    TestNode n;
    Conn c(n.port());
    const std::pair<std::string, std::string> cases[] = {
        {"", "ERR|bad_command"},
        {"|", "ERR|bad_command"},
        {"NOPE", "ERR|unknown_command"},
        {"set|k|v", "ERR|unknown_command"},  // commands are case-sensitive
        {"SET", "ERR|usage"},
        {"SET|k", "ERR|usage"},
        {"SET|k|v|extra", "ERR|usage"},
        {"GET", "ERR|usage"},
        {"GET|a|b", "ERR|usage"},
        {"DELETE", "ERR|usage"},
        {"DELETE|a|b", "ERR|usage"},
        {"EXISTS|a|b", "ERR|usage"},
        {"PUT|k|v", "ERR|usage"},
        {"PUT|k|v|abc", "ERR|bad_version"},
        {"PUT|k|v|0", "ERR|bad_version"},
        {"PUT|k|v|-5", "ERR|bad_version"},
        {"PUT|k|v|99999999999999999999999", "ERR|bad_version"},
        {"PUT||v|5", "ERR|empty_key"},
        {"TOMB|k", "ERR|usage"},
        {"TOMB|k|x", "ERR|bad_version"},
        {"GETV", "ERR|usage"},
        {"SCAN|x", "ERR|usage"},
        {"SET||v", "ERR|empty_key"},
        {"DELETE|", "ERR|empty_key"},
        {"SET|" + std::string(limits::kMaxKeyBytes + 1, 'k') + "|v", "ERR|too_large"},
        {"SET|k|" + std::string(limits::kMaxValueBytes + 1, 'v'), "ERR|too_large"},
        {"SET|k|bad\\x", "ERR|bad_escape"},
        {"SET|k|dangling\\", "ERR|bad_escape"},
    };
    for (const auto& [request, expected] : cases) {
        CHECK_EQ(c.call(request), expected);
    }
    CHECK_EQ(c.call("PING"), std::string("PONG"));  // same connection still healthy
    CHECK_EQ(c.call("SET|ok|fine"), std::string("OK"));
    CHECK_EQ(c.call("INFO").substr(0, 5), std::string("INFO|"));
}

TEST(node_accepts_crlf_line_endings) {
    TestNode n;
    Conn c(n.port());
    c.send_raw("SET|crlf|v\r\nGET|crlf\r\n");
    std::string a, b;
    CHECK(c.read(a) == net::LineConn::Read::Line);
    CHECK(c.read(b) == net::LineConn::Read::Line);
    CHECK_EQ(a, std::string("OK"));
    CHECK_EQ(b, std::string("VALUE|v"));
}

TEST(node_oversized_line_is_refused_and_node_keeps_serving) {
    TestNode n;
    {
        Conn c(n.port());
        REQUIRE(c.ok());
        c.send_raw(std::string(limits::kMaxLineBytes + 100, 'a'));  // no newline, ever
        std::string line;
        const auto r = c.read(line, 5000);
        // Normally "ERR|line_too_long"; if the kernel reset the connection first we may see
        // a close instead. What must never happen is the node accepting or choking on it.
        CHECK((r == net::LineConn::Read::Line && line == "ERR|line_too_long") || r != net::LineConn::Read::Line);
    }
    CHECK_EQ(rpc(n.port(), "PING"), std::string("PONG"));
}

TEST(node_pipelined_requests_are_answered_in_order) {
    TestNode n;
    Conn c(n.port());
    std::string batch;
    constexpr int kN = 2000;
    for (int i = 0; i < kN; ++i) {
        batch += protocol::make_set("pk" + std::to_string(i), "v" + std::to_string(i)) + "\n";
        batch += protocol::make_get("pk" + std::to_string(i)) + "\n";
    }
    REQUIRE(c.send_raw(batch));
    std::string line;
    for (int i = 0; i < kN; ++i) {
        REQUIRE(c.read(line) == net::LineConn::Read::Line);
        CHECK_EQ(line, std::string("OK"));
        REQUIRE(c.read(line) == net::LineConn::Read::Line);
        CHECK_EQ(line, "VALUE|v" + std::to_string(i));
    }
}

TEST(node_survives_clients_that_disconnect_mid_conversation) {
    // Regression for the v1 crash: a client that sends pipelined commands and closes made
    // the server write to a dead socket, raising SIGPIPE and killing the process.
    TestNode n;
    for (int round = 0; round < 40; ++round) {
        Conn c(n.port());
        std::string batch;
        for (int i = 0; i < 400; ++i) batch += "SET|a|" + std::string(200, 'x') + "\n";
        c.send_raw(batch);
        // destructor closes immediately without reading a single response
    }
    for (int round = 0; round < 20; ++round) {  // abortive close (RST) mid-line, too
        net::Socket s = net::connect_to("127.0.0.1", n.port());
        REQUIRE(s.valid());
        linger lg{1, 0};
        ::setsockopt(s.get(), SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        net::LineConn c(std::move(s));
        c.write_all("SET|half|written-but-never-finish");
        c.close();
    }
    CHECK_EQ(rpc(n.port(), "PING"), std::string("PONG"));
    CHECK(wait_until([&] { return n.node->active_connections() == 0; }, 5000));  // nothing leaked
}

TEST(node_closes_idle_connections) {
    TcpServerOptions so;
    so.idle_timeout_ms = 300;
    TestNode n(so);
    Conn c(n.port());
    REQUIRE(c.ok());
    CHECK_EQ(c.call("PING"), std::string("PONG"));
    std::string line;
    CHECK(c.read(line, 3000) == net::LineConn::Read::Eof);  // server hung up on the idle client
    CHECK(wait_until([&] { return n.node->active_connections() == 0; }, 2000));
}

TEST(node_enforces_connection_limit_and_recovers_capacity) {
    TcpServerOptions so;
    so.max_connections = 2;
    TestNode n(so);
    Conn a(n.port()), b(n.port());
    CHECK_EQ(a.call("PING"), std::string("PONG"));
    CHECK_EQ(b.call("PING"), std::string("PONG"));
    {
        Conn over(n.port());
        std::string line;
        CHECK(over.read(line) == net::LineConn::Read::Line);
        CHECK_EQ(line, std::string("ERR|busy"));
    }
    {
        Conn gone(n.port());  // not needed any more: release one slot
    }
    // Free a real slot and verify a new client is accepted again.
    a = Conn(0);  // closes a's connection (Conn(0) is an invalid, unconnected object)
    CHECK(wait_until([&] { return rpc(n.port(), "PING") == "PONG"; }, 3000));
}

TEST(node_stop_is_prompt_with_open_connections_and_restart_recovers_data) {
    TestNode n;
    const int port = n.port();
    std::vector<std::unique_ptr<Conn>> idle;
    for (int i = 0; i < 5; ++i) {
        idle.push_back(std::make_unique<Conn>(port));
        CHECK_EQ(idle.back()->call("PING"), std::string("PONG"));
    }
    CHECK_EQ(rpc(port, "SET|persist|me"), std::string("OK"));

    const auto start = std::chrono::steady_clock::now();
    n.node->stop();
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));  // joins, doesn't hang or leak
    n.node->stop();                                                             // idempotent
    CHECK(!Conn(port).ok());                                                    // port is closed

    n.start({}, port);  // same directory, same port
    CHECK_EQ(rpc(port, "GET|persist"), std::string("VALUE|me"));
}

TEST(node_serves_many_concurrent_clients_correctly) {
    TestNode n;
    constexpr int kClients = 16, kOps = 200;
    std::vector<std::thread> threads;
    for (int t = 0; t < kClients; ++t) {
        threads.emplace_back([&, t] {
            Conn c(n.port());
            CHECK(c.ok());
            for (int i = 0; i < kOps; ++i) {
                const std::string key = "c" + std::to_string(t) + "-" + std::to_string(i);
                CHECK_EQ(c.call(protocol::make_set(key, "v" + key)), std::string("OK"));
                CHECK_EQ(value_of(c.call(protocol::make_get(key))), "v" + key);
            }
        });
    }
    for (auto& th : threads) th.join();
    CHECK_EQ(n.node->engine().stats().live_keys, size_t{kClients * kOps});
}

TEST(node_versioned_writes_are_idempotent_and_ordered) {
    TestNode n;
    const int p = n.port();
    CHECK_EQ(put(p, "k", "a", 10), std::string("OK"));
    CHECK_EQ(put(p, "k", "b", 5), std::string("OK"));  // older: acknowledged but ignored
    CHECK_EQ(getv(p, "k")->value, std::string("a"));
    CHECK_EQ(getv(p, "k")->version, uint64_t{10});
    CHECK_EQ(put(p, "k", "a", 10), std::string("OK"));  // exact retry
    CHECK_EQ(tomb(p, "k", 20), std::string("OK"));
    CHECK(getv(p, "k")->tombstone);
    CHECK_EQ(put(p, "k", "zombie", 15), std::string("OK"));  // a late, stale write cannot resurrect it
    CHECK(getv(p, "k")->tombstone);
    CHECK_EQ(rpc(p, "GET|k"), std::string("NOT_FOUND"));
    CHECK_EQ(put(p, "k", "reborn", 30), std::string("OK"));
    CHECK_EQ(rpc(p, "GET|k"), std::string("VALUE|reborn"));
    CHECK(!getv(p, "never-written").has_value());
    // Equal versions resolve identically everywhere (larger value, tombstone beats write).
    put(p, "t", "a", 7);
    put(p, "t", "b", 7);
    CHECK_EQ(getv(p, "t")->value, std::string("b"));
    put(p, "u", "x", 9);
    tomb(p, "u", 9);
    CHECK(getv(p, "u")->tombstone);
}

TEST(node_scan_streams_every_entry_including_tombstones) {
    TestNode n;
    const int p = n.port();
    for (int i = 0; i < 300; ++i) put(p, "k" + std::to_string(i), "v|" + std::to_string(i), 100 + i);
    tomb(p, "k5", 1000);
    const auto all = scan(p);
    CHECK_EQ(all.size(), size_t{300});
    CHECK(all.at("k5").tombstone);
    CHECK_EQ(all.at("k7").value, std::string("v|7"));
    Conn c(p);
    c.send_raw("SCAN\n");
    std::string line, last;
    int rows = 0;
    while (c.read(line) == net::LineConn::Read::Line) {
        last = line;
        if (line.rfind("END|", 0) == 0) break;
        ++rows;
    }
    CHECK_EQ(rows, 300);
    CHECK_EQ(last, std::string("END|300"));
}

TEST(node_info_reports_recovery_and_state) {
    TestNode n;
    rpc(n.port(), "SET|a|1");
    rpc(n.port(), "SET|b|2");
    rpc(n.port(), "DELETE|b");
    auto parts = protocol::split(rpc(n.port(), "INFO"));
    REQUIRE(parts.has_value());
    const auto has = [&](const std::string& field) {
        return std::find(parts->begin(), parts->end(), field) != parts->end();
    };
    CHECK(has("keys=1"));
    CHECK(has("tombstones=1"));
    CHECK(has("wal_healthy=1"));
}

TEST(node_refuses_to_start_on_a_corrupt_data_directory) {
    TempDir dir;
    {
        std::ofstream out(Wal::segment_path(dir.path(), 1), std::ios::binary);
        out << "garbage that is definitely not a write-ahead log";
    }
    NodeServer node(node_options(dir.path()));
    std::string error;
    CHECK(!node.start(&error));
    CHECK(error.find("recovery failed") != std::string::npos);
}
