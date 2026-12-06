#include <chrono>
#include <exception>
#include <iostream>
#include <string>

#include "platform.h"
#include "test_framework.h"

// Usage: kvring_tests [substring-filter]
// NOTE: SIGPIPE is deliberately NOT ignored here. v1 died from SIGPIPE when a client
// disconnected early; if that bug ever returns, the whole test binary dies loudly.
int main(int argc, char** argv) {
    net::init();
    const std::string filter = argc > 1 ? argv[1] : "";

    int ran = 0, failed = 0;
    std::vector<std::string> failed_names;
    const auto suite_start = std::chrono::steady_clock::now();
    for (const auto& test : tf::registry()) {
        if (!filter.empty() && test.name.find(filter) == std::string::npos) continue;
        ++ran;
        tf::failure_count() = 0;
        const auto start = std::chrono::steady_clock::now();
        try {
            test.fn();
        } catch (const tf::AbortTest&) {
        } catch (const std::exception& e) {
            tf::report_failure(__FILE__, __LINE__, std::string("uncaught exception: ") + e.what());
        } catch (...) {
            tf::report_failure(__FILE__, __LINE__, "uncaught non-standard exception");
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        const bool ok = tf::failure_count() == 0;
        std::cout << (ok ? "[ PASS ] " : "[ FAIL ] ") << test.name << " (" << ms << " ms)" << std::endl;
        if (!ok) {
            ++failed;
            failed_names.push_back(test.name);
        }
    }
    const auto total = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - suite_start).count();
    std::cout << "\n" << (ran - failed) << "/" << ran << " tests passed in " << total << " s" << std::endl;
    for (const auto& name : failed_names) std::cout << "  FAILED: " << name << std::endl;
    net::cleanup();
    return failed == 0 && ran > 0 ? 0 : 1;
}
