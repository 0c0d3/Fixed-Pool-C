# Bug hunt report - spiral-pool-c

Date: 2026-12-15
Base commit: `d6b70eb` (clean tree; `SUPERVISOR.md` had unrelated uncommitted
changes from the supervisor and was left untouched / out of this commit).
Scope: C sources under `src/` (~13k lines) plus the Python integration tests.
Reviewed in depth: `stratum.c`, `share.c`, `vardiff.c`, `job.c`, `crypto.c`,
`rpc.c`, `sv2_encoding.c`, `sv2_noise.c`, `sv2_session.c`, `config.c`, `api.c`,
`db.c`, `log.c`, `zmq.c`, `tls.c`, `main.c`.

## Bugs found and fixed

### SP-01 - submitblock requests were capped at 64 KiB: large blocks unsubmitable
- File: `src/rpc.c:436-500` (`rpc_call_once`)
- Description: the JSON request body was built in `char body[64*1024]`. A block
  is sent hex-encoded inside `params`, so any block larger than ~32 KiB made
  `snprintf` overflow the buffer and the call failed with "RPC request too
  large" - the found block was never submitted.
- Impact: **high** - a found block above ~32 KiB (i.e. almost any real block)
  is lost on submit.
- Fix: size the body dynamically (`snprintf(NULL, 0, ...)` + `malloc`).
- Verification: `tests/rpc_mock_test.py` now uses a 40 KB template tx, so the
  assembled block (and the submitblock body) exceeds 64 KiB; "submitblock
  called once/twice" and "submitted header matches mined header" pass. Without
  the fix the mock receives no submitted block.

### SP-02 - Every accepted SV2 share was recorded twice in the stats ring
- File: `src/sv2_session.c:688-718` (`handle_submit`)
- Description: `sp_pool_note_share_sample` was called twice per accepted share:
  once with the bare worker name and once with the full identity
  (`address.worker`).
- Impact: SV2 shares/difficulty were double counted: dashboard hashrate
  (d1/d5/d15) doubled and each share appeared as two workers.
- Fix: keep only the full-identity sample.
- Verification: `tests/sv2_test.py` enables the API and asserts that no share
  is attributed to the bare worker name while the full identity has shares.

### SP-03 - SetCustomTarget disabled vardiff even when the request was ignored
- File: `src/sv2_session.c:875-903` (`handle_set_custom_target`)
- Description: `ch->manual_diff = 1` was set before the
  `allowMinerOverride` check, so a miner sending SetCustomTarget on a pool that
  forbids overrides silently pinned the channel difficulty (vardiff off).
- Impact: a miner can freeze its own retargeting (and skew the pool's share
  rate window) despite the policy saying no.
- Fix: only mark the channel manual after the override is accepted.
- Verification: code review; the existing SV2 end-to-end tests still pass.

### SP-04 - Ban ring stopped rotating after SP_MAX_BANS bans
- File: `src/stratum.c:391-420` (`pool_is_banned` / `pool_ban`)
- Description: `ban_count` was capped at `SP_MAX_BANS`, but it was also used
  as the ring slot (`ban_count % SP_MAX_BANS`), so every ban after the first
  256 overwrote slot 0 and the other 255 entries never expired out.
- Impact: bans are ineffective/incorrect once the ring is full (an old IP can
  stay banned for a long time, a new offender is not banned).
- Fix: keep `ban_count` as a monotonic total; bound only the iteration.
- Verification: code review (no test hook for the static ban ring).

### SP-05 - Destroying an uninitialized mutex when pthread_mutex_init fails
- File: `src/stratum.c:1487-1495` (`listen_thread`)
- Description: on `pthread_mutex_init(&s->write_lock)` failure the code called
  `session_free(s)`, which calls `pthread_mutex_destroy(&s->write_lock)` on a
  mutex that was never initialized (UB).
