# Block submission forensics and the block timestamp fix

## Why

The 24761327 orphan investigation could only see `created` in the blocks
table. The prevhash, header ntime, template id, submit window and the raw
`submitblock` answer were not persisted, so classifying the orphan required
the node's journal and still left the timestamp artifact unexplained.
Everything below is additive: the Go schema, the Go pool and the dashboard
keep working unchanged.

## Block row columns

`deploy/sql/block-forensics.sql` adds nullable, default-less `spc_*` columns
to every `blocks_<pool>` table (idempotent `ADD COLUMN IF NOT EXISTS` inside a
`DO` block over `pg_tables`):

| Column | Meaning |
|---|---|
| `spc_prevhash` | prevhash hashed in the header (Stratum wire order) |
| `spc_ntime` | header ntime of the submitted block |
| `spc_template_id` | getblocktemplate job id the block was assembled from |
| `spc_found_at` | absolute find time (`TIMESTAMPTZ`) |
| `spc_submit_started` | start of the `submitblock` RPC (`TIMESTAMPTZ`) |
| `spc_submit_finished` | end of the `submitblock` RPC (`TIMESTAMPTZ`) |
| `spc_submit_result` | exact BIP22 result string (`NULL`: no answer yet, empty: node returned null/accepted, e.g. `inconclusive`) |
| `spc_submit_error` | RPC/transport error text when there was no node answer |
| `spc_submit_attempts` | attempts made by the submission pipeline |
| `spc_submitted_node` | node id used for the submission |

Apply once per database as a role that owns the tables:

```sh
sudo -u postgres psql -d spiralstratum -f deploy/sql/block-forensics.sql
```

Without the migration the pool still runs: the first forensic write logs
`block forensic columns missing on blocks_<pool>` and is then skipped. The
columns are written on a best-effort basis; a failure never affects mining or
block submission.

The pending-block spool (`SPBLOCK1` files) carries the same fields
(`prevhash=`, `ntime=`, `template=`, `found=`, `submit_started=`,
`submit_finished=`, `submit_result=`, `submit_error=`, `node=`), so a crash or
node outage keeps the forensic context across restarts. Older spool files
without those keys are still replayed.

## Classifying an orphan now

For a row with `status = 'orphaned'`:

1. `spc_submit_result = 'inconclusive'` (or `inconclusive-not-best-prevblk`)
   means the node accepted the block as valid but a competing block won the
   height: a normal race.
2. `bad-prevblk`, `high-hash`, `time-too-new`, ... is a rejection: the pool
   built on a wrong/stale template or the share validation let something
   through.
3. Compare `spc_found_at`/`spc_submit_started` with the node's tip: if the
   previous tip was already replaced before `spc_found_at`, the template was
   stale (see `docs/ZMQ-LATENCY.md`).
4. `spc_prevhash` + `spc_ntime` reconstruct exactly which template was hashed,
   and `spc_template_id` ties it to the GBT poll / ZMQ refresh that produced
   it.

## The API timestamp artifact (root cause)

The blocks table stores `created TIMESTAMP` (without time zone)
`DEFAULT NOW()`. PostgreSQL converts `NOW()` (a `TIMESTAMPTZ`) to a
`TIMESTAMP` using the session `TimeZone`, so the stored value is **wall-clock
time in the writer's zone**, not UTC. The API then did
`EXTRACT(EPOCH FROM created)`, which interprets a `TIMESTAMP` as if it were
UTC. On a host at UTC-3 every row appeared exactly 3 h early; rows written by
sessions with another zone explain why only some rows were off.

The fix in `sp_db_recent_blocks()`:

- new rows carry `spc_found_at` (`TIMESTAMPTZ`), which is unambiguous and is
  used first;
- historical rows without it are read with
  `EXTRACT(EPOCH FROM (created AT TIME ZONE current_setting('TimeZone')))`,
  i.e. the stored wall clock is interpreted in the reader's session zone
  instead of being assumed UTC.

The legacy column type is unchanged, so the Go migrator and dashboard keep
working. Rows written under a different session zone than the reader's cannot
be repaired automatically (the zone is not stored per row); that is why new
rows get the absolute `spc_found_at`.

## Tests

- `make test` runs `tests/db_test.sh` against an ephemeral PostgreSQL with
  `timezone=Etc/GMT+3`: it verifies every forensic column round-trips, that
  the API epoch prefers `spc_found_at`, that a legacy row at 23:43:22 returns
  the 02:43:22 UTC epoch, and that a table without the migration is handled
  gracefully.
- `tests/db_compat_test.sh --local` checks the Go schema contract is
  unchanged (extra `spc_*` columns are reported as notes, never failures).
