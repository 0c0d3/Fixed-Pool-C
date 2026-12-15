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
