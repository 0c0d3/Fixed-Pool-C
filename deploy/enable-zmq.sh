#!/usr/bin/env bash
# Enable (or roll back) instant block notifications over ZMQ for a Spiral C pool.
#
# The DGB node publishes hashblock messages on a local endpoint; the pool
# subscribes per node and refreshes the job immediately instead of waiting for
# job_rebroadcast (30 s by default). Without ZMQ a block found on a template
# that is already old can lose the race to a competing block.
#
# Usage (run from the repository, as root in production):
#   sudo bash deploy/enable-zmq.sh apply
#   sudo bash deploy/enable-zmq.sh verify
#   sudo bash deploy/enable-zmq.sh rollback            # newest backup
#   sudo bash deploy/enable-zmq.sh rollback /var/backups/spiral-pool-c-zmq/20260101-120000
#
# The script backs up both configs (0600) before touching them, validates the
# edited pool config with `spiral-pool-c --check-config`, restarts the node and
# then the pool, and verifies the subscription plus a real hashblock refresh.
# It never prints config contents or credentials.
#
# Options:
#   --pool-config PATH   default /etc/spiral-pool-c/dgb.yaml
#   --node-conf PATH     default /mnt/bchn-data/dgb-node/digibyte.conf
#   --coin SYMBOL        default DGB
#   --endpoint URL       default tcp://127.0.0.1:28332
#   --node-id ID         only this node id in the pool config (required when
#                        the coin has nodes on different hosts)
#   --pool-service NAME  default spiral-pool-c@dgb.service
#   --node-service NAME  default digibyted-dgb.service
#   --node-cli PATH      default: digibyte-cli from PATH (else RPC cookie+curl)
#   --node-rpc-port N    default: rpcport from the node conf, else 14022
#   --backup-dir PATH    default /var/backups/spiral-pool-c-zmq
#   --pool-bin PATH      pool binary used for --check-config
#   --wait-block SECS    max wait for a new block during apply (default 300)
#   --dry-run            show the plan; write and restart nothing
#   --no-restart         edit files only (used by tests)
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
HELPER=$SCRIPT_DIR/zmq_config.py
ACTION=apply
POOL_CONFIG=/etc/spiral-pool-c/dgb.yaml
NODE_CONF=/mnt/bchn-data/dgb-node/digibyte.conf
COIN=DGB
ENDPOINT=tcp://127.0.0.1:28332
NODE_ID=
POOL_SERVICE=spiral-pool-c@dgb.service
NODE_SERVICE=digibyted-dgb.service
NODE_CLI=${NODE_CLI:-}
NODE_RPC_PORT=
BACKUP_ROOT=/var/backups/spiral-pool-c-zmq
POOL_BIN=${POOL_BIN:-}
WAIT_BLOCK=300
DRY_RUN=0
NO_RESTART=0

