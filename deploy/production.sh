#!/usr/bin/env bash
# One-command production deployment for spiral-pool-c, with full rollback.
#
# Pieces this drives (each helper keeps its own tests and backups):
#   1. install build/spiral-pool to /usr/local/bin/spiral-pool-c (atomic),
#   2. apply deploy/sql/block-forensics.sql once (idempotent, skipped if done),
#   3. deploy/set-pool-fee.sh (fee + coinbase tag, --no-restart),
#   4. deploy/enable-zmq.sh   (node + pool ZMQ config, --no-restart),
#   5. restart the node (only if its config changed) then the pool,
#   6. verify unit state, API, ZMQ subscription and the coinbase tag probe.
#
# Any failure after the backup restores the binary and both configs, restarts
# the previous units and prints exactly what was rolled back.
#
# Usage (as root, from the repository):
#   sudo bash deploy/production.sh apply
#   sudo bash deploy/production.sh rollback              # newest backup
#   sudo bash deploy/production.sh rollback /var/backups/spiral-pool-c-production/20261219-120000
#
# Options:
#   --coin NAME          default dgb
#   --pool-config PATH   default /etc/spiral-pool-c/<coin>.yaml
#   --node-conf PATH     default /mnt/bchn-data/dgb-node/digibyte.conf
#   --pool-service NAME  default spiral-pool-c@<coin>.service
#   --node-service NAME  default digibyted-<coin>.service (dgb: digibyted-dgb)
#   --install-path PATH  default /usr/local/bin/spiral-pool-c
#   --binary PATH        default <repo>/build/spiral-pool
#   --backup-dir PATH    default /var/backups/spiral-pool-c-production
#   --endpoint URL       ZMQ endpoint, default tcp://127.0.0.1:28332
#   --fee-percent N      default 1
#   --fee-address ADDR   default D8L5...HNr for DGB
#   --coinbase-text T    default "0c0d3 pool"
#   --node-id ID         limit the ZMQ edit to one node
#   --api-url URL        override the API check URL
#   --psql PATH          default psql
#   --curl PATH          default curl
#   --node-cli PATH      default digibyte-cli (used to wait for node RPC)
#   --node-datadir PATH  passed to the node CLI when set
#   --node-rpc-timeout S max node warmup wait after a restart, default 900
#   --api-timeout SECS   max /health retry window, default 180
#   --wait SECS          unit/startup wait, default 90
#   --dry-run            print the plan; write and restart nothing
#   --no-restart         install/edit/migrate only (used by tests)
#   --no-probe           skip the stratum coinbase-tag probe
#   --force-restart      restart even when everything is already current
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_DIR=$(cd "$SCRIPT_DIR/.." && pwd)
ACTION=apply
COIN=dgb
POOL_CONFIG=
NODE_CONF=
POOL_SERVICE=
NODE_SERVICE=
INSTALL_PATH=/usr/local/bin/spiral-pool-c
BINARY=$REPO_DIR/build/spiral-pool
BACKUP_ROOT=/var/backups/spiral-pool-c-production
ENDPOINT=tcp://127.0.0.1:28332
FEE_PERCENT=1
FEE_ADDRESS=
COINBASE_TEXT="0c0d3 pool"
NODE_ID=
API_URL=
PSQL=psql
CURL=curl
NODE_CLI=digibyte-cli
NODE_DATADIR=
NODE_RPC_TIMEOUT=900
API_TIMEOUT=180
WAIT=90
DRY_RUN=0
NO_RESTART=0
PROBE=1
FORCE_RESTART=0

