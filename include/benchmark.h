#pragma once
#include <string>

// Closed-loop load generator. Each of `concurrency` workers holds one connection and issues
// requests back to back. read_percent > 0 mixes GETs (over a pre-loaded key set) with SETs.
// Works against a node or a router.
int run_benchmark(const std::string& host, int port, int requests, int concurrency, int read_percent = 0);