- Impact: undefined behaviour on an OOM-ish failure path.
- Fix: close the fd and free the session directly (no TLS session exists yet).
- Verification: code review (fault injection would be needed for a test).

### SP-06 - Wrong cleanup label leaked node_info_lock on test-template failure
- File: `src/stratum.c:1574-1580` (`sp_pool_init`)
- Description: after `sp_job_manager_load_static` failed the code jumped to
  `fail_dups`, skipping `pthread_mutex_destroy(&pool->node_info_lock)` even
  though that mutex had already been initialized.
- Impact: resource leak/UB at shutdown of a failed init.
- Fix: jump to `fail_node_info`.
- Verification: code review.

### SP-07 - mining.suggest_difficulty ignored integer JSON values
- File: `src/stratum.c:1065-1080` (`handle_suggest_difficulty`)
- Description: only `json_type_double` was accepted. json-c parses `[1024]` as
  `json_type_int`, so the most common form sent by miners was ignored.
- Impact: miner difficulty suggestions silently not applied.
- Fix: accept `json_type_int` as well (converted with `json_object_get_double`).
- Verification: code review; the existing V1 client tests still pass.

### SP-08 - RPC errors were retried 3x despite the comment saying they are not
- File: `src/rpc.c:560-590` (`sp_rpc_call`)
- Description: the non-retry check was `strncmp(last_err, "RPC error", 9)`, but
  daemon JSON-RPC errors are formatted as `"HTTP <code>: RPC error ..."`, so the
  prefix never matched and deterministic errors were retried three times.
- Impact: 3x node load and ~400 ms extra latency per failed refresh/submit;
  also duplicates a failed submitblock.
- Fix: `strstr(last_err, "RPC error")`.
- Verification: `tests/rpc_error_test.py` asserts fewer than 3
  getblocktemplate attempts for one daemon error (observed 2: init + one loop).

### SP-09 - Uninitialized reads in the SV2 fuzz harness
- File: `src/sv2_encoding.c:898-915` (`sp_sv2_fuzz`)
- Description: `sp_sv2_decode_header(buf, ...)` and `switch (buf[0] % 14)` read
  `buf` even when the generated message length was shorter than the header or
  zero.
- Impact: UB in the fuzz target (would trip MSan).
- Fix: only decode the header when `len >= SP_SV2_HEADER_SIZE`; skip the
  decoder switch when `len == 0`.
- Verification: `make fuzz` (100000 iterations) passes.

### SP-10 - Fuzz harness could feed a truncated snprintf length
- File: `src/stratum.c:2205-2214` (`sp_stratum_fuzz`)
- Description: `len = n` from `snprintf` without checking it against `buf`.
  If truncated, `session_feed` would read past the buffer.
- Impact: latent OOB read in the fuzz target (not reachable with current sizes).
- Fix: clamp/reject `n >= sizeof(buf)`.
- Verification: `make fuzz` passes.

## Residual risks / known limitations (not fixed)

- `sp_job_manager_refresh` treats a template as unchanged when height, prevhash,
  version and nbits match; changed transactions/coinbasevalue/ntime are not
  rebroadcast until one of those changes (`src/job.c:907-920`). Intentional to
  avoid job spam, but it means mempool updates are delayed.
- `get_json_u32`'s string branch uses `strtoul`; on 32-bit `unsigned long`,
  `"-1"` would wrap to `0xffffffff` and pass the range check
  (`src/job.c:687-699`). This platform is 64-bit.
- `handle_configure` accepts `"-1"` for the version mask on 32-bit `unsigned
  long` (`src/stratum.c:1029-1034`); no leading-sign check.
- Base58 address versions are always mainnet for BTC/DGB
  (`src/job.c:275-283`); testnet/regtest base58 payouts are not decoded.
- Bech32/CashAddr decoders do not verify that the HRP/prefix matches the coin
  (`src/job.c:191-273`, `301-399`).
