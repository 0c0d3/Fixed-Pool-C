# Timing / latency audit - pure-C solo pool

Date: 2026-12-19. Scope: hot paths of `spiral-pool-c` (Stratum V1 share and
job paths, template refresh, block submission, DB writer, event loops,
startup), measured on the audit host, not in production.

## 1. Method

All measurements were made on a copy of the tree under `/tmp/opencode`
(12 vCPU, no SHA-NI, ext4 on NVMe, PostgreSQL 16 available locally). The
machine runs desktop workloads, so absolute latencies carry scheduling noise;
every conclusion below is backed by a relative measurement or by CPU-time,
and hop numbers are given as medians (p50) from thousands of samples.

Tools used (all reproducible from the tree):

- `make bench` and `make bench-extra` - per-share validation cost and the
  per-primitive breakdown (target math, SHA256d, cached vs uncached
  validation), warm loop.
- `make load` / `tests/load_test.py` + `tests/loadgen.c` - real Stratum V1
  clients mining valid shares: end-to-end send -> response latency percentiles
  (p50/p95/p99/max), achieved shares/s, pool CPU seconds.
- Compile-time gated probes (`-DSP_TIMING`, `src/timing.c`): `clock_gettime
  (CLOCK_MONOTONIC)` around each hop of `handle_submit`, each `mining.notify`
  build/write and the whole broadcast. Without `-DSP_TIMING` the probes are
  preprocessor no-ops, so the release binary is unchanged. Percentiles from
  up to 1M samples per slot.
- `tests/notify_latency_test.py`: N plain + M TLS Stratum sessions in one
  process, timestamps every `mining.notify` arrival; per-broadcast skew is
  max-min arrival across sessions (same process clock, so the comparison is
  valid down to tens of microseconds).
- ZMQ end-to-end test: mock `getblocktemplate` node + controlled ZMQ
  `hashblock` publisher; timestamps use `CLOCK_MONOTONIC`, which is shared by
  all processes on Linux, so publish -> `mining.notify` receipt is a true
  end-to-end latency for the template path.
- libpq/psql on a throwaway cluster (`initdb` in `/tmp/opencode`) for DB
  statement cost, and a small `open/write/fsync/rename` loop for spool cost.

## 2. Headline results

| Path | Before | After | Change |
|---|---|---|---|
| Share: job snapshot (per share) | 1917 ns p50 | 549 ns p50 | seq-keyed cache, no 9.6 KiB copy |
| Share: session fields copy | 517 ns | 257 ns | no `snprintf` under the lock |
| Share: difficulty -> target | 428 ns | 84 ns | target cached per session; no `powl` |
| Share: `sp_target_difficulty` (micro) | 105 ns | 67 ns | exact hex-float constant instead of `powl` |
| Share: `sp_difficulty_to_target` (micro) | 119 ns | 75 ns | same |
| Broadcast to 8 sessions | 102 us p50 | 52 us p50 | serialize `mining.notify` once |
| TLS notify delay, 1 plain + 1 TLS | 52.6 ms p50 | 0.079 ms p50 | per-session wakeup fd |
| TLS notify skew, 100 plain + 100 TLS | 107 ms p50 | 7.5 ms p50 | same |
| ZMQ hashblock -> notify (1 miner) | 104 us p50 | 108 us p50 | no regression (run noise) |

The single largest avoidable latency was **TLS job delivery**: a notify queued
by another thread waited for the TLS session thread's 250 ms `poll()` timeout.
It is now woken through an `eventfd` and delivered immediately.

End-to-end soak (72 connections, 3550 shares/s, 60 s, `tests/load_test.py`):
the client-side p50/p99 is dominated by host scheduling noise and does not
move reliably (p50 across five runs: 485-682 us before, 656-1095 us after,
overlapping distributions; a shorter interleaved A/B was mixed). Pool CPU
time at the same share rate is lower on median: 12.65 s before vs 11.99 s
after (ranges 11.68-13.84 vs 11.30-12.24 s), the aggregate effect of the
per-share hops above.

## 3. Baseline breakdown (instrumented, 8 connections @ 800 shares/s)

Per-share hops in `handle_submit`, p50 of 16000 samples, before the changes:

| Hop | p50 |
|---|---|
| sessions_lock + copies | 517 ns |
| job manager snapshot | 1917 ns |
| difficulty -> target | 428 ns |
| validation (coinbase/merkle/header SHA256d + target checks) | ~16.5 us |
| duplicate check | 535 ns |
| ack (JSON + write) | ~23.7 us |
| counters/best/sample/vardiff | 815 ns |
| DB enqueue | 297 ns |
| total | ~44.8 us |

