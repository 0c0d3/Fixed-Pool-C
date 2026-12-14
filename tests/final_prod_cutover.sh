#!/usr/bin/env bash
# FINAL CUTOVER: move ONE coin from the Go pool to the C pool while the other
# coins keep mining on the Go pool.
#
#   sudo bash tests/final_prod_cutover.sh --coin BTC
#
# This script is executed by the USER. It is NOT run by the agent.
#
# Safety:
#  - Backs up the Go config, units, DB-COMPAT state and the C pool state first.
#  - Only the selected coin's `enabled:` flag is changed in the Go config.
#  - Any error triggers an automatic rollback (stop C pool, restore config and
#    panel unit, restart Go pool, wait for health).
#  - At the end it prints the exact manual ROLLBACK block.
#
# One coin at a time is recommended: cut over, verify the miner, then the next.
#
# Dry run (no sudo, no production writes, edits a sandbox copy):
#   SP_CUTOVER_DRY_RUN=1 SP_CUTOVER_BASE_DIR=/tmp/cutover-test \
#       bash tests/final_prod_cutover.sh --coin DGB

set -uo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(cd "$SCRIPT_DIR/.." && pwd)

DRY_RUN=${SP_CUTOVER_DRY_RUN:-0}
HEALTH_ONLY=0
UI_ONLY=0
PORT_CHECK_ONLY=""
COIN=""
while [ $# -gt 0 ]; do
    case "$1" in
        --coin) COIN=${2:-}; shift 2 ;;
        --coin=*) COIN=${1#*=}; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --health-only) HEALTH_ONLY=1; shift ;;
        --ui-only) UI_ONLY=1; shift ;;
        --port-check-only) PORT_CHECK_ONLY=${2:-}; shift 2 ;;
        *) echo "ERROR: unknown argument '$1'" >&2; exit 2 ;;
    esac
done
if [ -z "$COIN" ]; then
    if [ "$HEALTH_ONLY" = "1" ] || [ "$UI_ONLY" = "1" ] || [ -n "$PORT_CHECK_ONLY" ]; then
        COIN=DGB
    else
        echo "ERROR: --coin DGB|BTC|BCH|XEC is required" >&2
        exit 2
    fi
fi
COIN=$(printf '%s' "$COIN" | tr '[:lower:]' '[:upper:]')
LCOIN=$(printf '%s' "$COIN" | tr '[:upper:]' '[:lower:]')
case "$COIN" in
    DGB|BTC|BCH|XEC) ;;
    *) echo "ERROR: invalid --coin '$COIN' (DGB|BTC|BCH|XEC)" >&2; exit 2 ;;
esac

# Per-coin production layout.
case "$COIN" in
    DGB) C_STRATUM_DEF=3335; C_V2_DEF=6335; C_TLS_DEF=3445
         PANEL_DEF=dgbstratum-ui.service
         PUBLIC_DEF="https://dgbsolo.duckdns.org/" ;;
    BTC) C_STRATUM_DEF=3334; C_V2_DEF=6334; C_TLS_DEF=3444
         PANEL_DEF=btcstratum-ui.service
         PUBLIC_DEF="" ;;
    BCH) C_STRATUM_DEF=3333; C_V2_DEF=6333; C_TLS_DEF=3443
         PANEL_DEF=cashstratum-ui.service
         PUBLIC_DEF="" ;;
    XEC) C_STRATUM_DEF=3336; C_V2_DEF=6336; C_TLS_DEF=3446
         PANEL_DEF=xecstratum-ui.service
         PUBLIC_DEF="" ;;
esac

coin_api_port() {
    case "$1" in
        DGB) echo "${SP_DGB_API_PORT:-8092}" ;;
        BTC) echo "${SP_BTC_API_PORT:-8091}" ;;
        BCH) echo "${SP_BCH_API_PORT:-8090}" ;;
        XEC) echo "${SP_XEC_API_PORT:-8096}" ;;
        *) echo 0 ;;
    esac
}

ALL_COINS="DGB BTC BCH XEC"
OTHER_COINS=""
for c in $ALL_COINS; do
    if [ "$c" != "$COIN" ]; then
        OTHER_COINS="$OTHER_COINS $c"
    fi