- `sp_sv2_noise_server` waits up to 2 s for an optional act3 on every
  connection (`src/sv2_noise.c:1276-1342`).
- `sp_api` block classification does one `getblockhash` RPC per block row per
  request (`src/api.c:222-250`); correct but expensive with a slow node.
- MHD's default single event-loop thread makes the static buffer in
  `classified_block_status` safe today; a future `MHD_USE_THREAD_PER_CONNECTION`
  would make it a race.
- Exact-4 MiB config files are rejected (off-by-one in `yaml_load_file`,
  `src/config.c:286-295`).

## Verification (fresh logs in evidence/bughunt-2026-12-15/)

```bash
cd /home/e/Documentos/Proyecto predeterminado/spiral-pool-c
make            # exit 0
make test       # exit 0 (224 PASS, 0 FAIL)
make test-asan  # exit 0 (149 PASS, 0 FAIL, no ASan/UBSan reports)
make tsan       # exit 0 (no ThreadSanitizer reports)
make fuzz       # exit 0 (100000 iterations, 0 crashes)
```

Logs: `evidence/bughunt-2026-12-15/{make,test,test-asan,tsan,fuzz}.log`.
Targeted regression runs: `rpc_mock_test.py`, `rpc_error_test.py`, `sv2_test.py`
(all 0 failures).

# Deep audit pass 2 - production paths (2026-12-15)

Base: `5f9fb73` (the deployed 8514a4c source plus a docs commit). Every module
under `src/` was read line by line and compared against the Go reference where
a semantic question existed. Priority order: block assembly/submission, share
validation V1/SV2, concurrency, job manager, SV2, DB, parsers, memory safety.