log() { printf '%s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

usage() {
    awk 'NR == 1 { next } /^#/ { sub(/^# ?/, ""); print; next } { exit }' "$0"
}

resolve_path() {
    readlink -f "$1" 2>/dev/null || printf '%s' "$1"
}

while [ $# -gt 0 ]; do
    case "$1" in
        apply|rollback) ACTION=$1 ;;
        --coin) COIN=${2:?}; shift ;;
        --pool-config) POOL_CONFIG=${2:?}; shift ;;
        --node-conf) NODE_CONF=${2:?}; shift ;;
        --pool-service) POOL_SERVICE=${2:?}; shift ;;
        --node-service) NODE_SERVICE=${2:?}; shift ;;
        --install-path) INSTALL_PATH=${2:?}; shift ;;
        --binary) BINARY=${2:?}; shift ;;
        --backup-dir) BACKUP_ROOT=${2:?}; shift ;;
        --endpoint) ENDPOINT=${2:?}; shift ;;
        --fee-percent) FEE_PERCENT=${2:?}; shift ;;
        --fee-address) FEE_ADDRESS=${2:?}; shift ;;
        --coinbase-text) COINBASE_TEXT=${2:?}; shift ;;
        --node-id) NODE_ID=${2:?}; shift ;;
        --api-url) API_URL=${2:?}; shift ;;
        --psql) PSQL=${2:?}; shift ;;
        --curl) CURL=${2:?}; shift ;;
        --node-cli) NODE_CLI=${2:?}; shift ;;
        --node-datadir) NODE_DATADIR=${2:?}; shift ;;
        --node-rpc-timeout) NODE_RPC_TIMEOUT=${2:?}; shift ;;
        --api-timeout) API_TIMEOUT=${2:?}; shift ;;
        --wait) WAIT=${2:?}; shift ;;
        --dry-run) DRY_RUN=1 ;;
        --no-restart) NO_RESTART=1 ;;
        --no-probe) PROBE=0 ;;
        --force-restart) FORCE_RESTART=1 ;;
        -h|--help) usage; exit 0 ;;
        /*) ACTION=rollback; ROLLBACK_DIR=$1 ;;
        *)
            # rollback <dir> also accepts a relative existing directory.
            if [ -d "$1" ]; then
                ACTION=rollback
                ROLLBACK_DIR=$(resolve_path "$1")
            else
                die "unknown argument: $1 (see --help)"
            fi
            ;;
    esac
    shift
done

COIN_LC=$(printf '%s' "$COIN" | tr '[:upper:]' '[:lower:]')
COIN_UC=$(printf '%s' "$COIN" | tr '[:lower:]' '[:upper:]')
[ -n "$POOL_CONFIG" ] || POOL_CONFIG=/etc/spiral-pool-c/$COIN_LC.yaml
[ -n "$POOL_SERVICE" ] || POOL_SERVICE=spiral-pool-c@$COIN_LC.service
if [ -z "$NODE_SERVICE" ]; then
    if [ "$COIN_LC" = "dgb" ]; then NODE_SERVICE=digibyted-dgb.service
    else NODE_SERVICE=digibyted-$COIN_LC.service; fi
fi
if [ -z "$NODE_CONF" ]; then
    if [ "$COIN_LC" = "dgb" ]; then NODE_CONF=/mnt/bchn-data/dgb-node/digibyte.conf
    else NODE_CONF=/mnt/bchn-data/$COIN_LC-node/$COIN_LC.conf; fi
fi
if [ -z "$FEE_ADDRESS" ]; then
    if [ "$COIN_LC" = "dgb" ]; then
        FEE_ADDRESS=D8L5M5ig4zq6BEYfMgLJvwZuaBxaCD3HNr
    else
        die "--fee-address is required for coin $COIN_LC"
    fi
fi

HELPER_FEE=$SCRIPT_DIR/set-pool-fee.sh
HELPER_ZMQ=$SCRIPT_DIR/enable-zmq.sh
HELPER_DB=$SCRIPT_DIR/db_config.py
HELPER_PROBE=$SCRIPT_DIR/pool_fee_config.py
HELPER_HEALTH=$SCRIPT_DIR/health_check.py
MIGRATION=$SCRIPT_DIR/sql/block-forensics.sql

# A rollback of a specific backup uses that backup's root for the lock and the
# pending marker, even when --backup-dir was not repeated.
if [ "$ACTION" = rollback ] && [ -n "${ROLLBACK_DIR:-}" ]; then
    ROLLBACK_DIR=$(resolve_path "$ROLLBACK_DIR")
    BACKUP_ROOT=$(dirname "$ROLLBACK_DIR")
fi

if [ "$(id -u)" -ne 0 ] && [ "${SP_PROD_TEST_MODE:-0}" != "1" ]; then
    if [ "$DRY_RUN" -ne 1 ] || [ "$ACTION" = "rollback" ]; then
        die "must run as root (sudo) to install the binary and restart units (rollback dry-run needs root to read the backup metadata)"
    fi
fi

# Serialise concurrent apply/rollback runs. The lock lives in the backup root
# and is released automatically when the process exits (even on SIGKILL).
if [ "$DRY_RUN" -eq 0 ]; then
    command -v flock >/dev/null || die "flock not found (util-linux is required)"
    mkdir -p "$BACKUP_ROOT"
    chmod 700 "$BACKUP_ROOT"
    exec 9>"$BACKUP_ROOT/.lock"
    if ! flock -n 9; then
        die "another deployment is running (lock $BACKUP_ROOT/.lock)"
    fi
fi

# Backup state shared by apply and rollback.
BK=
PENDING=$BACKUP_ROOT/.pending
APPLY_DONE=0
ROLLBACK_IN_PROGRESS=0
BIN_CHANGED=0
NODE_CHANGED=0
POOL_CHANGED=0
DB_MIGRATED=0
DB_ALREADY=0
POOL_RESTARTED=0

journal_since() {
    journalctl -u "$POOL_SERVICE" --since "@$1" --no-pager -o cat 2>/dev/null || true
}

wait_unit_active() {
    local unit=$1 deadline=$(( $(date +%s) + WAIT ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        if systemctl is-active --quiet "$unit"; then
            return 0
        fi
        sleep 1
    done
    return 1
}

wait_log() {
    local since=$1 pattern=$2 deadline=$(( $(date +%s) + WAIT ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        if journal_since "$since" | grep -Fq "$pattern"; then
            return 0
        fi
        sleep 1
    done
    return 1
}

node_rpc_ready() {
    if [ -n "$NODE_DATADIR" ]; then
        "$NODE_CLI" -datadir="$NODE_DATADIR" -conf="$NODE_CONF" getblockchaininfo
    else
        "$NODE_CLI" -conf="$NODE_CONF" getblockchaininfo
    fi
}

# After a node restart the daemon can spend minutes verifying the chain
# (DigiDollar supply check, block index). The pool's /health is rpc_down during
# that window, so waiting is the correct behaviour, not a failure.
wait_node_rpc() {
    local deadline=$(( $(date +%s) + NODE_RPC_TIMEOUT ))
    local last=0 now

    log "apply: waiting up to ${NODE_RPC_TIMEOUT}s for node RPC (chain warmup is normal)"
    while [ "$(date +%s)" -lt "$deadline" ]; do
        if node_rpc_ready >/dev/null 2>&1; then
            log "apply: node RPC is ready"
            return 0
        fi
        now=$(date +%s)
        if [ "$now" -ge $((last + 15)) ]; then
            log "apply: node RPC not ready yet (warming up), still waiting..."
            last=$now
        fi
        sleep 2
    done
    return 1
}

# True when /health is 503 only because of sibling pools (or has no pool
# reason at all). db_down and reasons for our own pool id still fail; an
# unknown/empty pool id fails closed.
health_body_ok() {
    python3 "$HELPER_HEALTH" "$1" "${SP_POOL_ID:-}"
}

# /health returns 503 while the pool cannot reach the node. Retry within a
# bounded window and print progress, so a slow warmup is not mistaken for a
# hung verification. A 503 caused only by a sibling coin does not fail the
# deployment of this one.
wait_api() {
    local deadline=$(( $(date +%s) + API_TIMEOUT ))
    local last=0 now code body

    body=$(mktemp)
    log "verify: waiting up to ${API_TIMEOUT}s for $API_URL"
    while [ "$(date +%s)" -lt "$deadline" ]; do
        code=$("$CURL" -sS -o "$body" -w '%{http_code}' --max-time 5 "$API_URL" 2>/dev/null || true)
        if [ "$code" = "200" ]; then
            rm -f "$body"
            return 0
        fi
        if [ "$code" = "503" ] && [ -s "$body" ] && health_body_ok "$body"; then
            rm -f "$body"
            return 0
        fi
        now=$(date +%s)
        if [ "$now" -ge $((last + 10)) ]; then
            log "verify: $API_URL not ready yet (HTTP ${code:-?}, pool warming up), waiting..."
            last=$now
        fi
        sleep 2
    done
    rm -f "$body"
    return 1
}

# Atomically install src at dst. Returns 0 when dst already has identical
# content, 1 when it was replaced, 2 on a real error (nothing is renamed).
# The explicit checks matter because callers use this in `if` conditions,
# where bash disables set -e inside the function.
install_atomic() {
    local src=$1 dst=$2 tmp
    dst=$(resolve_path "$dst")
    if [ -e "$dst" ] && cmp -s "$src" "$dst"; then
        return 0
    fi
    tmp=$(mktemp "$(dirname "$dst")/.spiral-bin.XXXXXX") || return 2
    if ! cp "$src" "$tmp"; then
        rm -f "$tmp"
        return 2
    fi
    if ! chmod 755 "$tmp"; then
        rm -f "$tmp"
        return 2
    fi
    if [ "$(id -u)" -eq 0 ] && ! chown root:root "$tmp"; then
        rm -f "$tmp"
        return 2
    fi
    if ! mv -f "$tmp" "$dst"; then
        rm -f "$tmp"
        return 2
    fi
    return 1
}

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

# sed quits after the first match (`q`), so pipefail cannot see a SIGPIPE
# from a second matching line and abort the script after the restarts.
log_level() {
    sed -n 's/^[[:space:]]*log_level:[[:space:]]*\([a-zA-Z]*\).*/\1/p;q' \
        "$POOL_CONFIG" 2>/dev/null || true
}