done
OTHER_COINS=${OTHER_COINS# }

BASE=${SP_CUTOVER_BASE_DIR:-}
if [ "$DRY_RUN" = "1" ] && [ -z "$BASE" ]; then
    echo "ERROR: dry-run requires SP_CUTOVER_BASE_DIR (sandbox directory)" >&2
    exit 2
fi
if [ "$HEALTH_ONLY" != "1" ] && [ "$UI_ONLY" != "1" ] && \
   [ -z "$PORT_CHECK_ONLY" ] && [ "$DRY_RUN" != "1" ] && [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: run with sudo (reads the root-only node config)" >&2
    exit 2
fi

PROD_ROOT=${SP_PROD_ROOT:-${BASE:-/opt/spiralpool-test}}
PROD_CONFIG=${SP_GO_CONFIG:-$PROD_ROOT/config-prod.yaml}
GO_SERVICE=${SP_GO_SERVICE:-spiralpool}
GO_API_PORT=${SP_GO_API_PORT:-}
C_BIN=${SP_C_BIN:-$PROJECT_DIR/build/spiral-pool}
C_CONFIG=${SP_C_CONFIG:-${BASE:+$BASE/c-pool/$LCOIN.yaml}}
C_CONFIG=${C_CONFIG:-/etc/spiral-pool-c/$LCOIN.yaml}
C_STATE=${SP_C_STATE:-${BASE:+$BASE/c-state}}
C_STATE=${C_STATE:-/var/lib/spiral-pool-c}
C_LOG=${SP_C_LOG:-${BASE:+$BASE/c-$LCOIN.log}}
C_LOG=${C_LOG:-/var/log/spiral-c-$LCOIN-prod.log}
C_PIDFILE="$C_STATE/$LCOIN.pid"
PANEL_SERVICE=${SP_PANEL_SERVICE:-$PANEL_DEF}
SYSTEMCTL=${SP_SYSTEMCTL:-systemctl}
UI_WAS_ACTIVE=0
UI_WAS_ENABLED=unknown
C_KEY_DIR=${SP_C_KEY_DIR:-$C_STATE/sv2-keys}
C_API_PORT=$(coin_api_port "$COIN")
C_API_PORT=${SP_C_API_PORT:-$C_API_PORT}
C_STRATUM_PORT=${SP_C_STRATUM_PORT:-$C_STRATUM_DEF}
C_V2_PORT=${SP_C_V2_PORT:-$C_V2_DEF}
C_TLS_PORT=${SP_C_TLS_PORT:-$C_TLS_DEF}
C_TLS_CERT=${SP_C_TLS_CERT:-/etc/ssl/spiral-stratum.crt}
C_TLS_KEY=${SP_C_TLS_KEY:-/etc/ssl/spiral-stratum.key}
C_DB_SSLMODE=${SP_C_DB_SSLMODE:-prefer}
PUBLIC_URL=${SP_PUBLIC_URL:-$PUBLIC_DEF}
DB_COMPAT_PATHS=${SP_DB_COMPAT_PATHS:-$PROD_ROOT/DB-COMPAT}
BACKUP_ROOT=${SP_BACKUP_ROOT:-${BASE:+$BASE/backups}}
BACKUP_ROOT=${BACKUP_ROOT:-/root/spiral-c-cutover-backup}

STAMP=$(date +%Y%m%d-%H%M%S)
BACKUP_DIR="$BACKUP_ROOT/$STAMP-$COIN"

CHANGES=0
ROLLED_BACK=0
C_PID=""

log()  { printf '%s\n' "$*"; }
err()  { printf 'ERROR: %s\n' "$*" >&2; }

# ---- service user/group and file permissions ------------------------------
SERVICE_USER=${SP_SERVICE_USER:-}
SERVICE_GROUP=${SP_SERVICE_GROUP:-}
if [ -z "$SERVICE_USER" ] && [ "$DRY_RUN" != "1" ] && [ "$HEALTH_ONLY" != "1" ] && \
   [ "$UI_ONLY" != "1" ] && [ -z "$PORT_CHECK_ONLY" ]; then
    SERVICE_USER=$("$SYSTEMCTL" show -p User --value "$GO_SERVICE" 2>/dev/null || true)
    SERVICE_GROUP=$("$SYSTEMCTL" show -p Group --value "$GO_SERVICE" 2>/dev/null || true)
fi
[ -n "$SERVICE_USER" ] || SERVICE_USER=root
if [ -z "$SERVICE_GROUP" ]; then
    if [ "$SERVICE_USER" = "root" ]; then
        SERVICE_GROUP=root
    else
        SERVICE_GROUP=$(id -gn "$SERVICE_USER" 2>/dev/null || echo "$SERVICE_USER")
    fi
fi

# Can the service user read this file? As root use runuser; in dry-run (or
# non-root) simulate with the group read bit.
readable_by_service() {
    local path=$1
    if [ "$DRY_RUN" = "1" ] || [ "$(id -u)" -ne 0 ]; then
        local mode grp
        mode=$(stat -c '%a' "$path" 2>/dev/null || echo 0)
        grp=$(stat -c '%G' "$path" 2>/dev/null || echo "?")
        [ "$grp" = "$SERVICE_GROUP" ] && [ $(( 0$mode & 040 )) -ne 0 ]
        return
    fi
    runuser -u "$SERVICE_USER" -g "$SERVICE_GROUP" -- test -r "$path" 2>/dev/null || \
        runuser -u "$SERVICE_USER" -- test -r "$path"
}

require_service_readable() {
    local path=$1 what=$2
    if ! readable_by_service "$path"; then
        err "$what is not readable by the pool user '$SERVICE_USER' (group '$SERVICE_GROUP'): $path"
        err "fix: chown root:$SERVICE_GROUP '$path' && chmod 640 '$path'"
        return 1
    fi
    log "$what readable by '$SERVICE_USER'"
    return 0
}

# Rewriting the YAML atomically (mkstemp + rename) drops the original group;
# restore root:<pool group> 640 before any service restart.
# Is this coin already handled by its own C pool process?
c_pool_serves_coin() {
    local coin=$1
    local lc pidfile pid api_port
    lc=$(printf '%s' "$coin" | tr '[:upper:]' '[:lower:]')
    pidfile="$C_STATE/$lc.pid"
    if [ ! -f "$pidfile" ]; then
        return 1
    fi
    pid=$(cat "$pidfile" 2>/dev/null || true)
    if [ -z "$pid" ] || ! kill -0 "$pid" 2>/dev/null; then
        return 1
    fi
    api_port=$(coin_api_port "$coin")
    if curl -fsS --max-time 2 "http://127.0.0.1:$api_port/api/pools" -o /dev/null \
            2>/dev/null; then
        log "$coin: C pool pid $pid alive, API $api_port responds"
    else
        log "$coin: C pool pid $pid alive (API $api_port did not respond; kill -0 OK)"
    fi
    return 0
}

fix_config_perms() {
    local path=$1
    [ -f "$path" ] || return 0
    if [ "$DRY_RUN" = "1" ]; then
        log "(dry-run) config perms: chown root:$SERVICE_GROUP '$path'; chmod 640 '$path'"
        chmod 640 "$path" 2>/dev/null || true
        return 0
    fi
    if ! chown "root:$SERVICE_GROUP" "$path"; then
        err "cannot chown root:$SERVICE_GROUP '$path'"
        return 1
    fi
    if ! chmod 640 "$path"; then
        err "cannot chmod 640 '$path'"
        return 1
    fi
    log "config perms restored: root:$SERVICE_GROUP 640 ($path)"
    return 0
}

stop_c_pool() {
    if [ -f "$C_PIDFILE" ]; then
        local pid
        pid=$(cat "$C_PIDFILE" 2>/dev/null || true)
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            log "stopping C pool pid $pid"
            kill -TERM "$pid" 2>/dev/null || true
            for _ in $(seq 1 200); do
                kill -0 "$pid" 2>/dev/null || break
                sleep 0.1
            done
            kill -KILL "$pid" 2>/dev/null || true
        fi
        rm -f "$C_PIDFILE"
    fi
    C_PID=""
}

stop_panel() {
    UI_WAS_ACTIVE=0
    UI_WAS_ENABLED=unknown

    if "$SYSTEMCTL" is-active --quiet "$PANEL_SERVICE" 2>/dev/null; then
        UI_WAS_ACTIVE=1
        UI_WAS_ENABLED=$("$SYSTEMCTL" is-enabled "$PANEL_SERVICE" 2>/dev/null || true)
        log "stopping $PANEL_SERVICE (it serves port $C_API_PORT; restored on rollback)"
        if ! "$SYSTEMCTL" stop "$PANEL_SERVICE"; then
            err "cannot stop $PANEL_SERVICE"
            return 1
        fi
    else
        log "$PANEL_SERVICE is not active"
    fi

    return 0
}

restore_panel() {
    if [ "${UI_WAS_ACTIVE:-0}" = "1" ]; then
        log "restoring $PANEL_SERVICE (was active; enabled=$UI_WAS_ENABLED left unchanged)"
        if ! "$SYSTEMCTL" start "$PANEL_SERVICE"; then
            err "cannot start $PANEL_SERVICE"
            return 1
        fi
    fi
    return 0
}

PORT_WAIT_SECONDS=${SP_PORT_WAIT_SECONDS:-20}
PORT_KILL_RETRY=${SP_PORT_KILL_RETRY:-10}

port_holder() {
    ss -tlnp 2>/dev/null | grep -E "[:.]$1([[:space:]]|$)"
}

wait_port_free() {
    local p=$1
    local holder=""
    local holder_is_ui=0

    for _ in $(seq 1 "$PORT_WAIT_SECONDS"); do
        holder=$(port_holder "$p")
        if [ -z "$holder" ]; then
            return 0
        fi
        sleep 1
    done

    holder=$(port_holder "$p")
    log "port $p still busy after ${PORT_WAIT_SECONDS}s:"
    log "${holder:-<no holder visible>}"

    # If dgbstratum-ui (or a child in its cgroup) still owns it, stop/kill and retry.
    if printf '%s' "$holder" | grep -q "dgbstratum-ui"; then
        holder_is_ui=1
    fi
    for pid in $(printf '%s' "$holder" | grep -oE 'pid=[0-9]+' | cut -d= -f2 | sort -u); do
        if grep -q "dgbstratum-ui" "/proc/$pid/cgroup" 2>/dev/null; then
            holder_is_ui=1
        fi
    done
    if [ "$holder_is_ui" -eq 1 ]; then
        log "holder belongs to $PANEL_SERVICE: stopping/killing it again"
        "$SYSTEMCTL" stop "$PANEL_SERVICE" 2>/dev/null || true
        "$SYSTEMCTL" kill --kill-who=all "$PANEL_SERVICE" 2>/dev/null || true
        for _ in $(seq 1 "$PORT_KILL_RETRY"); do
            holder=$(port_holder "$p")
            if [ -z "$holder" ]; then
                log "port $p freed after kill"
                return 0
            fi
            sleep 1
        done
        holder=$(port_holder "$p")
    fi
    err "port $p still busy: ${holder:-<no holder visible>}"
    return 1
}

GO_HEALTH_TIMEOUT=${SP_GO_HEALTH_TIMEOUT:-120}
GO_HEALTH_INTERVAL=${SP_GO_HEALTH_INTERVAL:-2}

discover_go_api_enabled() {
    python3 - "$PROD_CONFIG" <<'PY' 2>/dev/null || echo unknown
import sys
try:
    import yaml
    doc = yaml.safe_load(open(sys.argv[1]))
except Exception:
    print("unknown")
    sys.exit(0)
v = (doc.get("global") or {}).get("api_enabled")
print("true" if v else "false")
PY
}

discover_go_api_port() {
    python3 - "$PROD_CONFIG" <<'PY' 2>/dev/null || echo 4000
import sys
try:
    import yaml
    doc = yaml.safe_load(open(sys.argv[1]))
except Exception:
    print(4000)
    sys.exit(0)
print((doc.get("global") or {}).get("api_port") or 4000)
PY
}

check_coin_api() {
    local coin=$1
    local port=$2
    local json=$3

    if ! curl -fsS --max-time 3 "http://127.0.0.1:$port/api/stats" -o "$json" 2>/dev/null; then
        err "$coin: API on port $port did not respond"
        return 1
    fi
    python3 - "$json" "$coin" <<'PY'
import json, sys
try:
    doc = json.load(open(sys.argv[1]))
except Exception:
    print(f"{sys.argv[2]}: invalid JSON from API")
    sys.exit(1)
if not isinstance(doc, dict):
    print(f"{sys.argv[2]}: unexpected API payload")
    sys.exit(1)
if "pools" in doc:
    pools = doc.get("pools") or []
    first = pools[0] if pools else {}
    height = first.get("blockHeight")
    if height is None:
        height = (first.get("poolStats") or {}).get("blockHeight", 0)
    height = int(height or 0)
    if height > 0:
        print(f"{sys.argv[2]}: C pool blockHeight={height}")
        sys.exit(0)
    print(f"{sys.argv[2]}: C pool unhealthy blockHeight={height}")
    sys.exit(1)
synced = doc.get("synced")
height = doc.get("block_height", doc.get("blockHeight", 0)) or 0
try:
    height = int(height)
except (TypeError, ValueError):
    height = 0
if synced is not True or height <= 0:
    print(f"{sys.argv[2]}: unhealthy synced={synced} block_height={height}")
    sys.exit(1)
print(f"{sys.argv[2]}: synced=true block_height={height}")
sys.exit(0)
PY
}

check_global_api() {
    local tmp=$1
    local url

    if [ "${GO_API_ENABLED:-unknown}" = "false" ]; then
        return 1
    fi
    if [ -z "$GO_API_PORT" ]; then
        GO_API_PORT=$(discover_go_api_port)
    fi
    url="http://127.0.0.1:$GO_API_PORT/api/pools"
    curl -fsS --max-time 3 "$url" -o "$tmp/go-pools.json" 2>/dev/null || return 1
    python3 - "$tmp/go-pools.json" "$COIN" $OTHER_COINS <<'PY'
import json, sys
doc = json.load(open(sys.argv[1]))
pools = doc.get("pools") or []
by_coin = {}
for p in pools:
    coin = ((p.get("coin") or {}).get("type") or "").upper()
    if coin:
        by_coin[coin] = p
ok = True
for want in sys.argv[3:]:
    p = by_coin.get(want)
    height = ((p or {}).get("poolStats") or {}).get("blockHeight") or 0
    print(f"global {want}: {'present' if p else 'MISSING'} height={height}")
    if p is None or height <= 0:
        ok = False
sys.exit(0 if ok else 1)
PY
}

wait_go_health() {
    local tmp
    local deadline
    local ok

    tmp=$(mktemp -d /tmp/sp-cutover-health-XXXXXX) || return 1
    GO_API_ENABLED=${GO_API_ENABLED:-$(discover_go_api_enabled)}
    if [ "$GO_API_ENABLED" = "false" ]; then
        log "global API disabled (api_enabled=false): using per-coin APIs"
    fi
    deadline=$(( $(date +%s) + GO_HEALTH_TIMEOUT ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        ok=1
        for coin in $OTHER_COINS; do
            port=$(coin_api_port "$coin")
            if ! check_coin_api "$coin" "$port" "$tmp/$coin.json"; then
                ok=0
            fi
        done
        if [ "$ok" -eq 1 ]; then
            rm -rf "$tmp"
            return 0
        fi
        if check_global_api "$tmp"; then
            rm -rf "$tmp"
            return 0
        fi
        sleep "$GO_HEALTH_INTERVAL"
    done
    rm -rf "$tmp"
    return 1
}

print_rollback() {
    cat <<EOF

===================== ROLLBACK =====================
# Automático si el script falla. Manual:
sudo kill \$(cat $C_PIDFILE) 2>/dev/null || true
sudo cp -a "$BACKUP_DIR/config-prod.yaml" "$PROD_CONFIG"
sudo systemctl restart $GO_SERVICE
sudo systemctl status $GO_SERVICE --no-pager
# El config/log del pool C quedan en $C_CONFIG / $C_LOG
====================================================
EOF
}

do_rollback() {
    log "ROLLBACK: iniciando..."
    stop_c_pool
    if [ -f "$BACKUP_DIR/config-prod.yaml" ]; then
        cp -a "$BACKUP_DIR/config-prod.yaml" "$PROD_CONFIG"
    fi
    # Even a restored backup must have the service-readable owner/group/mode.
    fix_config_perms "$PROD_CONFIG" 2>/dev/null || true
    require_service_readable "$PROD_CONFIG" "Go config (rollback)" 2>/dev/null || \
        err "after rollback the Go config is not readable by '$SERVICE_USER'; fix before restarting"
    "$SYSTEMCTL" restart "$GO_SERVICE" 2>/dev/null || true
    restore_panel 2>/dev/null || err "could not restore $PANEL_SERVICE"
    if wait_go_health 2>/dev/null; then
        log "ROLLBACK: completado, Go pool sano (BTC/BCH/XEC)"
    else
        log "ROLLBACK: ADVERTENCIA - el Go pool no reportó salud; revisar a mano"
    fi
    print_rollback
}

on_exit() {
    local rc=$?
    if [ "$DRY_RUN" = "1" ]; then
        return
    fi
    if [ "$rc" -ne 0 ] && [ "$CHANGES" -eq 1 ] && [ "$ROLLED_BACK" -eq 0 ]; then
        ROLLED_BACK=1
        do_rollback
    fi
}
trap on_exit EXIT

wait_port() {
    python3 - "$1" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
for _ in range(200):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=0.3)
        s.close()
        sys.exit(0)
    except OSError:
        time.sleep(0.1)
sys.exit(1)
PY
}

port_free() {
    python3 - "$1" <<'PY'
import socket, sys
s = socket.socket()
try:
    s.bind(("0.0.0.0", int(sys.argv[1])))
except OSError:
    sys.exit(1)
finally:
    s.close()
sys.exit(0)
PY
}

if [ "$HEALTH_ONLY" = "1" ]; then
    if wait_go_health; then
        log "health check: OK"
        exit 0
    fi
    err "health check: FAILED ($OTHER_COINS)"
    exit 1
fi

if [ "$UI_ONLY" = "1" ]; then
    stop_panel || exit 1
    restore_panel || exit 1
    log "ui check: state saved and restored (active=$UI_WAS_ACTIVE enabled=$UI_WAS_ENABLED)"
    exit 0
fi

if [ -n "$PORT_CHECK_ONLY" ]; then
    if wait_port_free "$PORT_CHECK_ONLY"; then
        log "port check: $PORT_CHECK_ONLY free"
        exit 0
    fi
    exit 1
fi

log "=== cutover $COIN: Go -> C ($([ "$DRY_RUN" = 1 ] && echo dry-run || echo REAL)) ==="
[ -r "$PROD_CONFIG" ] || { err "cannot read $PROD_CONFIG"; exit 2; }

[ -x "$C_BIN" ] || { err "C binary $C_BIN not found (make first)"; exit 2; }
if [ -f "$C_PIDFILE" ] && kill -0 "$(cat "$C_PIDFILE" 2>/dev/null)" 2>/dev/null; then
    log "$COIN is already cut over: C pool running (pid $(cat "$C_PIDFILE"))"
    log "panel API: http://127.0.0.1:$C_API_PORT/api/pools   nothing to do"
    exit 0
fi
if ! python3 "$SCRIPT_DIR/coin_enable.py" --config "$PROD_CONFIG" --coin "$COIN" \
        --check --expect 1 >/dev/null 2>&1; then
    log "$COIN is already disabled in the Go config ($PROD_CONFIG)"
    if [ "$DRY_RUN" = "1" ]; then
        log "(dry-run) nothing to do"
        exit 0
    fi
    log "but the C pool is NOT running ($C_PIDFILE)."
    log "start it from $C_CONFIG or roll it back to the Go pool."
    exit 1
fi

# ---- 0. preflight permissions --------------------------------------------
require_service_readable "$PROD_CONFIG" "Go config" || exit 1
for f in "$C_TLS_CERT" "$C_TLS_KEY"; do
    if [ ! -r "$f" ]; then
        err "TLS file not readable: $f (needed for the $C_TLS_PORT listener)"
        exit 1
    fi
    require_service_readable "$f" "TLS file" || exit 1
done

# ---- 1. backups -----------------------------------------------------------
mkdir -p "$BACKUP_DIR"
chmod 700 "$BACKUP_ROOT" "$BACKUP_DIR" 2>/dev/null || true
cp -a "$PROD_CONFIG" "$BACKUP_DIR/config-prod.yaml" || { err "backup failed"; exit 1; }
for p in $DB_COMPAT_PATHS; do
    if [ -e "$p" ]; then cp -a "$p" "$BACKUP_DIR/" || { err "backup $p failed"; exit 1; }; fi
done
if [ "$DRY_RUN" != "1" ]; then
    "$SYSTEMCTL" cat "$GO_SERVICE" > "$BACKUP_DIR/${GO_SERVICE}.unit" 2>&1 || true
    "$SYSTEMCTL" status "$GO_SERVICE" --no-pager > "$BACKUP_DIR/${GO_SERVICE}.status" 2>&1 || true
fi
[ -f "$C_CONFIG" ] && cp -a "$C_CONFIG" "$BACKUP_DIR/$LCOIN-c.yaml" 2>/dev/null || true
[ -f "$C_LOG" ] && tail -n 2000 "$C_LOG" > "$BACKUP_DIR/c-pool-tail.log" 2>/dev/null || true
log "backup: $BACKUP_DIR"

# ---- 2. disable ONLY the selected coin in the Go config -------------------
if ! python3 "$SCRIPT_DIR/coin_enable.py" --config "$PROD_CONFIG" --coin "$COIN" --enable 0; then
    err "could not disable $COIN"
    exit 1
fi
if [ "$DRY_RUN" != "1" ]; then
    CHANGES=1
fi
for coin in $OTHER_COINS; do
    if python3 "$SCRIPT_DIR/coin_enable.py" --config "$PROD_CONFIG" --coin "$coin" \
            --check --expect 1 >/dev/null 2>&1; then
        continue
    fi
    # Already cut over to the C pool? Then the Go config is disabled on purpose.
    if c_pool_serves_coin "$coin"; then
        log "$coin already served by pool C (Go config disabled)"
        continue
    fi
    err "$coin is disabled in the Go config and no C pool is serving it; aborting before restart"
    exit 1
done
# The atomic YAML edit may have changed owner/group: restore before restart.
fix_config_perms "$PROD_CONFIG" || exit 1
require_service_readable "$PROD_CONFIG" "Go config (after edit)" || exit 1

if [ "$DRY_RUN" = "1" ]; then
    log "(dry-run) no se reinicia el Go pool ni se arranca el pool C"
    log "(dry-run) config editada: $PROD_CONFIG"
    print_rollback
    CHANGES=0
    exit 0
fi

# ---- 3. restart Go and wait for the other coins ----------------------------
log "restarting $GO_SERVICE ..."
"$SYSTEMCTL" restart "$GO_SERVICE" || { err "systemctl restart failed"; exit 1; }
wait_go_health || { err "Go pool did not report healthy: $OTHER_COINS"; exit 1; }
log "Go pool healthy"

# The selected coin panel unit owns the API port the C pool is going to serve.
stop_panel || exit 1
{
    printf 'UI_SERVICE=%s\n' "$PANEL_SERVICE"
    printf 'UI_WAS_ACTIVE=%s\n' "$UI_WAS_ACTIVE"
    printf 'UI_WAS_ENABLED=%s\n' "$UI_WAS_ENABLED"
} > "$BACKUP_DIR/$LCOIN-ui.state"

# ---- 4. ports must be free now (coin disabled) ----------------------------
for p in "$C_STRATUM_PORT" "$C_V2_PORT" "$C_TLS_PORT" "$C_API_PORT"; do
    wait_port_free "$p" || exit 1
done
mkdir -p "$C_STATE"
chmod 700 "$C_STATE"
mkdir -p "$(dirname "$C_CONFIG")"
chmod 700 "$(dirname "$C_CONFIG")" 2>/dev/null || true
rm -f "$C_CONFIG"   # regenerated with O_EXCL, 0600

# ---- 5. generate the production C config and start the C pool --------------
log "generating C config (DB enabled, real node, TLS/V1/V2 ports) ..."
if ! python3 "$SCRIPT_DIR/real_node_config.py" \
        --config "$PROD_CONFIG" --coin "$COIN" \
        --stratum-port "$C_STRATUM_PORT" --v2-port "$C_V2_PORT" \
        --tls-port "$C_TLS_PORT" --tls-cert "$C_TLS_CERT" --tls-key "$C_TLS_KEY" \
        --api-port "$C_API_PORT" --api-bind 127.0.0.1 \
        --dashboard-dir "$PROJECT_DIR/dashboard" --log-level info \
        --db-enabled --db-sslmode "$C_DB_SSLMODE" --zmq \
        --v2-key-dir "$C_KEY_DIR" \
        --out "$C_CONFIG" --env-out "$C_STATE/prepare.env"; then
    err "could not generate the C config"
    exit 1
fi
# shellcheck disable=SC1091
. "$C_STATE/prepare.env"   # POOL_ID/HEIGHT (non-secret)
touch "$C_LOG"
chmod 600 "$C_LOG" 2>/dev/null || true
LOG_OFFSET=$(wc -c < "$C_LOG")
nohup "$C_BIN" -config "$C_CONFIG" >> "$C_LOG" 2>&1 &
C_PID=$!
echo "$C_PID" > "$C_PIDFILE"
log "C pool started pid=$C_PID pool_id=$POOL_ID"

for p in "$C_STRATUM_PORT" "$C_V2_PORT" "$C_TLS_PORT" "$C_API_PORT"; do
    wait_port "$p" || { err "C pool port $p did not listen"; exit 1; }
done
wait_port "$C_API_PORT" >/dev/null 2>&1
if ! tail -c +$((LOG_OFFSET + 1)) "$C_LOG" | grep -q "database: .* connection(s) ready"; then
    err "C pool did not connect to the production database (see $C_LOG)"
    exit 1
fi

# ---- 6. verify panel height and public site --------------------------------
node_height=$(python3 "$SCRIPT_DIR/prod_node_height.py" --config "$PROD_CONFIG" --coin "$COIN") || {
    err "could not query the $COIN node height"; exit 1; }
api_json=$(curl -fsS --max-time 5 "http://127.0.0.1:$C_API_PORT/api/pools/$POOL_ID/stats") || {
    err "C API did not respond on $C_API_PORT"; exit 1; }
api_height=$(printf '%s' "$api_json" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("blockHeight", 0))')
if ! python3 - "$node_height" "$api_height" <<'PY'
import sys
n, a = int(sys.argv[1]), int(sys.argv[2])
print(f"node_height={n} c_api_height={a}")
sys.exit(0 if abs(n - a) <= 1 else 1)
PY
then
    err "C API height does not match the $COIN node"
    exit 1
fi

if [ -n "$PUBLIC_URL" ]; then
    code=$(curl -sS -o /dev/null -w '%{http_code}' --max-time 10 "$PUBLIC_URL" || true)
    if [ "$code" != "200" ]; then
        err "$COIN public site $PUBLIC_URL returned $code (expected 200)"
        exit 1
    fi
    log "$COIN public site: HTTP 200"
else
    log "no public URL configured for $COIN (set SP_PUBLIC_URL to verify it)"
fi

CHANGES=0
log ""
log "=== CUTOVER OK ==="
log "$COIN: Go deshabilitado; pool C en V1 $C_STRATUM_PORT, V2 $C_V2_PORT, TLS $C_TLS_PORT, API $C_API_PORT"
log "$OTHER_COINS siguen en el pool Go (o en C si ya fueron cortadas)"
log "panel $COIN: $PANEL_SERVICE QUEDÓ DETENIDO; la API en $C_API_PORT la sirve el pool C"
log "para volver al panel Python: sudo $SYSTEMCTL start $PANEL_SERVICE (tras detener el C)"
log "config C: $C_CONFIG (0600)   log C: $C_LOG"
log "panel: apuntá POOL_API_URL de $COIN a http://127.0.0.1:$C_API_PORT si aún no lo hace"
print_rollback
exit 0