log() { printf '%s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

# Print the leading comment header after the shebang, without code lines.
usage() {
    awk 'NR == 1 { next } /^#/ { sub(/^# ?/, ""); print; next } { exit }' "$0"
}

# Follow symlinks so edits/restores change the config target, not the link.
resolve_path() {
    readlink -f "$1" 2>/dev/null || printf '%s' "$1"
}

while [ $# -gt 0 ]; do
    case "$1" in
        apply|verify|rollback) ACTION=$1 ;;
        --pool-config) POOL_CONFIG=${2:?}; shift ;;
        --node-conf) NODE_CONF=${2:?}; shift ;;
        --coin) COIN=${2:?}; shift ;;
        --endpoint) ENDPOINT=${2:?}; shift ;;
        --node-id) NODE_ID=${2:?}; shift ;;
        --pool-service) POOL_SERVICE=${2:?}; shift ;;
        --node-service) NODE_SERVICE=${2:?}; shift ;;
        --node-cli) NODE_CLI=${2:?}; shift ;;
        --node-rpc-port) NODE_RPC_PORT=${2:?}; shift ;;
        --backup-dir) BACKUP_ROOT=${2:?}; shift ;;
        --pool-bin) POOL_BIN=${2:?}; shift ;;
        --wait-block) WAIT_BLOCK=${2:?}; shift ;;
        --dry-run) DRY_RUN=1 ;;
        --no-restart) NO_RESTART=1 ;;
        -h|--help) usage; exit 0 ;;
        /*) ACTION=rollback; ROLLBACK_DIR=$1 ;;
        *) die "unknown argument: $1 (see --help)" ;;
    esac
    shift
done

[ -r "$HELPER" ] || die "helper $HELPER not found"

if [ "$(id -u)" -ne 0 ] && [ "$DRY_RUN" -ne 1 ] && [ "${SP_ZMQ_TEST_MODE:-0}" != "1" ]; then
    die "must run as root (sudo) to edit configs and restart services"
fi

if [ -z "$NODE_CLI" ] && command -v digibyte-cli >/dev/null 2>&1; then
    NODE_CLI=digibyte-cli
fi
if [ -z "$POOL_BIN" ]; then
    for candidate in "$(command -v spiral-pool-c 2>/dev/null || true)" \
                     /usr/local/bin/spiral-pool-c /usr/bin/spiral-pool-c; do
        if [ -n "$candidate" ] && [ -x "$candidate" ]; then POOL_BIN=$candidate; break; fi
    done
fi

# Node RPC connection details are only needed when talking to the node, never
# for a pure config edit or rollback.
derive_node_rpc() {
    NODE_DATADIR=$(dirname "$NODE_CONF")
    if [ -z "$NODE_RPC_PORT" ]; then
        NODE_RPC_PORT=$(sed -n 's/^[[:space:]]*rpcport[[:space:]]*=[[:space:]]*\([0-9][0-9]*\).*/\1/p' \
            "$NODE_CONF" 2>/dev/null | head -1 || true)
        [ -n "$NODE_RPC_PORT" ] || NODE_RPC_PORT=14022
    fi
}

# --- node RPC (never prints credentials) ---------------------------------
node_rpc() {
    local method=$1
    if [ -n "$NODE_CLI" ] && command -v "$NODE_CLI" >/dev/null 2>&1; then
        "$NODE_CLI" -datadir="$NODE_DATADIR" "$method" 2>/dev/null
        return $?
    fi
    local cookie=$NODE_DATADIR/.cookie
    [ -r "$cookie" ] || return 1
    local payload
    payload=$(printf '{"jsonrpc":"1.0","id":"spiral-zmq","method":"%s","params":[]}' "$method")
    printf 'user = "%s"\n' "$(cat "$cookie")" |
        curl -sS --max-time 10 --config - \
            --data-binary "$payload" "http://127.0.0.1:$NODE_RPC_PORT/" |
        python3 -c 'import json,sys; d=json.load(sys.stdin); print(d["result"])'
}

