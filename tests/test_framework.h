#pragma once
// A deliberately tiny test framework (no external dependency).
//   TEST(name) { ... }      registers a test
//   CHECK(cond)             records a failure and continues (safe to call from any thread)
//   REQUIRE(cond)           records a failure and aborts the current test (main thread only)
//   CHECK_EQ(a, b)          like CHECK, printing both values
#include <atomic>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace tf {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

struct AbortTest {};

inline std::atomic<int>& failure_count() {
    static std::atomic<int> count{0};
    return count;
}

inline void report_failure(const char* file, int line, const std::string& message) {
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    ++failure_count();
    std::cerr << "    " << file << ":" << line << ": " << message << std::endl;
}

template <typename T>
std::string show(const T& value) {
    std::ostringstream out;
    out << value;
    return out.str();
}

}  // namespace tf

#define TEST(name)                                       \
    static void name();                                  \
    static tf::Registrar tf_registrar_##name(#name, name); \
    static void name()

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) tf::report_failure(__FILE__, __LINE__, "CHECK failed: " #cond); \
    } while (0)

#define REQUIRE(cond)                                                              \
    do {                                                                           \
        if (!(cond)) {                                                             \
            tf::report_failure(__FILE__, __LINE__, "REQUIRE failed: " #cond);      \
            throw tf::AbortTest{};                                                 \
        }                                                                          \
    } while (0)

#define CHECK_EQ(a, b)                                                                                       \
    do {                                                                                                     \
        const auto tf_a = (a); /* by value: operands may be members of temporaries */                        \
        const auto tf_b = (b);                                                                               \
        if (!(tf_a == tf_b))                                                                                 \
            tf::report_failure(__FILE__, __LINE__,                                                           \
                               std::string("CHECK_EQ failed: " #a " == " #b "  [") + tf::show(tf_a) +        \
                                   "] vs [" + tf::show(tf_b) + "]");                                         \
    } while (0)
