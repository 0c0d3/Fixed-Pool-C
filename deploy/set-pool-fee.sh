#!/usr/bin/env bash
# Set a pool fee and coinbase tag for one coin, safely, and roll back.
#
# Evidence: block 24761915 (mined by the C pool, tag "Spiral Pool C") paid the
# whole 242.42734113 DGB reward to the miner with no fee output, i.e. the
# running config had no fee even though the binary supports it.
#
# Usage (from the repository, as root):
#   sudo bash deploy/set-pool-fee.sh apply
#   sudo bash deploy/set-pool-fee.sh rollback            # newest backup
#   sudo bash deploy/set-pool-fee.sh rollback /var/backups/spiral-pool-c-fee/20261219-120000
#
# For DGB the defaults are fee_percent=1, fee_address=D8L5...HNr and
# coinbase_text="0c0d3 pool". Other coins: --coin xec --pool-config ... \
#   --fee-address <address> --coinbase-text <tag>.
#
# The script backs the config up (0700 dir / 0600 file), renders the edit to a
# temp file in the same directory, validates it with the pool binary BEFORE
# replacing the live file, renames it atomically, restarts only the pool unit,
# verifies it, and restores+restarts automatically on any failure. It never
# prints config contents or secrets.
#
# Options:
#   --coin NAME          default dgb (selects /etc/spiral-pool-c/<coin>.yaml
#                        and spiral-pool-c@<coin>.service)
#   --pool-config PATH   override the config path
#   --pool-service NAME  override the systemd unit
#   --pool-bin PATH      pool binary for --check-config
#   --backup-dir PATH    default /var/backups/spiral-pool-c-fee
#   --fee-percent N      default 1
#   --fee-address ADDR   default D8L5M5ig4zq6BEYfMgLJvwZuaBxaCD3HNr (DGB only)
#   --coinbase-text T    default "0c0d3 pool"
#   --dry-run            plan only; no writes, backups or restarts
#   --no-restart         edit only (used by tests)
#   --no-probe           skip the stratum coinbase-tag probe
#   --strict-probe       probe failure fails the apply (default)
#   --lenient-probe      only warn when the probe fails
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
HELPER=$SCRIPT_DIR/pool_fee_config.py
ACTION=apply
COIN=dgb
POOL_CONFIG=
POOL_SERVICE=
POOL_BIN=${POOL_BIN:-}
BACKUP_ROOT=/var/backups/spiral-pool-c-fee
FEE_PERCENT=1
FEE_ADDRESS=
COINBASE_TEXT="0c0d3 pool"
DRY_RUN=0
NO_RESTART=0
PROBE=1
# Strict by default: a probe that cannot see the new tag means the running
# pool did not pick up the config, which must fail (and roll back) the apply.
STRICT_PROBE=1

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
        apply|rollback) ACTION=$1 ;;
        --coin) COIN=${2:?}; shift ;;
        --pool-config) POOL_CONFIG=${2:?}; shift ;;
        --pool-service) POOL_SERVICE=${2:?}; shift ;;
        --pool-bin) POOL_BIN=${2:?}; shift ;;
        --backup-dir) BACKUP_ROOT=${2:?}; shift ;;
        --fee-percent) FEE_PERCENT=${2:?}; shift ;;
        --fee-address) FEE_ADDRESS=${2:?}; shift ;;
        --coinbase-text) COINBASE_TEXT=${2:?}; shift ;;
        --dry-run) DRY_RUN=1 ;;
        --no-restart) NO_RESTART=1 ;;
        --no-probe) PROBE=0 ;;
        --strict-probe) STRICT_PROBE=1 ;;
        --lenient-probe) STRICT_PROBE=0 ;;
        -h|--help) usage; exit 0 ;;
        /*) ACTION=rollback; ROLLBACK_DIR=$1 ;;
        *) die "unknown argument: $1 (see --help)" ;;
    esac
    shift
done

COIN_LC=$(printf '%s' "$COIN" | tr '[:upper:]' '[:lower:]')
COIN_UC=$(printf '%s' "$COIN" | tr '[:lower:]' '[:upper:]')
[ -n "$POOL_CONFIG" ] || POOL_CONFIG=/etc/spiral-pool-c/$COIN_LC.yaml
[ -n "$POOL_SERVICE" ] || POOL_SERVICE=spiral-pool-c@$COIN_LC.service
if [ -z "$FEE_ADDRESS" ]; then
    if [ "$COIN_LC" = "dgb" ]; then
        FEE_ADDRESS=D8L5M5ig4zq6BEYfMgLJvwZuaBxaCD3HNr
    else
        die "--fee-address is required for coin $COIN_LC"
    fi
fi

[ -r "$HELPER" ] || die "helper $HELPER not found"
if [ "$(id -u)" -ne 0 ] && [ "$DRY_RUN" -ne 1 ] && [ "${SP_FEE_TEST_MODE:-0}" != "1" ]; then
    die "must run as root (sudo) to edit the config and restart $POOL_SERVICE"
fi
if [ -z "$POOL_BIN" ]; then
    for candidate in "$(command -v spiral-pool-c 2>/dev/null || true)" \
                     /usr/local/bin/spiral-pool-c /usr/bin/spiral-pool-c; do
        if [ -n "$candidate" ] && [ -x "$candidate" ]; then POOL_BIN=$candidate; break; fi
    done
fi

journal_since() {
    journalctl -u "$POOL_SERVICE" --since "@$1" --no-pager -o cat 2>/dev/null || true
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

wait_active() {
    local deadline=$(( $(date +%s) + 30 ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        if systemctl is-active --quiet "$POOL_SERVICE"; then
            return 0
        fi
        sleep 1
    done
    return 1
}

wait_running_log() {
    local since=$1 deadline=$(( $(date +%s) + 90 ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        if journal_since "$since" | grep -Fq "running ("; then
            return 0
        fi
        sleep 2
    done
    return 1
}

probe_tag() {
    local port
    port=$(python3 "$HELPER" probe-port --pool-config "$POOL_CONFIG" --coin "$COIN_UC" || true)
    if [ -z "$port" ]; then
        log "verify: no plain stratum port in the config, tag probe skipped"
        return 0
    fi
    if python3 "$HELPER" stratum-tag --port "$port" --expect-tag "$COINBASE_TEXT"; then
        log "verify: stratum job carries the new coinbase tag"
        return 0
    fi
    log "WARNING: the stratum job did not show the new coinbase tag yet"
    if [ "$STRICT_PROBE" -eq 1 ]; then
        return 1
    fi
    return 0
}

rollback_after_failure() {
    local bk=$1 reason=$2

    log "apply: FAILED: $reason"
    log "apply: restoring $POOL_CONFIG from $bk"
    restore_file "$bk/pool.yaml" "$POOL_CONFIG"
    if [ "$NO_RESTART" -eq 1 ]; then
        die "apply failed; config restored, $POOL_SERVICE untouched"
    fi
    log "apply: restarting $POOL_SERVICE with the previous config"
    if systemctl restart "$POOL_SERVICE"; then
        if sleep 2 && systemctl is-active --quiet "$POOL_SERVICE"; then
            log "apply: service is back on the previous config"
        else
            log "WARNING: $POOL_SERVICE is not active after rollback; check: systemctl status $POOL_SERVICE"
        fi
    else
        log "WARNING: $POOL_SERVICE restart failed after rollback; check: systemctl status $POOL_SERVICE"
    fi
    die "apply failed and was rolled back ($reason)"
}

do_apply() {
    local tmp stamp bk out changed since log_check level tmpdir
    local n=1

    [ -r "$POOL_CONFIG" ] || die "pool config $POOL_CONFIG is not readable"
    # Edit the symlink target, never replace the link with a regular file.
    POOL_CONFIG=$(resolve_path "$POOL_CONFIG")
    if [ "$DRY_RUN" -eq 1 ]; then
        # A dry run may run as non-root: render into a user-writable dir
        # instead of next to the (root-only) live config.
        tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/sp-fee-dry.XXXXXX")
        tmp=$tmpdir/pool.yaml
        # shellcheck disable=SC2064
        trap "rm -rf '$tmpdir'" EXIT INT TERM
    else
        tmp=$(mktemp "$(dirname "$POOL_CONFIG")/.pool-fee.XXXXXX")
        # shellcheck disable=SC2064
        trap "rm -f '$tmp'" EXIT INT TERM
    fi
    out=$(python3 "$HELPER" render --pool-config "$POOL_CONFIG" --out "$tmp" \
        --coin "$COIN_UC" --fee-percent "$FEE_PERCENT" \
        --fee-address "$FEE_ADDRESS" --coinbase-text "$COINBASE_TEXT") || \
        die "could not render $POOL_CONFIG (live config untouched)"
    printf '%s\n' "$out"
    changed=$(printf '%s\n' "$out" | sed -n 's/^fee-changed=//p')
    if [ "${changed:-0}" = "0" ]; then
        log "apply: fee and coinbase tag already match, nothing to change"
        return 0
    fi
    if [ "$DRY_RUN" -eq 1 ]; then
        log "apply: dry run, $POOL_CONFIG would be updated (fee_percent=$FEE_PERCENT)"
        return 0
    fi

    stamp=$(date +%Y%m%d-%H%M%S)
    # mkdir (not mkdir -p) makes timestamp+suffix allocation atomic: two
    # concurrent runs can never share one backup directory.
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
    chmod 600 "$bk/pool.yaml"
    {
        printf 'POOL_CONFIG=%q\n' "$POOL_CONFIG"
        printf 'POOL_SERVICE=%q\n' "$POOL_SERVICE"
        printf 'COIN=%q\n' "$COIN_UC"
        printf 'STAMP=%q\n' "$stamp"
    } > "$bk/meta.env"
    chmod 600 "$bk/meta.env"
    log "apply: backup written to $bk (root-only)"

    if [ -z "$POOL_BIN" ] || [ ! -x "$POOL_BIN" ]; then
        die "pool binary not found (use --pool-bin); live config untouched"
    fi
    if ! "$POOL_BIN" --check-config "$tmp" >/dev/null; then
        die "rendered config does not parse; live config untouched"
    fi
    log "apply: rendered config passes --check-config"

    # Same directory -> rename is atomic; the live file is never truncated.
    mv -f "$tmp" "$POOL_CONFIG"
    trap - EXIT INT TERM
    log "apply: $POOL_CONFIG replaced atomically"

    if [ "$NO_RESTART" -eq 1 ]; then
        log "apply: --no-restart, service untouched (rollback: $0 rollback $bk)"
        return 0
    fi
    since=$(date +%s)
    log "apply: restarting $POOL_SERVICE"
    if ! systemctl restart "$POOL_SERVICE"; then
        rollback_after_failure "$bk" "pool restart failed"
    fi
    if ! wait_active; then
        rollback_after_failure "$bk" "pool service did not become active"
    fi
    log_check=1
    level=$(sed -n 's/^[[:space:]]*log_level:[[:space:]]*\([a-zA-Z]*\).*/\1/p' \
        "$POOL_CONFIG" 2>/dev/null | head -1)
    case "$level" in
        warn|warning|error)
            log "verify: log_level is '$level', startup log check skipped"
            log_check=0
            ;;
    esac
    if [ "$log_check" -eq 1 ] && ! wait_running_log "$since"; then
        rollback_after_failure "$bk" "pool did not log a running startup"
    fi
    log "verify: $POOL_SERVICE is active"
    if [ "$PROBE" -eq 1 ]; then
        if ! probe_tag; then
            rollback_after_failure "$bk" "stratum tag probe failed"
        fi
    fi
    log "apply: OK. Rollback: sudo bash $0 rollback $bk"
}

