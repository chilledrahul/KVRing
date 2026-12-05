# KVRing v2

KVRing v2 is an engineering upgrade of the original [KVRing](../../tree/main) (tag `v1.0`, branch `main`):
a small distributed key-value store written in C++17 with no third-party dependencies.
**It is an evolution of the original project, not a new one.** I reviewed v1 critically, wrote down what was
wrong with it (several real bugs, no real durability story, almost no tests), and rebuilt the parts that
mattered while keeping the same shape: nodes + router + consistent hash ring + line protocol.

> `main` is v1, untouched and still buildable. This branch (`kvring-v2`, tag `v2.0`) is the upgrade.

## What it is

* **Nodes** store data durably (write-ahead log + snapshots) behind a TCP line protocol.
* **A router** is the single client-facing endpoint. It places each key on `rf` nodes using a consistent hash
  ring, replicates writes, does quorum reads, repairs stale replicas and tracks node health.
* **Versioned values**: every write carries a Hybrid Logical Clock version; replicas merge with
  last-write-wins, so they converge no matter what order updates arrive in.

## Major architectural improvements: V1 → V2

| Area | V1 | V2 |
|---|---|---|
| Deletes | Removed the key from reachable replicas only. A replica that was down kept the value and **resurrected** it after rejoining. | Deletes are **tombstones** with versions. A stale replica cannot resurrect a deleted key; tombstones are garbage-collected at checkpoint after a grace period (default 24 h). |
| Conflict handling | None: whichever copy a read hit won. | Per-entry HLC version, deterministic total order (version, then tombstone beats write, then larger value). Idempotent apply. |
| Read path | First replica that answered. A node that was merely unreachable gave `NOT_FOUND`. | Quorum read (`r`), newest entry wins, **read repair** of stale replicas. Fewer than `r` answers → `ERR\|unavailable` (never a guess). |
| Write path | Best-effort to whoever was up. | Quorum write (`w`), refused up front if fewer than `w` replicas are live. A failure after partial application returns `ERR\|quorum_failed` (outcome unknown, honestly reported). |
| Rejoin | Nothing. | Router detects down→up and runs **anti-entropy** (scan all nodes, push the newest entry to stale replicas). Manual `REPAIR` command too. |
| Durability | Plain-text log, no checksums, no defined fsync behaviour, fragile replay. | Segmented WAL, CRC-32 framed records, torn-tail truncation, group-commit `fsync` (`always`/`interval`/`never`), atomic snapshots + checkpoint, directory fsync. Corruption that is *not* a torn tail makes the node **refuse to start** instead of guessing. After any write/fsync error the WAL stays failed (no silent data loss). |
| Ordering | Apply, then log. | Append → durable → apply, so memory never holds something the log doesn't. |
| Hash ring | `std::hash` (not stable across builds/platforms). | FNV-1a + SplitMix64: stable placement, golden-value tests. |
| Networking | Detached thread per connection, new TCP connection per forwarded request, SIGPIPE could kill router/node when a client disconnected mid-reply, unbounded line length, no timeouts. | RAII sockets, tracked & joined connection threads, bounded line length, idle/IO/connect timeouts, `MSG_NOSIGNAL`, connection limit, graceful idempotent shutdown, **pooled router→node connections** with a transparent single retry on stale pooled connections. |
| Protocol | Values containing `\|` or newlines broke framing. | Escaping (`\\`, `\|`, `\n`, `\r`), strict parsing, size limits (key ≤ 1 KiB, value ≤ 256 KiB). |
| Tests | A Python smoke script. | 108 automated tests (below), also run under ASan/UBSan and TSan. |

## Code layout

```
include/ + src/
  protocol    escaping, splitting, request builders
  platform    RAII sockets, buffered LineConn (timeouts, cancellation)
  tcp_server  connection lifecycle (tracked threads, limits, shutdown)
  hlc, entry  Hybrid Logical Clock and the versioned Entry + ordering
  kv_store    16-shard in-memory versioned map (LWW apply)
  crc32, fileio, wal   durable log: framing, fsync, segments, snapshots, recovery
  engine      store + WAL + checkpoint thread: the node's durable core
  node        engine behind TCP (client + replication commands)
  hash_ring   consistent hashing with virtual nodes
  peer, router   replication coordinator, health monitor, read/anti-entropy repair
  client, benchmark, main   CLI
tests/        in-repo test framework + 108 tests
scripts/smoke_test.py   v1-era smoke script (talks to a node directly)
```

## Build

Requires a C++17 compiler and CMake ≥ 3.16. No other dependencies.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Useful options: `-DKVRING_BUILD_TESTS=OFF`, `-DKVRING_WERROR=ON`,
`-DKVRING_SANITIZE=address,undefined` or `-DKVRING_SANITIZE=thread`.

## Run a cluster

```bash
./build/kvring node 127.0.0.1 5001 data/n1 --id n1
./build/kvring node 127.0.0.1 5002 data/n2 --id n2
./build/kvring node 127.0.0.1 5003 data/n3 --id n3
./build/kvring router 127.0.0.1 7000 127.0.0.1:5001 127.0.0.1:5002 127.0.0.1:5003
./build/kvring client 127.0.0.1 7000
```

```text
SET user:1 Rahul
GET user:1
EXISTS user:1
DELETE user:1
STATUS      # replication settings and per-node up/down
REPAIR      # force a full anti-entropy pass
```

Node flags: `--id`, `--fsync always|interval|never`, `--fsync-interval-ms`, `--checkpoint-mb`,
`--tombstone-grace-s`, `--max-connections`, `--idle-timeout-s`.
Router flags: `--rf` (default 3, capped to node count), `--w`, `--r` (default majority), `--health-ms`,
`--io-timeout-ms`, `--no-auto-repair`.

Benchmark: `./build/kvring bench HOST PORT REQUESTS CONCURRENCY [READ_PERCENT]`. Results depend heavily on
hardware and fsync policy; none are quoted here.

Note: the v2 data directory format is **not** compatible with v1 (a legacy `wal.log` is ignored with a warning).

## Tests

```bash
cmake -S . -B build -DKVRING_BUILD_TESTS=ON -DKVRING_WERROR=ON
cmake --build build -j
./build/tests/kvring_tests            # all tests
./build/tests/kvring_tests wal_       # substring filter
ctest --test-dir build
```

Results of the last run (Linux, GCC, `-Werror`): **108/108 passed** in a Release build (three consecutive
runs, ~20 s each), **108/108** under AddressSanitizer + UBSan, **108/108** under ThreadSanitizer with no
reports. See `tests/README.md` for what each file covers.

## Known limitations (honest list)

* Membership is static; there is no gossip or dynamic ring change.
* The router is a single point of failure, and its HLC is not coordinated with other routers (running several
  routers against the same nodes is not supported).
* Anti-entropy repair scans all nodes and holds the dataset in router memory: O(dataset), fine for a demo,
  not for large data.
* Tombstone GC is safe only if a replica is never down longer than the grace period without being repaired.
* A write that fails after being applied on some replicas returns `ERR|quorum_failed`; the client must
  treat the result as unknown (retries are safe: writes are idempotent per version).
* Thread-per-connection, text protocol, no TLS/authentication.
* Tests are POSIX-only (fork/exec, signals). The code has Windows socket paths carried over from v1 but they
  were not built or tested for v2.
* `fsync` policies `interval`/`never` trade durability for speed by design; only `always` (default) guarantees
  acknowledged writes survive power loss. Tests simulate process crashes (`kill -9`) and torn writes, not
  real power loss or disk faults.
* The CI workflow in `.github/workflows` has not been run yet.
