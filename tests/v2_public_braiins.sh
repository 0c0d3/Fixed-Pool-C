#!/usr/bin/env bash
# Prepare exposing the C pool's Stratum V2 port through the VPS reverse tunnel.
#
#   bash tests/v2_public_braiins.sh          # show instructions + exact command
#   bash tests/v2_public_braiins.sh --run    # run the tunnel in foreground
#
# The user runs this; it needs no sudo unless authority.key is root-only
# (then the pubkey placeholder is printed and the sudo command is shown).
set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(cd "$SCRIPT_DIR/.." && pwd)

TUNNEL_HOST=${SP_TUNNEL_HOST:-dgbpool-tunnel}
LOCAL_PORT=${SP_V2_LOCAL_PORT:-6435}
REMOTE_PORT=${SP_V2_REMOTE_PORT:-7435}
KEY_DIR=${SP_C_KEY_DIR:-/var/lib/spiral-pool-c/sv2-keys}
PUBKEY_TOOL=${SP_PUBKEY_TOOL:-$PROJECT_DIR/build/sv2_pubkey}
PUBLIC_HOST=${SP_V2_PUBLIC_HOST:-dgbsolo.duckdns.org}

PUBKEY=""
if [ -x "$PUBKEY_TOOL" ] && [ -r "$KEY_DIR/authority.key" ]; then
    PUBKEY=$("$PUBKEY_TOOL" "$KEY_DIR/authority.key" 2>/dev/null || true)
fi
if [ -n "$PUBKEY" ]; then
    URL="stratum2+tcp://$PUBLIC_HOST:$REMOTE_PORT/$PUBKEY"
    PUBKEY_NOTE="pubkey derivada de $KEY_DIR/authority.key (solo la mitad pública)."
else
    URL="stratum2+tcp://$PUBLIC_HOST:$REMOTE_PORT/<authority-pubkey-hex>"
    PUBKEY_NOTE="No se pudo leer $KEY_DIR/authority.key; obtené la pubkey con:
    sudo $PUBKEY_TOOL $KEY_DIR/authority.key"
fi

listening=0
python3 - "$LOCAL_PORT" <<'PY' && listening=1 || true
import socket, sys
s = socket.socket()
s.settimeout(0.5)
try:
    s.connect(("127.0.0.1", int(sys.argv[1])))
except OSError:
    sys.exit(1)
finally:
    s.close()
sys.exit(0)
PY

cat <<EOF

==================== Stratum V2 público para Braiins ====================
1) En el VPS, authorized_keys debe permitir el forward de 0.0.0.0:$REMOTE_PORT:
     restrict,permitlisten="0.0.0.0:$REMOTE_PORT" ssh-ed25519 AAAA... dgb-tunnel
   (ssh-ed25519 AAAA... = la clave con la que te conectás a $TUNNEL_HOST)

2) En esta máquina, con el pool C de DGB corriendo (V2 en 127.0.0.1:$LOCAL_PORT):
     ssh -N -R 0.0.0.0:$REMOTE_PORT:127.0.0.1:$LOCAL_PORT $TUNNEL_HOST

   Comando listo: bash tests/v2_public_braiins.sh --run

3) En el minero (Braiins) cargar:
     $URL
   $PUBKEY_NOTE

   $([ "$listening" = 1 ] && echo "Estado: V2 local en $LOCAL_PORT está escuchando." || echo "AVISO: V2 local en $LOCAL_PORT no está escuchando; arrancá el pool C (tests/dgb_parallel_test.sh o final_prod_dgb.sh).")

LIMITACIÓN IMPORTANTE (Braiins): el firmware Braiins OS puede no exponer una
opción para fijar la authority key del pool. Nuestro certificado Noise NX está
firmado por la authority key local de esta instalación; si el firmware no
permite configurarla (o solo acepta la autoridad de una pool SV2 integrada),
el handshake será rechazado aunque la URL sea correcta. En ese caso la
alternativa es V1/TLS o usar un firmware/implementación SV2 configurable.
No se puede verificar sin el hardware.
=========================================================================
EOF

if [ "${1:-}" = "--run" ]; then
    exec ssh -N -R "0.0.0.0:$REMOTE_PORT:127.0.0.1:$LOCAL_PORT" "$TUNNEL_HOST"
fi
