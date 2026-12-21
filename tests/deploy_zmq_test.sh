#!/bin/sh
# Deployment-script tests that need no root, no systemd and no production
# config: they run deploy/enable-zmq.sh against fixture configs in a temp dir
# with --no-restart. Covers dry-run, apply, idempotency, rollback, invalid
# input, multi-host selection and "never print secrets".
#
#   sh tests/deploy_zmq_test.sh ./build/spiral-pool
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN=${1:-$ROOT/build/spiral-pool}
FIX=$ROOT/tests/deploy_fixtures
[ -x "$BIN" ] || { echo "FAIL deploy test: $BIN not built"; exit 1; }
command -v python3 >/dev/null || { echo "SKIP deploy test: python3 missing"; exit 0; }

TMP=$(mktemp -d /tmp/opencode/sp-deploy-test-XXXXXX)
trap 'rm -rf "$TMP"' EXIT INT TERM
FAILS=0
fail() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }
pass() { echo "PASS $*"; }

# Syntax gates first.
bash -n "$ROOT/deploy/enable-zmq.sh" || { echo "FAIL bash -n"; exit 1; }
python3 -c 'import sys; compile(open(sys.argv[1]).read(), sys.argv[1], "exec")' \
    "$ROOT/deploy/zmq_config.py" || { echo "FAIL python syntax"; exit 1; }
pass "script syntax (bash -n, python compile)"

CASE=
new_case() {
    CASE=$TMP/$1
    mkdir -p "$CASE/backups"
    cp "$FIX/pool.yaml" "$CASE/pool.yaml"
    cp "$FIX/digibyte.conf" "$CASE/digibyte.conf"
    : > "$CASE/out.log"
}

deploy() {
    SP_ZMQ_TEST_MODE=1 bash "$ROOT/deploy/enable-zmq.sh" "$@" >>"$CASE/out.log" 2>&1
}

check_no_secrets() {
    for secret in SUPER_SECRET_POOL_PASSWORD ANOTHER_SECRET XEC_SECRET NODE_SECRET; do
        if grep -q "$secret" "$CASE/out.log"; then
            fail "$1: secret $secret leaked to output"
        fi
    done
}

config_args() {
    printf '%s\n' --pool-config "$CASE/pool.yaml" --node-conf "$CASE/digibyte.conf" \
        --backup-dir "$CASE/backups" --pool-bin "$BIN" --no-restart
}

# --- dry run writes nothing -------------------------------------------------
new_case dryrun
cp "$CASE/pool.yaml" "$CASE/pool.orig"
cp "$CASE/digibyte.conf" "$CASE/node.orig"
# shellcheck disable=SC2046
deploy apply --dry-run $(config_args)
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" && cmp -s "$CASE/digibyte.conf" "$CASE/node.orig" ||
    fail "dry run modified a config"
[ -z "$(ls -A "$CASE/backups")" ] || fail "dry run created a backup"
check_no_secrets dryrun
pass "dry run leaves configs and backups untouched"

# --- apply, idempotency, rollback -------------------------------------------
new_case apply
cp "$CASE/pool.yaml" "$CASE/pool.orig"
cp "$CASE/digibyte.conf" "$CASE/node.orig"
# shellcheck disable=SC2046
deploy apply $(config_args)
"$BIN" --check-config "$CASE/pool.yaml" >/dev/null || fail "edited pool config does not parse"
grep -q 'zmqpubhashblock=tcp://127.0.0.1:28332' "$CASE/digibyte.conf" ||
    fail "node conf was not edited"
[ "$(grep -c 'zmqpubhashblock' "$CASE/digibyte.conf")" -eq 1 ] ||
    fail "node conf has duplicate zmqpubhashblock lines"