# ---------------------------------------------------------------- rollback --
rollback_restore() {
    local bk=$1 reason=$2

    log "apply: FAILED: $reason"
    log "apply: rolling back to the backup in $bk"
    restore_file "$bk/pool.yaml" "$POOL_CONFIG"
    log "  restored $POOL_CONFIG"
    restore_file "$bk/node.conf" "$NODE_CONF"
    log "  restored $NODE_CONF"
    if [ -f "$bk/binary" ]; then
        local brc=0
        install_atomic "$bk/binary" "$INSTALL_PATH" || brc=$?
        if [ "$brc" -eq 2 ]; then
            log "  WARNING: could not restore binary $INSTALL_PATH"
        else
            log "  restored binary $INSTALL_PATH"
        fi
    elif [ "$BIN_CHANGED" -eq 1 ]; then
        rm -f "$(resolve_path "$INSTALL_PATH")"
        log "  removed newly installed $INSTALL_PATH (none existed before)"
    fi
    if [ "$DB_MIGRATED" -eq 1 ]; then
        log "  kept the additive DB columns (no data was removed; they are harmless)"
    fi
    if [ "$NO_RESTART" -eq 0 ]; then
        if [ "$NODE_CHANGED" -eq 1 ]; then
            if systemctl restart "$NODE_SERVICE"; then
                log "  restarted $NODE_SERVICE with the previous config"
                wait_node_rpc ||
                    log "  WARNING: node RPC not ready after rollback; check: systemctl status $NODE_SERVICE"
            else
                log "  WARNING: could not restart $NODE_SERVICE; check: systemctl status $NODE_SERVICE"
            fi
        fi
        if systemctl restart "$POOL_SERVICE"; then
            sleep 2
            if systemctl is-active --quiet "$POOL_SERVICE"; then
                rm -f "$PENDING"
                log "  restarted $POOL_SERVICE with the previous config"
            else
                log "  WARNING: $POOL_SERVICE is not active after rollback"
            fi
        else
            log "  WARNING: could not restart $POOL_SERVICE; check: systemctl status $POOL_SERVICE"
        fi
    else
        rm -f "$PENDING"
        log "  --no-restart: services untouched"
    fi
    die "apply failed and was rolled back ($reason)"
}

