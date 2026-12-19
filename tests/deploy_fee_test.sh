#!/bin/sh
# Functional tests for deploy/set-pool-fee.sh without root, systemd or a
# production config: temp-dir apply, dry run, idempotency, rollback, invalid
# input, failure rollback and "never print secrets".
#
#   sh tests/deploy_fee_test.sh ./build/spiral-pool
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN=${1:-$ROOT/build/spiral-pool}
FIX=$ROOT/tests/deploy_fixtures
[ -x "$BIN" ] || { echo "FAIL fee test: $BIN not built"; exit 1; }
command -v python3 >/dev/null || { echo "SKIP fee test: python3 missing"; exit 0; }

TMP=$(mktemp -d /tmp/opencode/sp-fee-test-XXXXXX)
trap 'rm -rf "$TMP"' EXIT INT TERM
FAILS=0
fail() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }
pass() { echo "PASS $*"; }

bash -n "$ROOT/deploy/set-pool-fee.sh" || { echo "FAIL bash -n"; exit 1; }
python3 -c 'import sys; compile(open(sys.argv[1]).read(), sys.argv[1], "exec")' \
    "$ROOT/deploy/pool_fee_config.py" || { echo "FAIL python syntax"; exit 1; }
pass "script syntax (bash -n, python compile)"

[ "$(python3 "$ROOT/deploy/pool_fee_config.py" probe-port \
        --pool-config "$FIX/pool.yaml" --coin DGB)" = "13334" ] ||
    fail "probe-port did not read the stratum port"
pass "probe-port reads the plain stratum port"

CASE=
new_case() {
    CASE=$TMP/$1
    mkdir -p "$CASE/backups"
    cp "$FIX/pool.yaml" "$CASE/pool.yaml"
    : > "$CASE/out.log"
}

fee() {
    SP_FEE_TEST_MODE=1 bash "$ROOT/deploy/set-pool-fee.sh" "$@" >>"$CASE/out.log" 2>&1
}

check_no_secrets() {
    for secret in SUPER_SECRET_POOL_PASSWORD ANOTHER_SECRET XEC_SECRET; do
        if grep -q "$secret" "$CASE/out.log"; then
            fail "$1: secret $secret leaked to output"
        fi
    done
}

fee_args() {
    printf '%s\n' --pool-config "$CASE/pool.yaml" \
        --backup-dir "$CASE/backups" --pool-bin "$BIN" --no-restart
}

# --- dry run writes nothing -------------------------------------------------
new_case dryrun
cp "$CASE/pool.yaml" "$CASE/pool.orig"
# shellcheck disable=SC2046
fee apply --dry-run $(fee_args)
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" || fail "dry run modified the config"
[ -z "$(ls -A "$CASE/backups")" ] || fail "dry run created a backup"
check_no_secrets dryrun
pass "dry run leaves the config and backups untouched"

# --- apply, idempotency, rollback -------------------------------------------
new_case apply
cp "$CASE/pool.yaml" "$CASE/pool.orig"
# shellcheck disable=SC2046
fee apply $(fee_args)
"$BIN" --check-config "$CASE/pool.yaml" >/dev/null || fail "edited config does not parse"
[ "$(grep -c 'fee_percent: 1$' "$CASE/pool.yaml")" -eq 1 ] ||
    fail "fee_percent not set exactly once"
[ "$(grep -c 'fee_address: "D8L5M5ig4zq6BEYfMgLJvwZuaBxaCD3HNr"' "$CASE/pool.yaml")" -eq 1 ] ||
    fail "fee_address not set exactly once"
[ "$(grep -c 'coinbase_text: "0c0d3 pool"' "$CASE/pool.yaml")" -eq 1 ] ||
    fail "coinbase_text not set exactly once"
if sed -n '/symbol: XEC/,$p' "$CASE/pool.yaml" | grep -q 'fee_'; then
    fail "XEC (not selected) was modified"
fi
[ -z "$(find "$CASE" -maxdepth 1 -name '.pool-fee.*' -print)" ] ||
    fail "temp file left behind"