[ "$(grep -c 'endpoint: "tcp://127.0.0.1:28332"' "$CASE/pool.yaml")" -eq 2 ] ||
    fail "both DGB nodes were not configured"
if sed -n '/symbol: XEC/,$p' "$CASE/pool.yaml" | grep -q 'zmq:'; then
    fail "XEC (not selected) was modified"
fi
BK=$(ls -1d "$CASE/backups"/*/ | tail -1)
cmp -s "$BK/pool.yaml" "$CASE/pool.orig" || fail "pool backup is not the original"
cmp -s "$BK/node.conf" "$CASE/node.orig" || fail "node backup is not the original"
[ "$(stat -c %a "$BK/pool.yaml")" = "600" ] || fail "backup is not 0600"
check_no_secrets apply
pass "apply edits both nodes, backs up, validates"

sha256sum "$CASE/pool.yaml" "$CASE/digibyte.conf" > "$CASE/after.sha"
# shellcheck disable=SC2046
deploy apply $(config_args)
sha256sum -c "$CASE/after.sha" >/dev/null || fail "second apply was not idempotent"
grep -q 'pool-changed=0' "$CASE/out.log" || fail "second apply reported changes"
pass "second apply is a no-op"

deploy rollback "$BK" --no-restart
ROLLBACK_OK=1
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" || { fail "rollback did not restore the pool config"; ROLLBACK_OK=0; }
cmp -s "$CASE/digibyte.conf" "$CASE/node.orig" || { fail "rollback did not restore the node config"; ROLLBACK_OK=0; }
if [ "$ROLLBACK_OK" -eq 1 ]; then
    pass "rollback restores both configs byte-for-byte"
fi

# --- existing zmq block with enabled:false is updated -----------------------
new_case existing
python3 - "$CASE/pool.yaml" <<'PY'
import sys
path = sys.argv[1]
text = open(path).read()
old = "        weight: 1\n"
new = ("        weight: 1\n"
       "        zmq:\n"
       "          enabled: false\n"
       "          endpoint: \"tcp://old-host:1\"\n")
text = text.replace(old, new, 1)
open(path, "w").write(text)
PY
# shellcheck disable=SC2046
deploy apply $(config_args)
[ "$(grep -c 'enabled: true' "$CASE/pool.yaml")" -eq 3 ] ||
    fail "existing zmq block was not enabled (expected coin + 2 nodes)"
[ "$(grep -c 'tcp://old-host:1' "$CASE/pool.yaml")" -eq 0 ] ||
    fail "old zmq endpoint was not replaced"
pass "existing zmq block is updated in place"

# --- invalid endpoint is rejected before writing ---------------------------
new_case badendpoint
cp "$CASE/pool.yaml" "$CASE/pool.orig"
if deploy apply --endpoint udp://127.0.0.1:28332 $(config_args); then
    fail "invalid endpoint was accepted"
fi
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" || fail "invalid endpoint modified the config"
pass "invalid endpoint rejected without writes"

# --- nodes on different hosts need --node-id ------------------------------
new_case multihost
python3 - "$CASE/pool.yaml" <<'PY'
import sys
path = sys.argv[1]
text = open(path).read()
text = text.replace("host: 127.0.0.1\n        port: 14023",
                    "host: 10.9.9.9\n        port: 14023")
open(path, "w").write(text)
PY
if deploy apply $(config_args); then
    fail "multi-host nodes were accepted without --node-id"
fi
# shellcheck disable=SC2046
deploy apply --node-id primary $(config_args)
[ "$(grep -c 'endpoint: "tcp://127.0.0.1:28332"' "$CASE/pool.yaml")" -eq 1 ] ||
    fail "--node-id primary did not limit the edit to one node"
pass "multi-host config requires and honours --node-id"

# --- same-indent YAML sequence (R5) ----------------------------------------
new_case sameindent
cat > "$CASE/pool.yaml" <<'EOF'
version: 1
global:
  log_level: info
  api_enabled: false
database:
  enabled: false
coins:
  - symbol: DGB
    pool_id: dgb_test
    enabled: true
    address: "DTestWalletAddress"
    stratum:
      port: 13334
    nodes:
    - id: primary
      host: 127.0.0.1
      port: 14022
      user: rpcuser
      password: "SAMEINDENT_SECRET"
EOF
# shellcheck disable=SC2046
deploy apply $(config_args)
"$BIN" --check-config "$CASE/pool.yaml" >/dev/null ||
    fail "same-indent sequence edit does not parse"
grep -q 'endpoint: "tcp://127.0.0.1:28332"' "$CASE/pool.yaml" ||
    fail "same-indent sequence was not edited"
check_no_secrets sameindent
pass "YAML sequence at the same indent as nodes: is handled"

# --- inline zmq mapping is expanded, not duplicated (R6) -------------------
new_case inline
python3 - "$CASE/pool.yaml" <<'PY'
import sys
path = sys.argv[1]
text = open(path).read()
text = text.replace("        weight: 1\n",
                    "        weight: 1\n"
                    "        zmq: {enabled: false, endpoint: \"tcp://old-host:1\"}\n",
                    1)
open(path, "w").write(text)
PY
# shellcheck disable=SC2046
deploy apply $(config_args)
"$BIN" --check-config "$CASE/pool.yaml" >/dev/null ||
    fail "inline zmq expansion does not parse"
[ "$(grep -c 'zmq:' "$CASE/pool.yaml")" -eq 2 ] ||
    fail "inline zmq produced a duplicate key"
grep -q 'tcp://old-host:1' "$CASE/pool.yaml" &&
    fail "old inline endpoint was not replaced"
pass "inline zmq mapping is expanded and updated"

# --- restart policy and rollback-on-failure with fake services ------------
fake_services() { # case
    mkdir -p "$1/bin"
    : > "$1/systemctl.log"
    : > "$1/height"
    # A realistic journal: it starts with an old subscription line and the
    # fake journalctl honours --since, so a check that expects a *new* line
    # cannot be satisfied by the pool's startup from hours ago.
    : > "$1/journal.log"
    echo "1000 zmq: subscribed to hashblock on tcp://127.0.0.1:28332" >> "$1/journal.log"
    cat > "$1/bin/systemctl" <<'EOF'
#!/bin/sh
echo "$*" >> "$SYSTEMCTL_LOG"
case "$1" in
    is-active) exit 0 ;;
    show) exit 0 ;;
esac
if [ "$1" = restart ] && [ "$2" = "$POOL_SERVICE" ]; then
    if [ "${POOL_RESTART_EMITS_SUB:-1}" = 1 ]; then
        echo "$(date +%s) zmq: subscribed to hashblock on $ZMQ_ENDPOINT" >> "$JOURNAL_FILE"
    fi
fi
if [ "$1" = restart ] && [ -n "${FAIL_RESTART_MATCH:-}" ]; then
    case "$2" in *"$FAIL_RESTART_MATCH"*) exit 1 ;; esac
fi
exit 0
EOF
    cat > "$1/bin/journalctl" <<'EOF'
#!/bin/sh
# Emulates `journalctl -u UNIT --since @EPOCH --no-pager -o cat`.
since=0
while [ $# -gt 0 ]; do
    case "$1" in
        --since) since=${2#@}; shift ;;
    esac
    shift
done
while read -r epoch rest; do
    [ -n "$epoch" ] || continue
    if [ "$epoch" -ge "$since" ]; then
        printf '%s\n' "$rest"
    fi
done < "$JOURNAL_FILE"
EOF
    cat > "$1/bin/digibyte-cli" <<'EOF'
#!/bin/sh
echo "$(date +%s) zmq hashblock received coin=DGB, refreshing job" >> "$JOURNAL_FILE"
n=$(cat "$HEIGHT_FILE" 2>/dev/null || echo 100)
n=$((n + 1))
echo "$n" > "$HEIGHT_FILE"
echo "$n"
EOF
    chmod +x "$1/bin/systemctl" "$1/bin/journalctl" "$1/bin/digibyte-cli"
    export SYSTEMCTL_LOG="$1/systemctl.log" HEIGHT_FILE="$1/height"
    export JOURNAL_FILE="$1/journal.log"
    export ZMQ_ENDPOINT=tcp://127.0.0.1:28332
    export POOL_SERVICE=spiral-pool-c@dgb.service
    export SP_ZMQ_VERIFY_TIMEOUT=2 SP_ZMQ_BLOCK_POLL=1
}

new_case restarts
fake_services "$CASE"
# shellcheck disable=SC2046
PATH="$CASE/bin:$PATH" deploy apply --pool-config "$CASE/pool.yaml" \
    --node-conf "$CASE/digibyte.conf" --backup-dir "$CASE/backups" \
    --pool-bin "$BIN" --node-cli "$CASE/bin/digibyte-cli"
grep -q "restart digibyted-dgb.service" "$CASE/systemctl.log" ||
    fail "node was not restarted when its config changed"
grep -q "restart spiral-pool-c@dgb.service" "$CASE/systemctl.log" ||
    fail "pool was not restarted when its config changed"
# Second run: both configs already configured -> no restart at all.
BEFORE=$(wc -l < "$CASE/systemctl.log")
PATH="$CASE/bin:$PATH" deploy apply --pool-config "$CASE/pool.yaml" \
    --node-conf "$CASE/digibyte.conf" --backup-dir "$CASE/backups" \
    --pool-bin "$BIN" --node-cli "$CASE/bin/digibyte-cli"
[ "$(wc -l < "$CASE/systemctl.log")" -eq "$BEFORE" ] ||
    fail "second apply restarted a service although nothing changed"
# Only the pool config changes -> node must not be restarted.
python3 - "$CASE/pool.yaml" <<'PY'
import sys
path = sys.argv[1]
text = open(path).read()
text = text.replace('        zmq:\n          enabled: true\n          endpoint: "tcp://127.0.0.1:28332"\n', "", 1)
open(path, "w").write(text)
PY
NODE_BEFORE=$(grep -c "restart digibyted-dgb.service" "$CASE/systemctl.log" || true)
PATH="$CASE/bin:$PATH" deploy apply --pool-config "$CASE/pool.yaml" \
    --node-conf "$CASE/digibyte.conf" --backup-dir "$CASE/backups" \
    --pool-bin "$BIN" --node-cli "$CASE/bin/digibyte-cli"
NODE_AFTER=$(grep -c "restart digibyted-dgb.service" "$CASE/systemctl.log" || true)
[ "$NODE_BEFORE" -eq "$NODE_AFTER" ] ||
    fail "node was restarted although only the pool config changed"
grep -q "pool config unchanged, pool not restarted" "$CASE/out.log" &&
    fail "pool restart policy message is wrong"
pass "restarts only the service whose config changed (and none when idle)"

# --- node-only change: no pool restart, so no fresh subscription line (F2) -
new_case nodeonly
fake_services "$CASE"
# shellcheck disable=SC2046
PATH="$CASE/bin:$PATH" deploy apply --pool-config "$CASE/pool.yaml" \
    --node-conf "$CASE/digibyte.conf" --backup-dir "$CASE/backups" \
    --pool-bin "$BIN" --node-cli "$CASE/bin/digibyte-cli"
POOL_BEFORE=$(grep -c "restart spiral-pool-c@dgb.service" "$CASE/systemctl.log" || true)
sed -i '/zmqpubhashblock/d' "$CASE/digibyte.conf"
if ! PATH="$CASE/bin:$PATH" deploy apply --pool-config "$CASE/pool.yaml" \
        --node-conf "$CASE/digibyte.conf" --backup-dir "$CASE/backups" \
        --pool-bin "$BIN" --node-cli "$CASE/bin/digibyte-cli"; then
    fail "node-only apply failed verification although the pool was not restarted"
fi
POOL_AFTER=$(grep -c "restart spiral-pool-c@dgb.service" "$CASE/systemctl.log" || true)
[ "$POOL_BEFORE" -eq "$POOL_AFTER" ] ||
    fail "node-only apply restarted the pool"
grep -q "restart digibyted-dgb.service" "$CASE/systemctl.log" ||
    fail "node-only apply did not restart the node"
pass "node-only apply verifies through the next block without restarting the pool"

# --- verification failure rolls back instead of just exiting (F1) ----------
new_case verifyfail
fake_services "$CASE"
cp "$CASE/pool.yaml" "$CASE/pool.orig"
cp "$CASE/digibyte.conf" "$CASE/node.orig"
if POOL_RESTART_EMITS_SUB=0 PATH="$CASE/bin:$PATH" deploy apply \
        --pool-config "$CASE/pool.yaml" --node-conf "$CASE/digibyte.conf" \
        --backup-dir "$CASE/backups" --pool-bin "$BIN" \
        --node-cli "$CASE/bin/digibyte-cli"; then
    fail "apply reported OK although the pool never logged a subscription"
fi
grep -q "rolled back" "$CASE/out.log" ||
    fail "verification failure did not report a rollback"
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" ||
    fail "verification failure did not restore the pool config"
cmp -s "$CASE/digibyte.conf" "$CASE/node.orig" ||
    fail "verification failure did not restore the node config"
pass "verification failure restores configs and services (F1)"

# A failing node restart must restore both configs and bring the pool back.
new_case failrestart
fake_services "$CASE"
cp "$CASE/pool.yaml" "$CASE/pool.orig"
cp "$CASE/digibyte.conf" "$CASE/node.orig"
if FAIL_RESTART_MATCH=digibyted PATH="$CASE/bin:$PATH" deploy apply \
        --pool-config "$CASE/pool.yaml" --node-conf "$CASE/digibyte.conf" \
        --backup-dir "$CASE/backups" --pool-bin "$BIN" \
        --node-cli "$CASE/bin/digibyte-cli"; then
    fail "a failing node restart did not fail the apply"
fi
grep -q "rolled back" "$CASE/out.log" || fail "no rollback message on failure"
cmp -s "$CASE/pool.yaml" "$CASE/pool.orig" ||
    fail "failed apply did not restore the pool config"
cmp -s "$CASE/digibyte.conf" "$CASE/node.orig" ||
    fail "failed apply did not restore the node config"
grep -q "restart spiral-pool-c@dgb.service" "$CASE/systemctl.log" ||
    fail "rollback did not restart the pool"
pass "post-edit failure restores configs and services automatically"

if [ "$FAILS" -ne 0 ]; then
    echo "deploy tests: $FAILS failure(s)"
    exit 1
fi
echo "deploy tests: all passed"
