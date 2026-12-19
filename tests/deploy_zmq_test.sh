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

if [ "$FAILS" -ne 0 ]; then
    echo "deploy tests: $FAILS failure(s)"
    exit 1
fi
echo "deploy tests: all passed"
