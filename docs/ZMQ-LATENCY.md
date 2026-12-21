# Instant block notifications (ZMQ) and DGB deployment

## Why

The pool rebuilds its mining job from `getblocktemplate` every
`job_rebroadcast` seconds (30 s by default). With DigiByte's ~15 s block
spacing, miners routinely hash a template whose tip is already one or two
blocks old. When a block is found in that window it can lose a normal race to
a competing block that the node learned first.

The orphan investigation of height 24761327
(`/tmp/opencode/dgb-orphan-24761327/REPORT.md` on the investigation host)
measured exactly this: the competing block reached the node at 02:43:10, the
pool found its block at 02:43:22, and the next `CreateNewBlock()` poll only
ran at 02:43:35. ZMQ was not in effect, so nothing told the pool that the tip
had moved 12 s earlier.

ZMQ `hashblock` closes that gap: the node pushes every new tip and the pool
fetches a fresh template immediately.

## What the C pool does

`src/zmq.c` runs one SUB thread per configured node endpoint and subscribes to
`hashblock`. A message is the standard three-frame multipart message
`[topic][32-byte block hash][4-byte little-endian sequence]`; the complete
message is drained before the callback runs, so a foreign or malformed topic
can never desynchronise the stream.

The callback (`src/main.c`) runs on the ZMQ thread and calls
`sp_pool_refresh_job()`, the same path as the periodic poll:

- the job manager serialises refreshes with `refresh_lock` and swaps the
  template under its rwlock, so the poll loop and ZMQ cannot corrupt it;
- the RPC client is copied under `rpc_lock`; each caller owns its copy;
- session notification takes `sessions_lock` and per-session references, so
  the callback cannot use a session after it is freed;
- shutdown order in `main.c` is API, then `sp_zmq_stop()` (joins every ZMQ
  thread), then `sp_pool_stop()`/`sp_pool_destroy()`. The callback's `arg`
  (pool + watch) therefore cannot outlive the pool. `sp_zmq_stop()` also calls
  `zmq_ctx_shutdown()` from the main thread to wake a blocking receive
  immediately instead of waiting for the receive timeout.

Several nodes of one coin share a per-pool debounce (1 s): the same block
arriving from two nodes triggers one `getblocktemplate`, not two.

Reconnects: the thread recreates its socket with exponential backoff
(250 ms to 5 s) after a transport error and keeps retrying until stop. ZMQ
itself reconnects dropped TCP peers transparently.

## Configuration

Per node, in the pool YAML:

```yaml
coins:
  - symbol: DGB
    # ...
    nodes:
      - id: primary
        host: 127.0.0.1
        port: 14022
        user: rpcuser
        password: "..."
        zmq:
          enabled: true
          endpoint: "tcp://127.0.0.1:28332"
```

`zmq.enabled: true` requires `zmq.endpoint`; the endpoint must be `tcp://` or
`ipc://`. This is validated at startup (`--check-config` also catches it), and
the config is rejected otherwise. On the DigiByte node (`digibyte.conf`):

```
zmqpubhashblock=tcp://127.0.0.1:28332
```

The node and the pool must agree on the endpoint. If the pool is not on the
node host, use the node's reachable address and firewall the port.

## Production deployment (one command)

From the repository, as root on the production host:

```sh
sudo bash deploy/enable-zmq.sh apply
```

That command:

1. backs up `/etc/spiral-pool-c/dgb.yaml` and
   `/mnt/bchn-data/dgb-node/digibyte.conf` into a root-only
   `/var/backups/spiral-pool-c-zmq/<timestamp>/` (0700 dir, 0600 files,
   `meta.env` with the paths);
2. adds `zmqpubhashblock=tcp://127.0.0.1:28332` to the node config;
3. adds `zmq: {enabled: true, endpoint: ...}` to every DGB node in the pool
   config (or only `--node-id ID` when nodes live on different hosts);
4. validates the edited pool config with `spiral-pool-c --check-config` and
   restores both backups if it does not parse;
5. restarts only the service whose config changed (node first, then pool),
   waits for RPC/startup, and on any command failure after the edits restores
   both backups and brings the services back on the previous config;
6. verifies `zmq: subscribed to hashblock on ...` in the pool log (only when
   the pool was restarted; a node-only change is proven by the next block) and
   waits for the next block to confirm
   `zmq hashblock received coin=DGB, refreshing job`.

A standalone `verify` starts its journal window at the unit's start time, not
a fixed 10 minutes. `rollback` restores both files but restarts only the unit
whose config actually differs.

Nothing is printed from either config; the script only reports paths,
structure and the endpoint.

Rollback (newest backup):

```sh
sudo bash deploy/enable-zmq.sh rollback
```

or a specific backup:

```sh
sudo bash deploy/enable-zmq.sh rollback /var/backups/spiral-pool-c-zmq/20261219-024500
```

The rollback restores both files, restarts the node then the pool, and checks
that the pool service is active.

Useful options: `--dry-run` (plan only), `--endpoint tcp://HOST:PORT`,
`--pool-config PATH`, `--node-conf PATH`, `--node-id ID`, `--pool-bin PATH`,
`--wait-block SECS`, `--no-restart`. See `deploy/enable-zmq.sh --help`.

If the pool binary is not installed in `PATH`, pass it explicitly:

```sh
sudo bash deploy/enable-zmq.sh apply --pool-bin /opt/spiral-pool-c/spiral-pool
```

## Verification

```sh
sudo bash deploy/enable-zmq.sh verify
```

This checks the node RPC, the subscription line in the pool journal, and waits
for a new block to observe the immediate job refresh. Manual checks:

```sh
journalctl -u spiral-pool-c@dgb.service | grep "zmq:"
digibyte-cli -datadir=/mnt/bchn-data/dgb-node getzmqnotifications
```

The second command shows the node's active publishers.

## Troubleshooting

- `zmq: unsupported endpoint` / config error: endpoint must be `tcp://` or
  `ipc://`.
- Subscribed but no `hashblock received`: check
  `getzmqnotifications` on the node and that both sides use the same port;
  `zmqpubhashblock` requires the node to have been restarted.
- The node publishes on `127.0.0.1` only; a pool on another host needs the
  node to bind a reachable address.
- No new block during verification is only a timeout: the subscription can
  still be healthy. Re-run `verify` or watch the journal.

## Tests

- `tests/unit.c` starts a real local ZMQ PUB, verifies multipart parsing,
  malformed-message draining, and that `sp_zmq_stop()` joins the callback
  thread; it also checks the per-node config validation.
- `make tsan` runs `tests/tsan_stress.py` with `tests/zmq_pub.c`, so the ZMQ
  callback races against job rebroadcast and session churn under
  ThreadSanitizer.
- `tests/deploy_zmq_test.sh` (part of `make test`) exercises the deployment
  script against fixtures: dry-run, apply, idempotency, rollback, invalid
  endpoint, multi-host selection, and that no secret reaches stdout.

Everything above runs without root or production access. The actual DGB node
restart and a live hashblock can only be verified on the production host with
the command in "Production deployment".