# INT/TERM/HUP after the backup: run the same rollback instead of leaving a
# half-applied deployment. A second signal during the rollback is ignored.
handle_signal() {
    local sig=$1

    if [ "$ROLLBACK_IN_PROGRESS" -eq 1 ]; then
        log "apply: SIG$sig during rollback, letting it finish"
        return 0
    fi
    ROLLBACK_IN_PROGRESS=1
    if [ -n "$BK" ] && [ "$APPLY_DONE" -eq 0 ]; then
        log "apply: interrupted by SIG$sig"
        rollback_restore "$BK" "interrupted by SIG$sig"
    fi
    log "apply: interrupted by SIG$sig"
    exit 130
}

do_rollback() {
    local dir=${ROLLBACK_DIR:-}
    local pool_diff=0 node_diff=0 bin_diff=0 brc=0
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
        log "rollback: dry run, would restore $POOL_CONFIG, $NODE_CONF and $INSTALL_PATH"
        return 0
    fi
    cmp -s "$dir/pool.yaml" "$POOL_CONFIG" || pool_diff=1
    cmp -s "$dir/node.conf" "$NODE_CONF" || node_diff=1
    if [ -f "$dir/binary" ]; then
        if [ ! -e "$INSTALL_PATH" ] || ! cmp -s "$dir/binary" "$INSTALL_PATH"; then
            bin_diff=1
        fi
    fi
    restore_file "$dir/pool.yaml" "$POOL_CONFIG"
    log "  restored $POOL_CONFIG"
    restore_file "$dir/node.conf" "$NODE_CONF"
    log "  restored $NODE_CONF"
    if [ -f "$dir/binary" ]; then
        install_atomic "$dir/binary" "$INSTALL_PATH" || brc=$?
        if [ "$brc" -eq 2 ]; then
            log "  WARNING: could not restore binary $INSTALL_PATH"
        else
            log "  restored binary $INSTALL_PATH"
        fi
    elif [ "${HAD_BINARY:-1}" = "0" ]; then
        rm -f "$(resolve_path "$INSTALL_PATH")"
        log "  removed $INSTALL_PATH (none existed at apply time)"
        bin_diff=1
    fi
    if [ "${DB_MIGRATED:-0}" = "1" ]; then
        log "  note: the additive DB columns stay (no data is removed)"
    fi
    if [ "$NO_RESTART" -eq 0 ]; then
        if [ "$node_diff" -eq 1 ]; then
            systemctl restart "$NODE_SERVICE"
            wait_unit_active "$NODE_SERVICE" || die "$NODE_SERVICE did not come back"
            wait_node_rpc || die "node RPC not ready after rollback"
            log "  restarted $NODE_SERVICE"
        fi
        if [ "$pool_diff" -eq 1 ] || [ "$bin_diff" -eq 1 ] || [ "$node_diff" -eq 1 ]; then
            systemctl restart "$POOL_SERVICE"
            wait_unit_active "$POOL_SERVICE" || die "$POOL_SERVICE did not come back"
            log "  restarted $POOL_SERVICE"
            rm -f "$PENDING"
        elif systemctl is-active --quiet "$POOL_SERVICE"; then
            # Nothing to restore and the pool is running: no restart is owed.
            rm -f "$PENDING"
        else
            log "  WARNING: $POOL_SERVICE is not active and no restart was needed;"
            log "           keeping the pending-restart marker (run apply to restart it)"
        fi
    else
        log "  --no-restart: services untouched (pending restart marker kept)"
    fi
    log "rollback: done"
}