| ID | Sev | Estado | Hallazgo | Evidencia |
|---|---|---|---|---|
| SP-11 | ALTA | **FIXED** | Version rolling applied the BIP320 mask with clear-then-set. Miners only OR their bits onto the base version and DigiByte sets `0x00800000` *inside* the mask, so the pool hashed a different header than the miner (rolled shares rejected, found block with an invalid version). The Go reference documents the same incident and uses OR. `src/share.c` now does `job->version \| (bits & mask)`. | `tests/unit.c` `test_version_rolling` (base `0x20800202`, bits `0x02768000`, no-bits case) + `rpc_mock_test.py` mining with the OR formula against a template version carrying `0x00800000`. |
| SP-12 | MEDIA | **FIXED** | `mining.configure` advertised daemon-fixed version bits as rollable (`mask` was not cleared against the current template version). `src/stratum.c` now does `mask &= ~job.version`, like the Go's `mask &^= baseVersion`, and no longer falls back to the full mask when the intersection is empty. | `rpc_mock_test.py`: template version `0x20800202`, miner requests `1fffe000`, pool answers `0x1f7fe000`. |
| SP-13 | MEDIA | **FIXED** | After a job was older than `job_rebroadcast`, the main loop refreshed **every second** (the unchanged template never advanced `created`) and every refresh was broadcast with `clean_jobs=true`, dropping miners' in-flight work each time. `src/job.c` advances `created` on an unchanged template; `src/stratum.c` broadcasts `clean` only when the job actually changed. | `rpc_mock_test.py` (`job_rebroadcast: 2s`): no clean notify after the initial one and <= 3 notifies in 5 s (was 5). |
| SP-14 | ALTA | **FIXED** | XEC blocks were built without the mandatory MinerFund/StakingRewards coinbase outputs from `coinbasetxn` and paid the full `coinbasevalue` to the pool, so a found XEC block would be rejected by consensus. `src/job.c` now includes both outputs, deducts their `minimumvalue` from the pool reward and writes bounded varint lengths. | `rpc_mock_test.py` XEC session: outputs `[value-mf-sr, mf, sr]`, scripts decoded from the cashaddr / template hex, legacy coinbase submitted. |
| SP-15 | ALTA | **FIXED** | DGB templates may carry `default_oracle_commitment` (DigiDollar); the Go copies it verbatim as a zero-value coinbase output or the block is rejected. It was ignored. `src/job.c` appends it after the witness commitment, still with a zero value. | `rpc_mock_test.py` DGB session: third output equals the template script and the witness commitment stays in place. |
| SP-16 | MEDIA | **FIXED** | The optional Noise act3 probe stopped as soon as 48 bytes were buffered. A fragmented 80-byte act3 (64-byte ElligatorSwift static + tag) was then judged "absent", the leftover bytes were fed to the frame reader and the connection died - the Braiins reconnect loop. `src/sv2_noise.c` now accumulates up to 80 bytes (bounded to 1 s) before deciding. | `tests/sv2_interop_local_test.py` new case: act3 through a proxy that re-chunks client->server data at 48 bytes with 150 ms gaps (fails on the old code, passes now). |
| SP-17 | MEDIA | **FIXED** | `session_raw_write` retried `EAGAIN` forever: one miner that stopped reading could pin the job broadcaster (and shutdown) indefinitely. `src/stratum.c` now gives up after 30 s without write progress, marks the session closing and drops it. | Code review; the socket already had `SO_SNDTIMEO=10s`, the loop had no budget. |
| SP-18 | MEDIA | **FIXED** | SV2 shares were validated against the channel's *current* target. After a vardiff retarget, shares already in flight for the previous job were rejected. `src/sv2_session.c` now validates against the difficulty stored with the referenced job, as the Go does (`share.Difficulty = job.difficulty`). | Code review against `internal/stratum/v2/server.go` (`newShare`) and `internal/shares/validator_v2.go`. |
| SP-19 | BAJA | **FIXED** | A block that lost the height race was written to the DB as `orphan`; the Go schema/panel uses `orphaned`. `src/stratum.c`, `src/sv2_session.c` and the API classification now use `orphaned`. | `make test` (API contract) + Go `pool.go` status strings. |
| SP-20 | BAJA | **FIXED** | `/api/stats`, `/api/pool` and `/api/users` built the blocks array two (or four) times per request, each run doing a DB query plus one `getblockhash` RPC per pending row. `src/api.c` reuses one array with a refcount. | `tests/api_contract_test.py` + review. |
| SP-21 | BAJA | **FIXED** | The optional 6th `mining.submit` param (`version_bits`) was required to be a string; a miner sending `null` got `-32602`. `src/stratum.c` now ignores a non-string 6th param like the Go. | `make test` (V1 client tests). |
| SP-22 | BAJA | **FIXED** | Config accepts `coinbase_script_hex` up to 256 bytes, but the job used a 64-byte buffer (job build failed) and a 1-byte output script length. `src/job.c` uses `SP_MAX_ADDR` and varint lengths. | `rpc_mock_test.py`: XEC pool configured with a 256-byte payout script; the parsed coinbase output keeps all 256 bytes (multi-byte varint length). |

## Residual risks after pass 2

- SV2 hardcodes the extranonce layout `extranonce1=4 + extranonce2=8` (like the Go
  reference). A config with `extranonce2_size != 8` would break SV2 (V1 still
  works); production uses 8.
- V1 requires `ntime >= job.ntime` (the Go allows -7200 s); the worker name in
  `mining.submit` must match the authorized one (the Go ignores it).
- A block whose job is replaced between validation and `submitblock` is dropped
  as stale. Fixing it properly needs job history with the template transactions
  (the Go keeps a job history and a block WAL).
- The duplicate ring holds 4096 hashes (a replay window of seconds at high
  share rates).
- A slow-reading peer can still stall a broadcast for up to 30 s (bounded now).
- Exact-4 MiB config files are still rejected; `sslmode` and the RPC TLS
  defaults are unchanged.

## Verification of pass 2

Logs in `/tmp/opencode/` during the run; the commands are the Makefile gates:

