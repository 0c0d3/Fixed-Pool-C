# One-command production deployment

`deploy/production.sh` drives the whole deployment with a single command and a
single rollback. It reuses (does not reimplement) the helpers that already have
their own tests:

| Step | Helper / artifact |
|---|---|
| binary install | `build/spiral-pool` -> `/usr/local/bin/spiral-pool-c` (atomic rename) |
| DB migration | `deploy/sql/block-forensics.sql` (additive `spc_*` columns) |
| fee + coinbase tag | `deploy/set-pool-fee.sh` (with `--no-restart`) |
| ZMQ node/pool config | `deploy/enable-zmq.sh` (with `--no-restart`) |
| verification | unit state, API `/health`, ZMQ subscription line, stratum tag probe |

## The command

From the repository, as root on the production host:

```sh
sudo bash deploy/production.sh apply
```

Rollback (the newest backup):

```sh
sudo bash deploy/production.sh rollback
```

or a specific deployment:

```sh
sudo bash deploy/production.sh rollback /var/backups/spiral-pool-c-production/20261219-120000
```

## What `apply` does

1. **Preflight** (nothing is written): root, readable pool/node configs, the
   built binary, the helpers and the migration, `spiral-pool-c --check-config`
   on the *current* pool config, and the two systemd units loaded.
2. **Backup** into `/var/backups/spiral-pool-c-production/<stamp>/`
   (directory 0700, files 0600): the installed binary (if any), the pool YAML,
   the node config and a `meta.env` with the paths and unit names. Allocation is
   atomic (`mkdir` loop), so concurrent runs never share a directory.
3. **Install the binary** atomically (temp file in the target directory,
   mode 0755, root-owned, rename). Identical content is a no-op.
4. **DB migration exactly once**: the database connection settings are read
   from the pool YAML by `deploy/db_config.py` into a 0600 env file (never
   printed); if `blocks_<pool>.spc_found_at` already exists the migration is
   skipped, otherwise the idempotent SQL is applied with `psql`.
5. **Fee + coinbase tag** through `set-pool-fee.sh --no-restart --no-probe`
   (it renders, validates with the newly installed binary and renames
   atomically).
6. **ZMQ** through `enable-zmq.sh --no-restart` (node `zmqpubhashblock` + pool
   per-node `zmq` block, validated).
7. **Restart** the node only when its config changed, then wait for node RPC
   (`digibyte-cli -conf=<node conf> getblockchaininfo`) to answer - after a
   restart the daemon can spend minutes verifying the chain (DigiDollar supply
   check, block index) and the pool's `/health` is correctly `rpc_down` during
   that window. Warmup is waited out (default 15 min, `--node-rpc-timeout`),
   not treated as failure. Only then the pool is restarted.
8. **Verify**: both units active, pool startup in the journal, ZMQ
   subscription line, API `/health` retried for a bounded window (default
   3 min, `--api-timeout`; 503 during warmup is retried with progress
   messages), and the stratum coinbase tag probe. A 503 whose `reasons` only
   mention *other* pools does not fail this deployment; `db_down` or a reason
   for this pool does. IPv6 `api_bind_address` values are bracketed in the
   URL.

If everything is already current (same binary, configs and DB columns) and no
earlier run left a pending restart, the script reports `already up to date`
and restarts nothing. `--force-restart` overrides that. Runs are serialised
with `flock` on `$BACKUP_ROOT/.lock`; a second apply/rollback is refused.

## Failure behaviour

SIGINT/SIGTERM/SIGHUP after the backup run the same rollback as a failed
command. Any failure (DB error, helper rejection, restart failure, inactive
unit, missing subscription, API down, tag probe) restores the binary and both
configs, restarts the affected units with the previous config and prints
exactly what was rolled back, for example:

```
apply: FAILED: verification failed
apply: rolling back to the backup in /var/backups/spiral-pool-c-production/...
  restored /etc/spiral-pool-c/dgb.yaml
  restored /mnt/bchn-data/dgb-node/digibyte.conf
  restored binary /usr/local/bin/spiral-pool-c
  kept the additive DB columns (no data was removed; they are harmless)
  restarted digibyted-dgb.service with the previous config
  restarted spiral-pool-c@dgb.service with the previous config
```

The additive DB migration is intentionally **not** rolled back: dropping the
`spc_*` columns would destroy forensic data and they are nullable/harmless to
the Go pool and dashboard.

A SIGKILL (or a power loss) between the config rename and the restart cannot
be trapped. A pending-restart marker is written before the edits; the next
`apply` sees it, refuses the "up to date" shortcut and restarts the pool. The
backup path printed by the script and the `rollback` command are the other
recovery. A `--no-restart` run intentionally keeps the marker.

## Options

```
--coin NAME          default dgb
--pool-config PATH   default /etc/spiral-pool-c/<coin>.yaml
--node-conf PATH     default /mnt/bchn-data/dgb-node/digibyte.conf (DGB)
--pool-service NAME  default spiral-pool-c@<coin>.service
--node-service NAME  default digibyted-<coin>.service
--install-path PATH  default /usr/local/bin/spiral-pool-c
--binary PATH        default <repo>/build/spiral-pool
--backup-dir PATH    default /var/backups/spiral-pool-c-production
--endpoint URL       ZMQ endpoint, default tcp://127.0.0.1:28332
--fee-percent N      default 1
--fee-address ADDR   default D8L5M5ig4zq6BEYfMgLJvwZuaBxaCD3HNr for DGB
--coinbase-text T    default "0c0d3 pool"
--node-id ID         limit the ZMQ edit to one node
--api-url URL        override the API check URL
--node-cli PATH      node CLI for the warmup wait, default digibyte-cli
--node-datadir PATH  passed to the node CLI when set
--node-rpc-timeout S max node warmup wait after a restart, default 900
--api-timeout SECS   max /health retry window, default 180
--wait SECS          unit/startup wait, default 90
--dry-run            print the plan; write and restart nothing
--no-restart         install/edit/migrate only (tests)
--no-probe           skip the stratum coinbase-tag probe
--force-restart      restart even when everything is already current
```

`--dry-run` works without root (as long as the configs are readable) and
changes nothing.

## Tests

`tests/production_test.sh` (part of `make test`) runs the whole script against
fake `systemctl`/`journalctl`/`psql`/`curl`, temp configs and a temp install
path, without root:

- happy path (binary installed, migration applied once, fee + ZMQ edited,
  units restarted, backup 0700/0600);
- second apply is a no-op;
- manual rollback restores configs and binary (including when no binary
  existed before);
- node warmup (RPC "loading" for several checks) is waited out and the pool is
  only restarted afterwards; API 503s are retried, a 503 caused by a sibling
  pool is accepted, and an IPv6 bind address builds a bracketed URL;
- SIGTERM during warmup rolls back; after SIGKILL the pending marker makes the
  next apply restart the pool instead of claiming "up to date";
- concurrent applies are refused by the lock;
- a failure at each stage triggers the full rollback: DB, fee helper, ZMQ
  helper, binary install, node restart, pool restart, unit not active, ZMQ
  verification, node RPC timeout, API;
- sentinel passwords never appear in any output.

The real node/pool restarts and the production database can only be exercised
on the production host with the command above.