# ------------------------------------------------------------------- apply --
do_apply() {
    local stamp n=1 out fee_changed node_changed pool_changed since
    local log_check=1 level install_rc had_pending=0
    local db_env had_binary=0

    [ -r "$POOL_CONFIG" ] || die "pool config $POOL_CONFIG is not readable"
    [ -r "$NODE_CONF" ] || die "node config $NODE_CONF is not readable"
    [ -x "$BINARY" ] || die "build binary $BINARY missing (run make)"
    [ -r "$HELPER_FEE" ] && [ -r "$HELPER_ZMQ" ] && [ -r "$HELPER_DB" ] &&
        [ -r "$HELPER_HEALTH" ] ||
        die "deploy helpers missing in $SCRIPT_DIR"
    [ -r "$MIGRATION" ] || die "migration $MIGRATION missing"
    POOL_CONFIG=$(resolve_path "$POOL_CONFIG")
    NODE_CONF=$(resolve_path "$NODE_CONF")
    INSTALL_PATH=$(resolve_path "$INSTALL_PATH")
    if [ -e "$PENDING" ]; then
        had_pending=1
        log "apply: a previous run left a pending restart; not taking the up-to-date shortcut"
    fi

    "$BINARY" --check-config "$POOL_CONFIG" >/dev/null ||
        die "current pool config does not parse with $BINARY (nothing changed)"
    command -v python3 >/dev/null || die "python3 is required"
    if [ "$NO_RESTART" -eq 0 ]; then
        if [ "$(systemctl show -p LoadState --value "$POOL_SERVICE" 2>/dev/null || true)" != "loaded" ]; then
            die "unit $POOL_SERVICE is not loaded"
        fi
        if [ "$(systemctl show -p LoadState --value "$NODE_SERVICE" 2>/dev/null || true)" != "loaded" ]; then
            die "unit $NODE_SERVICE is not loaded"
        fi
        command -v "$NODE_CLI" >/dev/null ||
            die "node CLI $NODE_CLI not found (use --node-cli)"
    fi

    if [ "$DRY_RUN" -eq 1 ]; then
        log "apply: dry run (root not required, nothing written)"
        log "  would back up $POOL_CONFIG, $NODE_CONF and $INSTALL_PATH to $BACKUP_ROOT/<stamp>"
        log "  would install $BINARY -> $INSTALL_PATH"
        log "  would apply $MIGRATION if the spc_* columns are missing"
        log "  would set fee ${FEE_PERCENT}% for $COIN_UC and ZMQ endpoint $ENDPOINT"
        log "  would restart $NODE_SERVICE (if changed), wait for node RPC, then $POOL_SERVICE and verify"
        return 0
    fi

    # Root-only backup of everything this deployment can change.
    mkdir -p "$BACKUP_ROOT"
    chmod 700 "$BACKUP_ROOT"
    stamp=$(date +%Y%m%d-%H%M%S)
    BK=$BACKUP_ROOT/$stamp
    while ! mkdir "$BK" 2>/dev/null; do
        BK=$BACKUP_ROOT/$stamp-$n
        n=$((n + 1))
        [ "$n" -le 1000 ] || die "cannot allocate a backup directory"
    done
    chmod 700 "$BK"
    cp -p "$POOL_CONFIG" "$BK/pool.yaml"
    cp -p "$NODE_CONF" "$BK/node.conf"
    chmod 600 "$BK/pool.yaml" "$BK/node.conf"
    if [ -e "$INSTALL_PATH" ]; then
        cp -p "$INSTALL_PATH" "$BK/binary"
        chmod 700 "$BK/binary"
        had_binary=1
    fi
    mkdir -p "$BK/helpers"
    {
        printf 'POOL_CONFIG=%q\n' "$POOL_CONFIG"
        printf 'NODE_CONF=%q\n' "$NODE_CONF"
        printf 'POOL_SERVICE=%q\n' "$POOL_SERVICE"
        printf 'NODE_SERVICE=%q\n' "$NODE_SERVICE"
        printf 'INSTALL_PATH=%q\n' "$INSTALL_PATH"
        printf 'ENDPOINT=%q\n' "$ENDPOINT"
        printf 'COIN=%q\n' "$COIN_UC"
        printf 'STAMP=%q\n' "$stamp"
        printf 'HAD_BINARY=%q\n' "$had_binary"
        printf 'DB_MIGRATED=0\n'
    } > "$BK/meta.env"
    chmod 600 "$BK/meta.env"
    log "apply: backup written to $BK (root-only)"

    # From here on an interrupt must roll back, and a killed run must not be
    # mistaken for "up to date" by the next apply.
    printf '%s\n' "$BK" > "$PENDING"
    chmod 600 "$PENDING"
    trap 'handle_signal TERM' TERM
    trap 'handle_signal INT' INT
    trap 'handle_signal HUP' HUP

    # 1. Binary (atomic; unchanged content is a no-op).
    install_rc=0
    install_atomic "$BINARY" "$INSTALL_PATH" || install_rc=$?
    case "$install_rc" in
        0)
            BIN_CHANGED=0
            log "apply: $INSTALL_PATH already has this binary"
            ;;
        1)
            BIN_CHANGED=1
            log "apply: installed $BINARY -> $INSTALL_PATH"
            ;;
        *)
            rollback_restore "$BK" "binary install failed"
            ;;
    esac

    # 2. Additive DB migration, exactly once.
    db_env=$(mktemp)
    # shellcheck disable=SC2064
    trap "rm -f '$db_env'" EXIT
    if ! python3 "$HELPER_DB" --pool-config "$POOL_CONFIG" --coin "$COIN_UC" \
            --env-out "$db_env" >/dev/null; then
        rollback_restore "$BK" "cannot read database settings from $POOL_CONFIG"
    fi
    set -a
    # shellcheck disable=SC1090
    . "$db_env"
    set +a
    rm -f "$db_env"
    trap - EXIT
    if [ "${SP_DB_ENABLED:-0}" != "1" ]; then
        log "apply: database disabled, migration skipped"
        DB_ALREADY=1
    else
        command -v "$PSQL" >/dev/null || rollback_restore "$BK" "psql not found"
        local count
        # Check every blocks_* table, not just this pool's: the SQL migrates
        # all of them and is idempotent.
        count=$("$PSQL" -X -q -A -t -v ON_ERROR_STOP=1 -c \
            "SELECT count(*) FROM pg_tables t WHERE t.schemaname=current_schema() AND t.tablename ~ '^blocks_' AND NOT EXISTS (SELECT 1 FROM information_schema.columns c WHERE c.table_schema=t.schemaname AND c.table_name=t.tablename AND c.column_name='spc_found_at')") ||
            rollback_restore "$BK" "cannot query the database schema"
        count=$(printf '%s' "$count" | tr -d '[:space:]')
        if [ "${count:-0}" -eq 0 ]; then
            DB_ALREADY=1
            log "apply: DB migration already applied on every blocks_* table"
        else
            "$PSQL" -X -q -v ON_ERROR_STOP=1 -f "$MIGRATION" ||
                rollback_restore "$BK" "DB migration failed"
            DB_MIGRATED=1
            log "apply: DB migration applied (additive spc_* columns)"
        fi
    fi
    unset PGPASSWORD

    # 3. Fee + coinbase tag (helper validates with the installed binary).
    if ! out=$("$HELPER_FEE" apply --coin "$COIN_LC" --pool-config "$POOL_CONFIG" \
            --pool-service "$POOL_SERVICE" --pool-bin "$INSTALL_PATH" \
            --backup-dir "$BK/helpers/fee" --no-restart --no-probe \
            --fee-percent "$FEE_PERCENT" --fee-address "$FEE_ADDRESS" \
            --coinbase-text "$COINBASE_TEXT"); then
        rollback_restore "$BK" "fee/coinbase helper failed"
    fi
    printf '%s\n' "$out"
    fee_changed=$(printf '%s\n' "$out" | sed -n 's/^fee-changed=//p')

    # 4. ZMQ (helper validates the edited pool config).
    if ! out=$("$HELPER_ZMQ" apply --pool-config "$POOL_CONFIG" \
            --node-conf "$NODE_CONF" --pool-service "$POOL_SERVICE" \
            --node-service "$NODE_SERVICE" --pool-bin "$INSTALL_PATH" \
            --backup-dir "$BK/helpers/zmq" --endpoint "$ENDPOINT" --coin "$COIN_UC" \
            ${NODE_ID:+--node-id "$NODE_ID"} --no-restart); then
        rollback_restore "$BK" "ZMQ helper failed"
    fi
    printf '%s\n' "$out"
    node_changed=$(printf '%s\n' "$out" | sed -n 's/^node-changed=//p')
    pool_changed=$(printf '%s\n' "$out" | sed -n 's/^pool-changed=//p')

    if [ "${fee_changed:-0}" != "0" ] || [ "${pool_changed:-0}" != "0" ]; then
        POOL_CHANGED=1
    fi
    if [ "${node_changed:-0}" != "0" ]; then
        NODE_CHANGED=1
    fi

    if [ "$BIN_CHANGED" -eq 0 ] && [ "$POOL_CHANGED" -eq 0 ] &&
       [ "$NODE_CHANGED" -eq 0 ] && [ "$DB_ALREADY" -eq 1 ] &&
       [ "$had_pending" -eq 0 ] && [ "$FORCE_RESTART" -eq 0 ]; then
        rm -f "$PENDING"
        log "apply: already up to date (binary, configs and DB migration); nothing restarted"
        return 0
    fi
    if [ "$NO_RESTART" -eq 1 ]; then
        log "apply: --no-restart, services untouched (rollback: $0 rollback $BK)"
        return 0
    fi

    # 5. Restart node only when its config changed, then the pool.
    since=$(date +%s)
    if [ "$NODE_CHANGED" -eq 1 ]; then
        log "apply: restarting node $NODE_SERVICE"
        systemctl restart "$NODE_SERVICE" ||
            rollback_restore "$BK" "node restart failed"
        wait_unit_active "$NODE_SERVICE" ||
            rollback_restore "$BK" "node unit did not become active"
        wait_node_rpc ||
            rollback_restore "$BK" "node RPC not ready after ${NODE_RPC_TIMEOUT}s"
    else
        log "apply: node config unchanged, node not restarted"
    fi
    log "apply: restarting pool $POOL_SERVICE"
    systemctl restart "$POOL_SERVICE" ||
        rollback_restore "$BK" "pool restart failed"
    POOL_RESTARTED=1
    wait_unit_active "$POOL_SERVICE" ||
        rollback_restore "$BK" "pool unit did not become active"

    # 6. Verify.
    level=$(log_level)
    case "$level" in
        warn|warning|error) log_check=0 ;;
    esac
    if [ "$log_check" -eq 1 ]; then
        wait_log "$since" "running (" ||
            rollback_restore "$BK" "pool did not log a startup"
        wait_log "$since" "zmq: subscribed to hashblock on $ENDPOINT" ||
            rollback_restore "$BK" "pool did not subscribe to ZMQ $ENDPOINT"
        log "verify: pool subscribed to $ENDPOINT"
    else
        log "verify: log_level=$level hides info lines, journal checks skipped"
    fi
    if [ -n "$API_URL" ]; then
        wait_api || rollback_restore "$BK" "API did not respond at $API_URL"
        log "verify: API responded at $API_URL"
    elif [ "${SP_API_ENABLED:-0}" = "1" ] && [ -n "${SP_API_PORT:-}" ]; then
        local bind=${SP_API_BIND:-127.0.0.1}
        case "$bind" in
            0.0.0.0) bind=127.0.0.1 ;;
            \[*\]) : ;; # already bracketed
            ::) bind="[::1]" ;;
            *:*) bind="[$bind]" ;;
        esac
        API_URL=http://$bind:$SP_API_PORT/health
        wait_api || rollback_restore "$BK" "API did not respond at $API_URL"
        log "verify: API responded at $API_URL"
    else
        log "verify: API disabled, HTTP check skipped"
    fi
    if [ "$PROBE" -eq 1 ] && [ -n "${SP_STRATUM_PORT:-}" ] && [ "${SP_STRATUM_PORT:-0}" != "0" ]; then
        if ! python3 "$HELPER_PROBE" stratum-tag --port "$SP_STRATUM_PORT" \
                --expect-tag "$COINBASE_TEXT"; then
            rollback_restore "$BK" "coinbase tag probe failed"
        fi
        log "verify: stratum job carries the new coinbase tag"
    else
        log "verify: coinbase tag probe skipped"
    fi
    rm -f "$PENDING"
    APPLY_DONE=1
    trap - INT TERM HUP
    log "apply: OK"
    log "rollback: sudo bash $0 rollback $BK"
}

case "$ACTION" in
    apply) do_apply ;;
    rollback) do_rollback ;;
    *) die "unknown action $ACTION" ;;
esac