```bash
make            # exit 0, no warnings
make test       # exit 0, 0 failures (unit, V1, RPC mock, multiport, TLS, API, SV2, SV2 interop, DB)
make test-asan  # exit 0, no ASan/UBSan/LSan reports
make tsan       # exit 0, no ThreadSanitizer reports
make fuzz       # exit 0, 100000 iterations, 0 crashes
make bench      # see RESULT.md
```

Every new targeted regression (version-rolling mask/OR, periodic rebroadcast,
fragmented act3) was also run against the pre-fix sources (temporary `git
stash` of the touched `src/` files): it fails there and passes with the fix.

# Fine audit pass 3 - differential against the Go reference (2026-12-15)

Base: `e8455e8` (async batched PostgreSQL writer, deployed on the 4 real pools).
Scope: the async DB queue, the recent SP-11..SP-22 fixes for regressions, and a
new byte-for-byte differential harness against the Go pool. Every module also
went through `gcc -fanalyzer`.

## Method

- `tests/diff_harness.c` generates random-but-valid getblocktemplate replies and
  share inputs (heights at BIP34/target boundaries, 0..40 transactions, witness
  and non-witness templates, XEC MinerFund/StakingRewards, DigiDollar oracle,
  output scripts of 1..256 B, version/mask combinations, 500 cases per seed).
  It runs the real C code - `build_gbt_job` through a `SP_TEST_BUILD` hook,
  then `sp_share_validate`/`sp_share_merkle_root`/coinbase/witness/block
  assembly - and prints one canonical line per case.
- `tests/go_diff/` holds build-tagged (`diffharness`) harness files overlaid on
  a copy of the Go reference (`/tmp/opencode/go-ref`). They call the Go pool's
  own `buildCoinbase`, `buildMerkleBranches`, `formatPrevHash`,
  `computeMerkleRoot`, `buildBlockHeader`, `buildFullBlock` and
  `coinbaseWithWitnessNonce`, not a reimplementation.
- `tests/diff_compare.py` reports every differing field. `make diff` runs the
  whole loop; `make diff-asan` runs it under ASan/UBSan/LSan.
- `tests/prop_test.c` (new, part of `make test` and `make test-asan`) covers the
  size boundaries directly: extranonce sizes 0..32, merkle depths 0..32,
  CScriptNum boundaries 0..0xffffffff, witness conversion of random 10..4096 B
  transactions and of a 100-output coinbase, hex decoding up to 10000 B into a
  256 B buffer, and the 80-byte header layout.

## Bugs found and fixed

| ID | Sev | Estado | Hallazgo | Evidencia |
|---|---|---|---|---|
| SP-23 | BAJA (consenso en cadena nueva/regtest) | **FIXED** | The BIP34 height push was always a data push: height 1 was `01 01` instead of `OP_1` (`0x51`), height 0 `01 00` instead of `OP_0`. Bitcoin Core rebuilds the expected prefix with `CScript() << nHeight`, so a coinbase for heights 1..16 is rejected as invalid; the Go reference also uses `OP_N`. `sp_script_num_push` now follows the CScript encoding. | Differential: before the fix 28/200 cases differed and all had height in {0,1,2,15,16}; after it 2000 cases (400 x seeds 1,7,23,42,99) have 0 differing fields. `tests/unit.c test_script_num_push` updated (OP_0/OP_N/17/127/128/... bounds). |
| SP-24 | BAJA | **FIXED** | `sp_build_coinbase` accepts NULL with length 0 but then called `memcpy(dst, NULL, 0)`, which is undefined behaviour (UBSan: "null pointer passed as argument 2"). Guarded the four copies. | UBSan caught it in the new property test; `make test-asan` green after the fix. |
| SP-25 | BAJA | **FIXED** | A config file of exactly 4 MiB was rejected (off-by-one in `yaml_load_file`: it errored when the buffer was full at the limit before checking whether there was more data). It now grows one step past the limit and rejects only when the file really exceeds it. | `--check-config` on 4 MiB-1 / 4 MiB / 4 MiB+1: OK / OK / "config file exceeds 4194304 bytes". |
| SP-26 | BAJA | **FIXED** | `strtoul` accepted a leading sign or whitespace, so `"-1"` wrapped to `ULONG_MAX` (0xffffffff on 32-bit `long`) and passed the range check for GBT numeric strings and for the `version-rolling.mask`. Both now require hex digits (optional `0x`) before converting. | Code review; 64-bit platform, no functional change for valid input. |

