#!/usr/bin/env bash
# Run the real-node validation for every supported coin, DGB first.
#
#   sudo bash tests/real_node_all.sh
#
# Never touches the production pool, its services, tables or database: it only
# reads /opt/spiralpool-test/config-prod.yaml. Credentials are never printed.

set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)

if [ "$(id -u)" -ne 0 ] && [ "${SP_REAL_ALLOW_NONROOT:-0}" != "1" ]; then
    echo "ERROR: this harness must run as root (sudo)"
    exit 2
fi

umask 077
SUMMARY=${SP_REAL_SUMMARY_FILE:-/tmp/spiral-real-node-summary-$(date +%Y%m%d-%H%M%S).txt}
: > "$SUMMARY"
export SP_REAL_SUMMARY_FILE="$SUMMARY"

FAILED=0
for COIN in DGB BTC BCH XEC; do
    echo
    echo "########## $COIN ##########"
    if ! bash "$SCRIPT_DIR/real_node_test.sh" "$COIN"; then
        FAILED=$((FAILED + 1))
    fi
done

echo
echo "===== resumen (sin credenciales) ====="
cat "$SUMMARY"
echo "resumen guardado en: $SUMMARY"
if [ "$FAILED" -ne 0 ]; then
    echo "$FAILED moneda(s) fallaron"
    exit 1
fi
echo "todas las monedas pasaron"
exit 0
