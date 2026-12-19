#!/usr/bin/env bash
# Update the block-explorer links in the production pool dashboards.
#
#   sudo bash deploy/update-explorers.sh apply     # patch the dashboards
#   sudo bash deploy/update-explorers.sh rollback  # restore the last backup
#   bash deploy/update-explorers.sh --dry-run       # show the diff, write nothing
#
# DGB/BTC/BCH -> TokenView (block /en/block/<n>, tx /en/tx/<id>)
# XEC is left untouched (TokenView has no eCash page; explorer.e.cash stays).
set -euo pipefail

DRY=0
MODE=apply
for a in "$@"; do
    case "$a" in
        --dry-run) DRY=1 ;;
        apply|rollback) MODE=$a ;;
        *) echo "unknown argument: $a" >&2; exit 2 ;;
    esac
done

BACKUP_ROOT=/var/backups/spiral-pool-c-explorers

# coin|file|old marker(s)
TARGETS=(
    "dgb|/usr/share/dgbstratum/www/dashboard.html|https://digiexplorer.info"
    "btc|/usr/share/btcstratum/www/dashboard.html|https://mempool.space"
    "bch|/usr/share/cashstratum/www/dashboard.html|https://blockchair.com/bitcoin-cash"
)

if [ "$DRY" -eq 0 ] && [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: run as root (or use --dry-run)" >&2
    exit 1
fi

if [ "$MODE" = rollback ]; then
    last=$(ls -1d "$BACKUP_ROOT"/*/ 2>/dev/null | sort | tail -1)
    [ -n "$last" ] || { echo "ERROR: no backup in $BACKUP_ROOT" >&2; exit 1; }
    while IFS='|' read -r coin file _old; do
        [ -f "$last/$coin/dashboard.html" ] || continue
        cp -a "$last/$coin/dashboard.html" "$file"
        echo "restored $file from $last"
    done < <(printf '%s\n' "${TARGETS[@]}")
    exit 0
fi

if [ "$DRY" -eq 1 ]; then
    OUT=$(mktemp -d)
else
    STAMP=$(date +%Y%m%d-%H%M%S)
    OUT="$BACKUP_ROOT/$STAMP"
    mkdir -p "$OUT"
    chmod 700 "$BACKUP_ROOT" "$OUT"
fi

python3 - "$OUT" "$DRY" <<'PY'
import os, shutil, sys

out, dry = sys.argv[1], sys.argv[2] == "1"

# coin: (file, [(old, new), ...])
targets = {
    "dgb": ("/usr/share/dgbstratum/www/dashboard.html", [
        ('const EXPLORER = "https://digiexplorer.info";',
         'const EXPLORER = "https://dgb.tokenview.io/en";'),
        ('href="https://digiexplorer.info/"', 'href="https://dgb.tokenview.io/"'),
        ('>digiexplorer.info</a>', '>dgb.tokenview.io</a>'),
        ('using <a href="https://digiexplorer.info/" target="_blank" rel="noopener noreferrer">digiexplorer.info</a>',
         'using <a href="https://dgb.tokenview.io/" target="_blank" rel="noopener noreferrer">dgb.tokenview.io</a>'),
    ]),
    "btc": ("/usr/share/btcstratum/www/dashboard.html", [
        ('const EXPLORER="https://mempool.space", BLOCK_PATH="/block/", TX_PATH="/tx/";',
         'const EXPLORER="https://btc.tokenview.io/en", BLOCK_PATH="/block/", TX_PATH="/tx/";'),
        ('href="https://mempool.space"', 'href="https://btc.tokenview.io/"'),
        ('>mempool.space</a>', '>btc.tokenview.io</a>'),
    ]),
    "bch": ("/usr/share/cashstratum/www/dashboard.html", [
        ('const EXPLORER="https://blockchair.com/bitcoin-cash", BLOCK_PATH="/block/", TX_PATH="/transaction/";',
         'const EXPLORER="https://bch.tokenview.io/en", BLOCK_PATH="/block/", TX_PATH="/tx/";'),
        ('href="https://blockchair.com/bitcoin-cash"', 'href="https://bch.tokenview.io/"'),
        ('>blockchair.com</a>', '>bch.tokenview.io</a>'),
    ]),
}

fail = 0
for coin, (path, subs) in targets.items():
    with open(path, encoding="utf-8", errors="surrogateescape") as fh:
        original = fh.read()
    new = original
    applied = []
    for old, rep in subs:
        if old in new:
            new = new.replace(old, rep)
            applied.append(old[:48])
    changed = new != original
    print(f"== {coin}: {path} ({len(applied)} replacement(s))")
    if not changed:
        print("   nothing to change")
        continue
    for a in applied:
        print(f"   - {a}")
    if dry:
        import difflib
        diff = difflib.unified_diff(original.splitlines(), new.splitlines(), lineterm="", n=0)
        shown = 0
        for line in diff:
            if line.startswith(("+", "-")) and not line.startswith(("+++", "---")):
                print("   " + line[:150])
                shown += 1
                if shown > 12:
                    print("   ...")
                    break
        continue
    dest = os.path.join(out, coin)
    os.makedirs(dest, mode=0o700, exist_ok=True)
    backup = os.path.join(dest, "dashboard.html")
    shutil.copy2(path, backup)
    os.chmod(backup, 0o600)
    tmp = path + ".tmp-explorer"
    with open(tmp, "w", encoding="utf-8", errors="surrogateescape") as fh:
        fh.write(new)
    shutil.copymode(path, tmp)
    shutil.copystat(path, tmp, follow_symlinks=True)
    os.replace(tmp, path)
    print(f"   written (backup {backup})")

sys.exit(fail)
PY

if [ "$DRY" -eq 0 ]; then
    ok=1
    grep -q 'tokenview.io' /usr/share/dgbstratum/www/dashboard.html || ok=0
    grep -q 'tokenview.io' /usr/share/btcstratum/www/dashboard.html || ok=0
    grep -q 'tokenview.io' /usr/share/cashstratum/www/dashboard.html || ok=0
    if [ "$ok" -ne 1 ]; then
        echo "ERROR: validation failed -> rolling back" >&2
        bash "$0" rollback
        exit 1
    fi
    echo "OK: dashboards updated (backup $OUT)"
    echo "rollback: sudo bash $0 rollback"
fi