BK=$(ls -1d "$CASE/backups"/*/ | tail -1)
cmp -s "$BK/pool.yaml" "$CASE/pool.orig" || fail "backup is not the original"
[ "$(stat -c %a "$BK/pool.yaml")" = "600" ] || fail "backup is not 0600"
check_no_secrets apply
pass "apply sets the three keys, backs up and validates"

sha256sum "$CASE/pool.yaml" > "$CASE/after.sha"
# shellcheck disable=SC2046
fee apply $(fee_args)
sha256sum -c "$CASE/after.sha" >/dev/null || fail "second apply was not idempotent"
grep -q 'fee-changed=0' "$CASE/out.log" || fail "second apply did not report no change"
pass "second apply is a no-op"

fee rollback "$BK" --no-restart
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" || fail "rollback did not restore the config"
pass "rollback restores the config byte-for-byte"

# --- existing fee values with a comment are updated in place ---------------
new_case existing
python3 - "$CASE/pool.yaml" <<'PY'
import sys
path = sys.argv[1]
text = open(path).read()
text = text.replace('    coinbase_text: "Test Pool"\n',
                    '    coinbase_text: "Test Pool"\n'
                    '    fee_percent: 0.5  # old fee\n', 1)
open(path, "w").write(text)
PY
# shellcheck disable=SC2046
fee apply $(fee_args)
[ "$(grep -c 'fee_percent:' "$CASE/pool.yaml")" -eq 1 ] ||
    fail "existing fee_percent was duplicated"
grep -q 'fee_percent: 1 # old fee' "$CASE/pool.yaml" ||
    fail "comment on the fee line was not preserved"
pass "existing keys are updated in place (no duplicate, comment kept)"

# --- invalid input is rejected before the live file changes ----------------
new_case invalid
cp "$CASE/pool.yaml" "$CASE/pool.orig"
if fee apply --fee-percent 150 $(fee_args); then
    fail "fee_percent 150 was accepted"
fi
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" || fail "invalid input modified the config"
pass "invalid fee_percent rejected without touching the config"

# --- invalid fee address is rejected by --check-config (F3) --------------
new_case badaddr
cp "$CASE/pool.yaml" "$CASE/pool.orig"
if fee apply --fee-address "NotAValidAddress123" $(fee_args); then
    fail "an invalid fee address was accepted"
fi
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" ||
    fail "invalid fee address modified the config"
pass "invalid fee address rejected before the live config changes"

# --- symlinked config keeps the link and mode (F4) -------------------------
new_case symlink
mv "$CASE/pool.yaml" "$CASE/real.yaml"
ln -s real.yaml "$CASE/pool.yaml"
chmod 640 "$CASE/real.yaml"
# shellcheck disable=SC2046
fee apply $(fee_args)
[ -L "$CASE/pool.yaml" ] || fail "apply replaced the config symlink"
grep -q 'fee_percent: 1$' "$CASE/real.yaml" ||
    fail "apply did not update the symlink target"
[ "$(stat -c %a "$CASE/real.yaml")" = "640" ] ||
    fail "apply did not preserve the config mode"
pass "symlinked config is edited through the link (mode preserved)"

# --- non-root dry run in a non-writable config directory (F7) -------------
new_case dryrun_ro
chmod 500 "$CASE"
if ! fee apply --dry-run $(fee_args); then
    fail "dry run failed in a read-only config directory"
fi
chmod 700 "$CASE"
pass "dry run needs no write access to the config directory"

# --- missing final newline does not concatenate the inserted key (F6) -----
new_case noeol
printf 'coins:\n  - symbol: DGB\n    pool_id: dgb_test\n    address: "DTestWalletAddress"' \
    > "$CASE/pool.yaml"
python3 "$ROOT/deploy/pool_fee_config.py" render --pool-config "$CASE/pool.yaml" \
    --out "$CASE/out.yaml" --coin DGB --fee-percent 1 \
    --fee-address D8L5M5ig4zq6BEYfMgLJvwZuaBxaCD3HNr \
    --coinbase-text "0c0d3 pool" >/dev/null
grep -q 'address: "DTestWalletAddress"$' "$CASE/out.yaml" ||
    fail "inserted key was concatenated onto the last line"
grep -q '^    fee_percent: 1$' "$CASE/out.yaml" ||
    fail "fee_percent was not inserted as its own line"
pass "missing final newline is handled before insertion"

# --- a failing restart rolls back automatically ---------------------------
new_case failrestart
mkdir -p "$CASE/bin"
cat > "$CASE/bin/systemctl" <<'EOF'
#!/bin/sh
echo "$*" >> "$SYSTEMCTL_LOG"
if [ "$1" = restart ] && [ "$2" = "spiral-pool-c@dgb.service" ]; then
    exit 1
fi
exit 0
EOF
chmod +x "$CASE/bin/systemctl"
cp "$CASE/pool.yaml" "$CASE/pool.orig"
if PATH="$CASE/bin:$PATH" SYSTEMCTL_LOG="$CASE/systemctl.log" fee apply $(fee_args | sed 's/--no-restart//'); then
    fail "a failing pool restart did not fail the apply"
fi
grep -q "rolled back" "$CASE/out.log" || fail "no rollback message on failure"
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" || fail "failed apply did not restore the config"
pass "post-edit failure restores the config automatically"

# --- the stratum tag probe reads the live coinbase (F3) -------------------
new_case probe
PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')
APIPORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')
python3 - "$ROOT/config/test-static.yaml" "$CASE/pool.yaml" "$PORT" "$APIPORT" <<'PY'
import sys
src, dst, port, api = sys.argv[1:5]
text = open(src).read().replace("port: 3333", "port: " + port, 1)
text = text.replace("api_port: 8090", "api_port: " + api, 1)
open(dst, "w").write(text)
PY
"$BIN" -config "$CASE/pool.yaml" > "$CASE/pool.log" 2>&1 &
POOLPID=$!
if python3 - "$PORT" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
for _ in range(100):
    try:
        socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
        sys.exit(0)
    except OSError:
        time.sleep(0.1)
sys.exit(1)
PY
then
    if python3 "$ROOT/deploy/pool_fee_config.py" stratum-tag --port "$PORT" \
            --expect-tag "SpiralPool"; then
        pass "stratum tag probe finds the live coinbase tag"
    else
        fail "stratum tag probe did not find the live coinbase tag"
    fi
    if python3 "$ROOT/deploy/pool_fee_config.py" stratum-tag --port "$PORT" \
            --expect-tag "wrong tag"; then
        fail "stratum tag probe accepted a wrong tag"
    fi
else
    fail "the test pool did not listen for the tag probe"
fi
kill "$POOLPID" 2>/dev/null || true
wait "$POOLPID" 2>/dev/null || true

if [ "$FAILS" -ne 0 ]; then
    echo "fee tests: $FAILS failure(s)"
    exit 1
fi
echo "fee tests: all passed"