## Differential results

After SP-23 the C and Go assemblies are byte-identical for every generated
case: coinbase1/coinbase2, merkle branches, stratum prevhash, base and rolled
version, nbits, ntime, height, legacy coinbase, witness coinbase, merkle root,
80-byte header and the complete block (header + varint tx count + coinbase +
template transactions). That includes multi-byte compact sizes, odd/even merkle
levels up to 40 transactions, XEC mandatory outputs and the DigiDollar oracle
output.

Two differences are documented as non-bugs and normalized in the harness:

- The C pool ends the coinbase scriptSig with an explicit push opcode for the
  extranonces (`0x0c` = 4+8) and pushes the coinbase text as a script element;
  the Go appends both raw. Both are consensus-valid (only the BIP34 height
  prefix and the 2..100 B length are checked). The harness inserts the C push
  byte on the Go side before comparing the downstream pipeline.
- For DGB the Go reference clears the DigiDollar signaling bit `0x00800000`
  from the miner-facing version; the C keeps it and relies on OR-based version
  rolling (SP-11). Both produce valid blocks; the harness compares versions as
  base/rolled instead of assuming the strip.

## Residual risks remaining

Fixed from the previous list: exact-4 MiB config (SP-25) and the 32-bit
`strtoul` sign issues (SP-26). Still open, all declared:

- Unchanged-template refresh does not rebroadcast when only transactions,
  coinbasevalue or ntime change (job history would be needed to do it safely).
- Base58 payout versions are mainnet-only for BTC/DGB; bech32/cashaddr HRPs are
  not matched against the coin.
- The optional Noise act3 probe can wait up to ~3 s per SV2 connection
  (2 s poll + 1 s accumulation).
- `/api` block classification does one `getblockhash` RPC per pending row.
- MHD's single event-loop thread is assumed for the static status buffer.
- SV2 hardcodes the 4+8 extranonce layout (V1 honours `extranonce2_size` 1..32).
- V1 requires `ntime >= job.ntime` and the submitted worker name to match
  (stricter than the Go pool).
- A block whose job is replaced between validation and `submitblock` is dropped
  as stale (the Go keeps a job history and a block WAL).
- The duplicate ring holds 4096 hashes (seconds of replay window at high rate).
- A slow-reading peer can still stall one broadcast for up to 30 s (bounded).
- `sslmode` and the RPC TLS defaults are unchanged.
- A `coinbase_text` longer than ~80 bytes makes `build_gbt_job` fail (the
  config accepts up to 127 B; the Go truncates). Fail-fast is deliberate, but
  the limit is not validated at config load.

## Gates (evidence/final-audit-2026-12-15/)

```bash
make            # exit 0, no warnings
make test       # exit 0
make test-asan  # exit 0, no ASan/UBSan/LSan reports
make tsan       # exit 0, no ThreadSanitizer reports
make fuzz       # exit 0, 100000 iterations, 0 crashes
make bench      # exit 0
make diff       # 5 x 400 cases: mismatching_fields=0
make diff-asan  # 200 cases under ASan/UBSan/LSan: 0 differences, 0 reports
gcc -fanalyzer  # 13 modules (dbq, db, job, share, stratum, sv2_*, api, rpc, config, crypto, vardiff): no warnings
```
