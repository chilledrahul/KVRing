# KVRing

A C++17 distributed in-memory key-value store with:

- TCP networking
- consistent hashing
- virtual nodes
- configurable replication
- concurrent client handling
- write-ahead logging
- crash recovery
- node health checks
- client-side routing
- benchmark client
- Linux and Windows socket support

## Build

### Linux/macOS

```bash
mkdir build
cd build
cmake ..
cmake --build . -j
```

### Windows

```powershell
mkdir build
cd build
cmake ..
cmake --build . --config Release
```

## Run a 3-node cluster

Open three terminals.

Linux/macOS:

```bash
./build/kvring node 127.0.0.1 5001 data/node1
./build/kvring node 127.0.0.1 5002 data/node2
./build/kvring node 127.0.0.1 5003 data/node3
```

Windows:

```powershell
.\build\Release\kvring.exe node 127.0.0.1 5001 data\node1
.\build\Release\kvring.exe node 127.0.0.1 5002 data\node2
.\build\Release\kvring.exe node 127.0.0.1 5003 data\node3
```

Run the client:

```bash
./build/kvring client 127.0.0.1 7000
```

Then:

```text
SET user:1 Rahul
GET user:1
EXISTS user:1
DELETE user:1
QUIT
```

The client uses a local consistent-hash ring and sends the request to the selected node. The default replication factor is 2.

## Run the router

The router is optional if you use the built-in client. It exposes a single TCP endpoint and routes commands to nodes:

```bash
./build/kvring router 127.0.0.1 7000 \
  127.0.0.1:5001 127.0.0.1:5002 127.0.0.1:5003
```

Then connect with a normal TCP client to port 7000.

## Benchmark

With the cluster running:

```bash
./build/kvring bench 127.0.0.1 5001 10000 16
```

Arguments are:

```text
bench HOST PORT REQUESTS CONCURRENCY
```

Benchmark numbers depend on hardware, OS, build mode, network, and workload. Do not put example numbers on a CV. Use measured results.

## Important scope note

This is an educational production-style prototype, not a replacement for Redis/Cassandra. The implementation deliberately favors understandable C++ over a giant dependency stack.

The current version provides replication and failure fallback, but membership is configured statically. A production system would add dynamic membership, gossip/service discovery, quorum reads/writes, anti-entropy, hinted handoff, TLS/authentication, backpressure, and a binary protocol.