do_rollback() {
    local dir=${ROLLBACK_DIR:-} pool_diff=0
    if [ -z "$dir" ]; then
        dir=$(ls -1d "$BACKUP_ROOT"/*/ 2>/dev/null | sort -V | tail -1 || true)
    fi
    [ -n "$dir" ] && [ -d "$dir" ] || die "no backup found under $BACKUP_ROOT"
    [ -r "$dir/meta.env" ] || die "$dir/meta.env missing"
    # shellcheck disable=SC1090
    . "$dir/meta.env"
    POOL_CONFIG=$(resolve_path "$POOL_CONFIG")
    log "rollback: using backup $dir"
    if [ "$DRY_RUN" -eq 1 ]; then
        log "rollback: dry run, would restore $POOL_CONFIG"
        return 0
    fi
    cmp -s "$dir/pool.yaml" "$POOL_CONFIG" || pool_diff=1
    restore_file "$dir/pool.yaml" "$POOL_CONFIG"
    if [ "$NO_RESTART" -eq 1 ]; then
        log "rollback: --no-restart, service untouched"
        return 0
    fi
    if [ "$pool_diff" -eq 0 ]; then
        log "rollback: config already matches the backup, service untouched"
        return 0
    fi
    systemctl restart "$POOL_SERVICE"
    wait_active || die "pool service did not come back after rollback"
    log "rollback: $POOL_SERVICE restarted with the previous config"
}

case "$ACTION" in
    apply) do_apply ;;
    rollback) do_rollback ;;
    *) die "unknown action $ACTION" ;;
esac