Validation dominates and is SHA256-bound: `make bench` measures 7.0 us for a
full (uncached) share validation and 2.19 us for one `SHA256d(80 B)` on this
CPU, which has no SHA-NI. `sp_sha256d` is OpenSSL's generic C implementation.
Per share the pool performs up to eight SHA256 compressions (coinbase,
merkle branch, midstate init, final block, second hash); that is the floor
without hardware SHA.

The ack hop is dominated by the socket write (and scheduler wakeups of the
peer), not by JSON construction: response JSON build is ~0.7 us p50, the
serialize+write is ~21 us p50 on this loaded host. There is no per-share
allocation or syscall to remove there without batching acks, which would
trade latency for throughput; rejected (see section 6).

## 4. Changes applied

### 4.1 Seq-keyed job snapshot cache

Every share copied the whole `struct sp_job` (9.6 KiB: raw and hex coinbase
parts, merkle branches, witness commitment...) under the job rwlock. The job
changes only when a new template arrives; `seq` is assigned under the write
lock on every replacement, so `(seq)` identifies the content exactly.

`sp_job_manager_snapshot_cached()` compares the cached seq under the read
lock and copies only on a mismatch. The session then uses a pointer to its
own cache instead of a stack copy, so a hit copies nothing. A hit is
byte-identical to a fresh snapshot by construction (same seq => same job).
Cost: 9.6 KiB per session (about 10 MiB at the default 1024 connections).

### 4.2 Session field copy without `snprintf`

`handle_submit` copied worker and user agent with `snprintf("%s")` under
`sessions_lock`; fixed-size fields are now copied with `memcpy` and a forced
terminator, shortening the lock hold.

### 4.3 Cached share target per session

`difficulty` changes only on authorize override / vardiff. `handle_submit`
now converts difficulty to target once per distinct difficulty instead of
once per share. Combined with the constant below, the hop went from 428 ns
to 84 ns.

### 4.4 Exact constant instead of `powl(2, 208)`

`sp_difficulty_to_target()` and `sp_target_difficulty()` recomputed
`65535 * 2^208` with `powl` on every share. It is replaced by the exact hex
float literal `0xffffp208L` (verified bit-identical to the old expression,
including converted targets for a spread of difficulties). No numeric change.

### 4.5 `mining.notify` serialized once per broadcast

The notify line depends only on the job, but `sp_pool_broadcast_job` built and
serialized a fresh JSON object for every session. It now serializes once and
writes the same bytes to each connection. Same bytes on the wire, same
json-c escaping; only the N-1 redundant serializations are gone. Broadcast p50
at 8 sessions dropped 102 -> 52 us; the win grows linearly with session count.

### 4.6 Per-session wakeup fd for TLS sessions

Thread-owned sessions (TLS, and SV2 control sockets) polled with a timeout;
output queued by the broadcaster was flushed only on the next timeout (up to
250 ms for TLS). Each such session now has an `eventfd` in its poll set and
writers wake it after appending; the poll timeout is a safety net only
(1000 ms). No lost wakeups: the eventfd counter is sticky, so a wake between
flush and poll still makes poll return immediately. Measured TLS delay:
52.6 ms -> 0.079 ms p50 (1+1), 107 ms -> 7.5 ms p50 skew (100+100).

### 4.7 Share sample copy without `snprintf`

`sp_pool_note_share_sample` copied the worker with `snprintf` while holding
`stats_lock`; now `memcpy` + terminator.

## 5. What was measured and left alone

