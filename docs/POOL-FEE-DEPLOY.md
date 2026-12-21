# Pool fee and coinbase tag deployment

## Evidence and decision

Block 24761915 was mined by the C pool with the coinbase tag `Spiral Pool C`
and paid the full 242.42734113 DGB reward to the miner, with no fee output.
The deployed binary already supports the fee output, so the running
configuration simply had `fee_percent: 0` (or no fee keys).

The user decided, for DGB:

| Setting | Value |
|---|---|
| `fee_percent` | `1` |
| `fee_address` | `D8L5M5ig4zq6BEYfMgLJvwZuaBxaCD3HNr` |
| `coinbase_text` | `0c0d3 pool` (replaces the current tag) |

The fee address does not have to be the pool payout address; the fee output
is a separate coinbase output.

## Tooling

`deploy/set-pool-fee.sh` (with `deploy/pool_fee_config.py`):

1. renders the edit to a temp file **in the same directory** as the live
   config (the live file is never truncated; a dry run uses a user temp dir);
2. validates the rendered file with `spiral-pool-c --check-config` **before**
   replacing the live config (`fee_address` is decoded by the config
   validator, so a typo cannot reach production);
3. backs the live config up to `/var/backups/spiral-pool-c-fee/<stamp>/`
   (directory 0700, files 0600, `meta.env` with the paths and unit);
4. replaces the live config with an atomic `rename` (symlinks are followed);
5. restarts only `spiral-pool-c@<coin>.service`, checks it is active, waits for
   the startup line in the journal, and (when a plain stratum port is
   configured) subscribes once and checks that the new coinbase tag appears in
   the first `mining.notify` coinb1. The probe is strict by default: a
   mismatch fails the apply;
6. on any command failure after the edit: restores the backup atomically,
   restarts the service with the old config, verifies it, and exits non-zero
   with a clear message. A SIGKILL in the short window between rename and
   restart is not covered by the trap; the printed backup path and the
   one-command rollback are the recovery.

If nothing needs to change, the script exits without a backup or restart.
It never prints config contents; only paths, key names and the fee percentage.

`pool_fee_config.py` imports the shared YAML helpers from `zmq_config.py`:
deploy the whole `deploy/` directory, not just the fee files.

## Production command (as root, from the repository)

```sh
sudo bash deploy/set-pool-fee.sh apply
```

Rollback (newest backup):

```sh
sudo bash deploy/set-pool-fee.sh rollback
```

or a specific backup:

```sh
sudo bash deploy/set-pool-fee.sh rollback /var/backups/spiral-pool-c-fee/20261219-120000
```

Useful options: `--dry-run`, `--no-restart`, `--no-probe`, `--lenient-probe`,
`--pool-bin PATH`, `--pool-config PATH`, `--pool-service NAME`.

## Other coins

`--coin` selects `/etc/spiral-pool-c/<coin>.yaml` and
`spiral-pool-c@<coin>.service`. A non-DGB coin needs an explicit fee address:

```sh
sudo bash deploy/set-pool-fee.sh apply --coin xec \
    --fee-address ecash:... --coinbase-text "0c0d3 pool"
```

## Verification

After a successful apply:

```sh
systemctl status spiral-pool-c@dgb.service --no-pager
journalctl -u spiral-pool-c@dgb.service -n 50
```

The script's own probe (a short subscribe-only session) proves the tag reached
the live job; `--check-config` now also decodes `fee_address`, and the
fee/coinbase output itself is covered by the existing job unit tests.

## Tests

`tests/deploy_fee_test.sh` (part of `make test`) runs the script against
fixtures in a temp directory without root: dry run (including in a
non-writable config directory), apply, idempotency, byte-for-byte rollback,
in-place update of existing keys (comment kept), invalid `fee_percent`,
invalid `fee_address`, symlinked configs, a missing final newline,
automatic rollback after a failed restart, a live stratum tag probe against
a running pool, and a check that sentinel passwords never reach the output.

Everything above was tested locally. The real service restart and the live
stratum probe only run on the production host with the command above.
