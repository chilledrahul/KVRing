# Tests

Dependency-free: a tiny framework (`test_framework.h`) and one binary, `kvring_tests`.
Run `kvring_tests [substring]` to filter by test name. 108 tests:

| File | Covers |
|---|---|
| test_protocol | escaping round-trips, strict splitting, malformed escapes, number parsing |
| test_util | CRC-32, Hybrid Logical Clock, entry ordering |
| test_hash_ring | golden hash values, distribution, minimal key movement on add/remove, replica selection |
| test_store | versioned LWW store, tombstones, concurrency |
| test_wal | framing, torn tail at every cut point, single-byte corruption, fsync failure (sticky), group commit, snapshots, missing/gapped segments |
| test_engine | recovery, checkpoint, tombstone GC, concurrent writers, versions |
| test_node | TCP protocol, malformed/oversized/CRLF/pipelined requests, abrupt disconnects, idle timeout, connection limit, graceful stop |
| test_cluster | in-process cluster: replica placement, quorums, node failure and rejoin, no delete resurrection, read repair, REPAIR, concurrency, connection reuse, stale-connection retry |
| test_crash | real processes: `kill -9` with concurrent writers, torn tails, repeated crashes with checkpoints, 3-node + router rejoin, SIGTERM, bad arguments |

Also run with `-DKVRING_SANITIZE=address,undefined` and `-DKVRING_SANITIZE=thread`.
The tests are POSIX-only.