wait_node() {
    local deadline=$(( $(date +%s) + 120 ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        if node_rpc getblockcount >/dev/null 2>&1; then
            return 0
        fi
        sleep 2
    done
    return 1
}

journal_since() {
    journalctl -u "$POOL_SERVICE" --since "@$1" --no-pager -o cat 2>/dev/null || true
}

# Start of the current pool unit run, so a standalone `verify` still finds a
# subscription logged hours ago (a fixed 10 min window produced false
# failures). Falls back to 10 minutes when systemd cannot tell.
service_start_epoch() {
    local ts
    ts=$(systemctl show -p ActiveEnterTimestamp --value "$POOL_SERVICE" 2>/dev/null || true)
    if [ -n "$ts" ]; then
        date -d "$ts" +%s 2>/dev/null || true
    fi
}

wait_pool_subscribed() {
    local since=$1
    local timeout=${SP_ZMQ_VERIFY_TIMEOUT:-90}
    local deadline=$(( $(date +%s) + timeout ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        if journal_since "$since" | grep -Fq "zmq: subscribed to hashblock on $ENDPOINT"; then
            return 0
        fi
        sleep 2
    done
    return 1
}

verify_new_block() {
    local since=$1
    local poll=${SP_ZMQ_BLOCK_POLL:-5}
    local tip0 tip deadline
    if ! tip0=$(node_rpc getblockcount); then
        log "verify: cannot read node height"
        return 1
    fi
    log "verification: waiting for a new block (tip $tip0, up to ${WAIT_BLOCK}s)"
    deadline=$(( $(date +%s) + WAIT_BLOCK ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        sleep "$poll"
        tip=$(node_rpc getblockcount 2>/dev/null || echo "$tip0")
        if [ "$tip" -gt "$tip0" ]; then
            # The ZMQ callback runs right after the node announces the block.
            local sub_deadline=$(( $(date +%s) + 30 ))
            while [ "$(date +%s)" -lt "$sub_deadline" ]; do
                if journal_since "$since" |
                        grep -Fq "zmq hashblock received coin=$COIN, refreshing job"; then
                    log "verification: new block $tip triggered a job refresh"
                    return 0
                fi
                sleep 1
            done
            log "WARNING: new block $tip seen but no ZMQ job refresh in the pool log"
            return 1
        fi
    done
    log "WARNING: no new block within ${WAIT_BLOCK}s; subscription is up but the"
    log "         hashblock refresh could not be observed yet"
    return 1
}

# Verify the deployment. sub_since bounds the "subscribed" line, event_since
# the "hashblock received" line, and need_sub is 0 when the pool was not
# restarted (the subscription is then proven by the next block instead of a
# fresh log line). Returns 1 instead of exiting so the apply path can roll
# back; the standalone verify action turns that into a fatal error.
do_verify() {
    local sub_since=$1
    local event_since=$2
    local need_sub=$3
    local level log_check=1
    derive_node_rpc
    level=$(sed -n 's/^[[:space:]]*log_level:[[:space:]]*\([a-zA-Z]*\).*/\1/p' \
        "$POOL_CONFIG" 2>/dev/null | head -1)
    case "$level" in
        warn|warning|error)
            log "verify: global.log_level is '$level', which hides the info ZMQ"
            log "        lines; only node RPC and unit state are checked"
            log_check=0
            ;;
    esac
    if ! wait_node; then
        log "verify: node RPC did not come back"
        return 1
    fi
    if [ "$log_check" -eq 0 ]; then
        if ! systemctl is-active --quiet "$POOL_SERVICE"; then
            log "verify: pool unit $POOL_SERVICE is not active"
            return 1
        fi
        log "verification: pool unit active (journal checks skipped)"
        return 0
    fi
    if [ "$need_sub" -eq 1 ]; then
        if ! wait_pool_subscribed "$sub_since"; then
            log "verify: pool log has no ZMQ subscription for $ENDPOINT since @$sub_since"
            return 1
        fi
        log "verification: pool subscribed to hashblock on $ENDPOINT"
    else
        log "verification: pool not restarted; the next block proves the subscription"
    fi
    verify_new_block "$event_since"
}

# --- rollback ------------------------------------------------------------
# Atomically put a backup file back over the live path: same-directory temp
# file + rename, keeping the live file's mode/owner when it exists.
restore_file() {
    local src=$1 dst=$2 tmp
    dst=$(resolve_path "$dst")
    tmp=$(mktemp "$(dirname "$dst")/.restore.XXXXXX")
    cat "$src" > "$tmp"
    if [ -e "$dst" ]; then
        chmod "$(stat -c %a "$dst")" "$tmp" 2>/dev/null || true
        chown "$(stat -c %u:%g "$dst")" "$tmp" 2>/dev/null || true
    fi
    mv -f "$tmp" "$dst"
}

restore_backup() {
    local bk=$1
    restore_file "$bk/pool.yaml" "$POOL_CONFIG"
    restore_file "$bk/node.conf" "$NODE_CONF"
    log "restored $POOL_CONFIG and $NODE_CONF from $bk"
}

do_rollback() {
    local dir=${ROLLBACK_DIR:-}
    local pool_diff=0 node_diff=0
    if [ -z "$dir" ]; then
        dir=$(ls -1d "$BACKUP_ROOT"/*/ 2>/dev/null | sort -V | tail -1 || true)
    fi
    [ -n "$dir" ] && [ -d "$dir" ] || die "no backup found under $BACKUP_ROOT"
    [ -r "$dir/meta.env" ] || die "$dir/meta.env missing"
    # shellcheck disable=SC1090
    . "$dir/meta.env"
    POOL_CONFIG=$(resolve_path "$POOL_CONFIG")
    NODE_CONF=$(resolve_path "$NODE_CONF")
    log "rollback: using backup $dir"
    if [ "$DRY_RUN" -eq 1 ]; then
        log "rollback: dry run, would restore $POOL_CONFIG and $NODE_CONF"
        return 0
    fi
    cmp -s "$dir/pool.yaml" "$POOL_CONFIG" || pool_diff=1
    cmp -s "$dir/node.conf" "$NODE_CONF" || node_diff=1
    restore_backup "$dir"
    if [ "$NO_RESTART" -eq 1 ]; then
        log "rollback: --no-restart, services untouched"
        return 0
    fi
    if [ "$pool_diff" -eq 0 ] && [ "$node_diff" -eq 0 ]; then
        log "rollback: configs already match the backup, services untouched"
        return 0
    fi
    derive_node_rpc
    if [ "$node_diff" -eq 1 ]; then
        systemctl restart "$NODE_SERVICE"
        wait_node || die "node RPC did not come back after rollback"
    else
        log "rollback: node config unchanged, node not restarted"
    fi
    if [ "$pool_diff" -eq 1 ]; then
        systemctl restart "$POOL_SERVICE"
        sleep 3
        systemctl is-active --quiet "$POOL_SERVICE" ||
            die "pool service did not come back after rollback"
    else
        log "rollback: pool config unchanged, pool not restarted"
    fi
    log "rollback: done (node restarted: $node_diff, pool restarted: $pool_diff)"
}

# --- apply ---------------------------------------------------------------
# Any failure after the edits must not leave the node down with the new
# config: restore both files and bring the services back on the old config.
apply_rollback() {
    local bk=$1 node_restarted=$2 reason=$3

    log "apply: FAILED: $reason"
    log "apply: restoring the previous configs from $bk"
    restore_backup "$bk"
    if [ "$NO_RESTART" -eq 1 ]; then
        die "apply failed; configs restored, services untouched"
    fi
    if [ "$node_restarted" -eq 1 ]; then
        log "apply: restarting node with the previous config"
        if systemctl restart "$NODE_SERVICE"; then
            wait_node || log "WARNING: node RPC did not come back after rollback"
        else
            log "WARNING: node restart failed after rollback; check: systemctl status $NODE_SERVICE"
        fi
    fi
    log "apply: restarting pool with the previous config"
    if systemctl restart "$POOL_SERVICE"; then
        sleep 2
        systemctl is-active --quiet "$POOL_SERVICE" ||
            log "WARNING: pool service is not active after rollback"
    else
        log "WARNING: pool restart failed after rollback; check: systemctl status $POOL_SERVICE"
    fi
    die "apply failed and was rolled back ($reason)"
}

do_apply() {
    local stamp bk pool_out node_out pool_changed node_changed since node_restarted
    local n=1
    local need_sub=0

    [ -r "$POOL_CONFIG" ] || die "pool config $POOL_CONFIG is not readable"
    [ -r "$NODE_CONF" ] || die "node config $NODE_CONF is not readable"
    # Edit the symlink target, never replace the link with a regular file.
    POOL_CONFIG=$(resolve_path "$POOL_CONFIG")
    NODE_CONF=$(resolve_path "$NODE_CONF")
    stamp=$(date +%Y%m%d-%H%M%S)
    if [ "$DRY_RUN" -eq 1 ]; then
        log "apply: dry run on $POOL_CONFIG and $NODE_CONF (endpoint $ENDPOINT)"
        python3 "$HELPER" pool-apply --pool-config "$POOL_CONFIG" --coin "$COIN" \
            --endpoint "$ENDPOINT" ${NODE_ID:+--node-id "$NODE_ID"} --dry-run
        python3 "$HELPER" node-apply --node-conf "$NODE_CONF" --endpoint "$ENDPOINT" --dry-run
        log "apply: dry run, nothing written and no service restarted"
        return 0
    fi

    # mkdir (not mkdir -p) makes the timestamp+suffix allocation atomic, so
    # two concurrent runs can never share one backup directory.
    mkdir -p "$BACKUP_ROOT"
    chmod 700 "$BACKUP_ROOT"
    bk=$BACKUP_ROOT/$stamp
    while ! mkdir "$bk" 2>/dev/null; do
        bk=$BACKUP_ROOT/$stamp-$n
        n=$((n + 1))
        if [ "$n" -gt 1000 ]; then
            die "cannot allocate a backup directory under $BACKUP_ROOT"
        fi
    done
    chmod 700 "$bk"
    cp -p "$POOL_CONFIG" "$bk/pool.yaml"
    cp -p "$NODE_CONF" "$bk/node.conf"
    chmod 600 "$bk/pool.yaml" "$bk/node.conf"
    {
        printf 'POOL_CONFIG=%q\n' "$POOL_CONFIG"
        printf 'NODE_CONF=%q\n' "$NODE_CONF"
        printf 'COIN=%q\n' "$COIN"
        printf 'ENDPOINT=%q\n' "$ENDPOINT"
        printf 'POOL_SERVICE=%q\n' "$POOL_SERVICE"
        printf 'NODE_SERVICE=%q\n' "$NODE_SERVICE"
        printf 'STAMP=%q\n' "$stamp"
    } > "$bk/meta.env"
    chmod 600 "$bk/meta.env"
    log "apply: backup written to $bk (root-only)"

    if ! node_out=$(python3 "$HELPER" node-apply --node-conf "$NODE_CONF" \
            --endpoint "$ENDPOINT"); then
        restore_backup "$bk"
        die "could not edit $NODE_CONF"
    fi
    printf '%s\n' "$node_out"
    node_changed=$(printf '%s\n' "$node_out" | sed -n 's/^node-changed=//p')
    if ! pool_out=$(python3 "$HELPER" pool-apply --pool-config "$POOL_CONFIG" \
            --coin "$COIN" --endpoint "$ENDPOINT" ${NODE_ID:+--node-id "$NODE_ID"}); then
        restore_backup "$bk"
        die "could not edit $POOL_CONFIG"
    fi
    printf '%s\n' "$pool_out"
    pool_changed=$(printf '%s\n' "$pool_out" | sed -n 's/^pool-changed=//p')

    if [ -z "$POOL_BIN" ] || [ ! -x "$POOL_BIN" ]; then
        restore_backup "$bk"
        die "pool binary not found (use --pool-bin); edits reverted"
    fi
    if ! "$POOL_BIN" --check-config "$POOL_CONFIG" >/dev/null; then
        restore_backup "$bk"
        die "edited pool config does not parse; edits reverted from $bk"
    fi
    log "apply: edited pool config passes --check-config"

    if [ "${pool_changed:-0}" = "0" ] && [ "${node_changed:-0}" = "0" ]; then
        log "apply: ZMQ was already configured for $ENDPOINT; nothing to change"
        log "       (backup kept at $bk)"
        return 0
    fi
    if [ "$NO_RESTART" -eq 1 ]; then
        log "apply: --no-restart, services untouched (rollback: $0 rollback $bk)"
        return 0
    fi
    derive_node_rpc
    since=$(date +%s)
    node_restarted=0
    if [ "${node_changed:-0}" != "0" ]; then
        log "apply: restarting node $NODE_SERVICE"
        if ! systemctl restart "$NODE_SERVICE"; then
            apply_rollback "$bk" 1 "node restart failed"
        fi
        node_restarted=1
        if ! wait_node; then
            apply_rollback "$bk" 1 "node RPC did not come back"
        fi
        log "apply: node RPC is back"
    else
        log "apply: node config unchanged, node not restarted"
    fi
    if [ "${pool_changed:-0}" != "0" ]; then
        log "apply: restarting pool $POOL_SERVICE"
        if ! systemctl restart "$POOL_SERVICE"; then
            apply_rollback "$bk" "$node_restarted" "pool restart failed"
        fi
    else
        # A node restart alone reconnects the existing ZMQ subscription (the
        # publisher socket is recreated), so the pool keeps running.
        log "apply: pool config unchanged, pool not restarted"
    fi
    if [ "${pool_changed:-0}" != "0" ]; then
        need_sub=1
    fi
    if ! do_verify "$since" "$since" "$need_sub"; then
        apply_rollback "$bk" "$node_restarted" "verification failed"
    fi
    log "apply: OK. Rollback: sudo bash $0 rollback $bk"
}

case "$ACTION" in
    apply) do_apply ;;
    verify)
        since=$(service_start_epoch)
        [ -n "$since" ] || since=$(( $(date +%s) - 600 ))
        do_verify "$since" "$(date +%s)" 1 || die "verification failed"
        ;;
    rollback) do_rollback ;;
    *) die "unknown action $ACTION" ;;
esac