- ZMQ hashblock -> mining.notify end to end: 104-111 us p50, 147 us max
  (includes the mock node's `getblocktemplate` HTTP round trip). The ZMQ
  callback runs on its own thread and refreshes immediately; the 1 s debounce
  only coalesces a second node reporting the same block. No added delay found.
- Job rebuild itself: midstate/merkle caching already exists in
  `share.c`; the remaining cost is SHA256.
- Event loop: edge-triggered epoll with an eventfd for cross-thread wakes;
  the 250 ms wait is a timer tick, not a latency bound for I/O (wake fd
  preempts it). Left unchanged.
- Stratum V2 job delivery: SV2 sessions polled their socket with a 1000 ms
  timeout and called `check_jobs()` after each wakeup, so an idle SV2 miner
  could learn about a new job up to 1 s late. Fixed after this audit: the
  per-session eventfd is now registered in the SV2 wait
  (`sp_sv2_wait_input`), so job delivery wakes the poll immediately
  (`tests/sv2_latency_test.py`: ~901 ms -> ~1.9 ms median).
- Startup: `sp_pool_init` fetches `getblockchaininfo` + `getblocktemplate`
  before listeners start, so the first accepted miner already has a job. The
  only cost is two sequential RPC round trips; they were left because
  `getblockchaininfo` is a one-line informational log and removing it saves
  one RTT at boot only.
- DB share path: enqueue is ~250-300 ns; the writer batches (default 128 ops
  / 20 ms) and commits on its own thread. Nothing on the mining hot path.
- Duplicate check: one global mutex, ~500 ns hold; at 3.5 k shares/s this is
  not a contended resource (measured p50 448-535 ns, p95 under 1.1 us).
- `ioThreads`: with the default 1, every plain V1 session of a pool is
  validated on one epoll-loop thread. `ioThreads > 1` binds one loop per
  thread with SO_REUSEPORT and spreads sessions; worth setting on a busy
  multi-ASIC deployment. Deployment advice, not a code change.

## 6. Rejected / proposed (not committed)

These are real latency sources but changing them trades durability or
correctness guarantees, so they need a decision:

1. **Block spool fsync on the submit path.** `sp_blocksubmit_enqueue` runs
   `open/write/fsync/rename` on the session thread *before* signalling the
   submit thread. Measured on this host: 4.0 ms per fsync vs 0.15 ms without.
   Dropping the fsync (or doing it after the RPC starts) would save ~4 ms on
   every found block, but a machine crash in the window could lose the spool
   copy. Proposal: enqueue and submit first, fsync afterwards from the submit
   thread, or accept page-cache durability (survives process crash, not power
   loss).
2. **Two synchronous DB statements before block submission.**
   `sp_pool_submit_block` inserts the block row and the forensics context
   with autocommit before enqueuing the candidate. Measured 2.05 ms median per
   statement (commit fsync) on a local cluster, so ~4 ms of delay before
   `submitblock` even starts. Proposal: enqueue first and persist afterwards,
   guarded against the status-regression race, or make the block row writes
   asynchronous like share rows.
3. **Ack batching.** The response write costs more than the JSON build.
   Coalescing all acks of one `recv` batch into one `send` would help
   pipelined miners but adds latency to the last share of a batch. Rejected
   for a latency audit.
4. **SHA256.** 2.19 us per `SHA256d(80 B)` with OpenSSL on a CPU without
   SHA-NI. A hand-written SHA256 or AVX2 multi-buffer hashing could improve
   it, but it is a correctness-critical rewrite; the existing implementation
   is the safest option.
5. **One send + lock per session in the broadcast loop.** A per-loop pending
   list would avoid walking every session on each broadcast at very high
   connection counts. Not measured as a bottleneck below ~1000 sessions.
6. **DB `synchronous_commit` / fsync policy** is PostgreSQL's; the pool does
   not change it. Share loss under overload is by design (queue full drops,
   never blocks mining).

## 7. Residual limits

- Share validation is SHA256-bound; without SHA-NI the pool spends several
  microseconds per share in hashing. At the measured 3.5 k shares/s that is
  a few percent of one core. The load generator rolls extranonce2 on every
  share, which is the worst case for the merkle/midstate cache (a real miner
  keeps it fixed while rolling the nonce and benefits more).
- Per-hop numbers on this host include scheduler and cold-cache effects; the
  end-to-end load-test p50 varies by a factor of ~1.5 between runs. Relative
  before/after numbers were taken back to back.
- The ZMQ end-to-end number includes a Python mock node; a real node's
  `getblocktemplate` (large template, tx list) will dominate that path.
- TLS miners now get notifies immediately, but TLS sessions are still one
  thread per connection; the write itself is done by the owner thread.

## 8. Gates

Run on the audited tree before the commit:

| Gate | Result |
|---|---|
| `make` | pass |
| `make test` | pass (all suites, 0 failures) |
| `make test-asan` | pass (ASan+UBSan, no reports) |
| `make tsan` | pass (no ThreadSanitizer reports) |
| `make fuzz` | pass (100000 iterations, seed 1, 0 crashes) |
| `make diff` | pass (40 cases, 0 mismatching fields vs the Go reference) |
