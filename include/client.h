#pragma once
#include <string>

// Interactive client: SET/GET/DELETE/EXISTS plus PING, STATUS, REPAIR, INFO. Talks to a
// router (cluster) or directly to a node.
int run_client(const std::string& host, int port);
