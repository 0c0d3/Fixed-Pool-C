#!/usr/bin/env python3
"""Extract one coin from the production Spiral config and write a temporary
config for the C pool.

Runs as root in real use (the production config is root-only). It NEVER prints
credentials or the wallet address: only a redacted summary. The generated
config is written with mode 0600 by the caller-provided path.
"""

import argparse
import base64
import json
import os
import ssl
import sys
import urllib.error
import urllib.request

try:
    import yaml
except ImportError:  # pragma: no cover
    yaml = None


def fail(msg):
    print(f"prepare: FAIL {msg}", file=sys.stderr)
    sys.exit(1)


def rpc_url(host, port):
    if host.startswith("http://") or host.startswith("https://"):
        return host.rstrip("/") + "/"
    return f"http://{host}:{port}/"


def rpc_call(url, user, password, method, params, tls_verify):
    payload = json.dumps({"jsonrpc": "1.0", "id": "spiral-c-harness", "method": method,
                          "params": params}).encode()
    req = urllib.request.Request(url, data=payload, headers={
        "Content-Type": "application/json",
        "Authorization": "Basic " + base64.b64encode(
            f"{user}:{password}".encode()).decode(),
    })
    ctx = None
    if url.startswith("https://"):
        ctx = ssl.create_default_context()
        if not tls_verify:
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE
    try:
        with urllib.request.urlopen(req, timeout=15, context=ctx) as resp:
            body = resp.read(8 * 1024 * 1024)
    except urllib.error.HTTPError as e:
        raise RuntimeError(f"HTTP {e.code} from node") from None
    except (urllib.error.URLError, OSError) as e:
        raise RuntimeError(f"node unreachable: {e.reason if hasattr(e, 'reason') else e}") from None
    doc = json.loads(body)
    if doc.get("error"):
        err = doc["error"]
        raise RuntimeError(f"RPC error {err.get('code')}: {err.get('message')}")
    return doc.get("result")


def find_coin(doc, symbol):
    coins = doc.get("coins") or []
    if not isinstance(coins, list):
        return None
    want = symbol.upper()
    exact = []
    related = []
    for c in coins:
        if not isinstance(c, dict):
            continue
        sym = str(c.get("symbol", "")).upper()
        if sym == want:
            exact.append(c)
        elif sym.startswith(want + "-"):
            related.append(c)

    def score(c):
        s = (str(c.get("symbol", "")) + " " + str(c.get("pool_id", ""))).lower()
        return (1 if "scrypt" in s else 0, 0 if c.get("enabled") else 1)

    if exact:
        return sorted(exact, key=score)[0]
    if related:
        return sorted(related, key=score)[0]
    return None


def scalar(v):
    if v is None:
        return ""
    return str(v)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", required=True, help="production Spiral YAML config")
    ap.add_argument("--coin", required=True)
    ap.add_argument("--stratum-port", type=int, required=True)
    ap.add_argument("--api-port", type=int, required=True)
    ap.add_argument("--dashboard-dir", default="")
    ap.add_argument("--tls-port", type=int, default=0)
    ap.add_argument("--v2-port", type=int, default=0)
    ap.add_argument("--v2-key-dir", default="")
    ap.add_argument("--tls-cert", default="")
    ap.add_argument("--tls-key", default="")
    ap.add_argument("--log-level", default="debug")
    ap.add_argument("--api-bind", default="127.0.0.1")
    ap.add_argument("--db-enabled", action="store_true")
    ap.add_argument("--db-sslmode", default="prefer")
    ap.add_argument("--zmq", action="store_true")
    ap.add_argument("--difficulty-initial", type=float, default=None)
    ap.add_argument("--out", required=True, help="temporary C pool config (0600)")
    ap.add_argument("--env-out", help="optional non-secret KEY=VALUE summary file")
    ap.add_argument("--no-probe", action="store_true")
    args = ap.parse_args()

    if yaml is None:
        fail("PyYAML is not installed (python3-yaml)")
    try:
        with open(args.config, "r", encoding="utf-8", errors="replace") as f:
            doc = yaml.safe_load(f)
    except PermissionError:
        fail(f"cannot read {args.config} (run with sudo)")
    except OSError as e:
        fail(f"cannot read config: {e}")
    except yaml.YAMLError as e:
        fail(f"invalid YAML in production config: {e}")
    if not isinstance(doc, dict):
        fail("production config is not a YAML mapping")

    coin = find_coin(doc, args.coin)
    if coin is None:
        fail(f"coin {args.coin.upper()} not found in production config")

    wallet = scalar(coin.get("address")).strip()
    if not wallet:
        wallet = scalar(coin.get("fee_address") or coin.get("feeAddress")).strip()
    if not wallet:
        payments = coin.get("payments") or {}
        if isinstance(payments, dict):
            wallet = scalar(payments.get("fee_address") or
                            payments.get("feeAddress")).strip()
    pool_id = scalar(coin.get("pool_id")).strip()
    nodes = coin.get("nodes") or []
    node = None
    if isinstance(nodes, list):
        usable = [n for n in nodes if isinstance(n, dict) and scalar(n.get("host")).strip()]
        usable.sort(key=lambda n: int(n.get("priority") or 0))
        if usable:
            node = usable[0]
    if not wallet:
        fail(f"coin {args.coin.upper()} has no wallet address in production config")
    if not pool_id:
        fail(f"coin {args.coin.upper()} has no pool_id in production config")
    if node is None:
        fail(f"coin {args.coin.upper()} has no node with host in production config")

    host = scalar(node.get("host")).strip()
    port = int(node.get("port") or 0)
    user = scalar(node.get("user"))
    password = scalar(node.get("password"))
    tls_verify = 1 if node.get("tls_verify", 1) else 0
    if port <= 0 or port > 65535:
        fail(f"coin {args.coin.upper()} node has invalid port")

    stratum = coin.get("stratum") or {}
    if not isinstance(stratum, dict):
        stratum = {}
    en2_size = int(stratum.get("extranonce2_size") or 8)
    if en2_size < 1 or en2_size > 32:
        en2_size = 8
    diff_cfg = stratum.get("difficulty") or {}
    if not isinstance(diff_cfg, dict):
        diff_cfg = {}
    initial_diff = float(diff_cfg.get("initial") or 1.0)
    if args.difficulty_initial is not None:
        initial_diff = args.difficulty_initial
    if not (initial_diff > 0):
        initial_diff = 1.0
    node_zmq = node.get("zmq") if isinstance(node.get("zmq"), dict) else {}
    zmq_enabled = bool(args.zmq and node_zmq.get("enabled") and
                       node_zmq.get("endpoint"))
    zmq_endpoint = str(node_zmq.get("endpoint") or "")
    db_doc = doc.get("database") if isinstance(doc.get("database"), dict) else {}
    db_block = "  enabled: false"
    if args.db_enabled:
        if not db_doc:
            fail("database section missing in production config")
        db_block = f"""  enabled: true
  host: {json.dumps(str(db_doc.get("host") or "localhost"))}
  port: {int(db_doc.get("port") or 5432)}
  user: {json.dumps(str(db_doc.get("user") or ""))}
  password: {json.dumps(str(db_doc.get("password") or ""))}
  database: {json.dumps(str(db_doc.get("database") or ""))}
  sslmode: {json.dumps(args.db_sslmode)}
  statementTimeout: 5s
  maxConnections: {int(db_doc.get("maxConnections") or 4)}"""

    url = rpc_url(host, port)
    height = None
    chain = ""
    if not args.no_probe:
        try:
            info = rpc_call(url, user, password, "getblockchaininfo", [], tls_verify)
            height = info.get("blocks") if isinstance(info, dict) else None
            chain = info.get("chain", "") if isinstance(info, dict) else ""
            va = rpc_call(url, user, password, "validateaddress", [wallet], tls_verify)
            if isinstance(va, dict) and va.get("isvalid") is False:
                fail("wallet address rejected by the node (validateaddress isvalid=false)")
        except RuntimeError as e:
            fail(str(e))
        except Exception as e:  # noqa: BLE001 - report exact reason
            fail(f"node probe failed: {type(e).__name__}: {e}")

    cfg = f"""\
# Generated by tests/real_node_config.py - temporary, mode 0600.
version: 1
global:
  log_level: {args.log_level}
  log_format: text
  api_enabled: true
  api_port: {args.api_port}
  api_bind_address: {args.api_bind}
  api_token: ""
  api_cors_origin: ""
  dashboard_dir: "{args.dashboard_dir}"
  stratum_v2_key_dir: "{args.v2_key_dir}"
database:
{db_block}
coins:
  - symbol: {args.coin.upper()}
    pool_id: {pool_id}
    enabled: true
    address: "{wallet}"
    coinbase_text: "Spiral Pool C"
    stratum:
      port: {args.stratum_port}
      extranonce2_size: {en2_size}
      port_tls: {args.tls_port}
      port_v2: {args.v2_port}
      tls:
        cert_file: "{args.tls_cert}"
        key_file: "{args.tls_key}"
        min_version: "1.2"
      difficulty:
        initial: {initial_diff!r}
        allowMinerOverride: true
        varDiff:
          enabled: false
          minDiff: 0.000000001
          maxDiff: 1000000000000
          targetTime: 10
          retargetTime: 60
      connection:
        maxConnections: 32
        maxConnectionsPerIP: 32
        timeout: 300s
      banning:
        enabled: false
      version_rolling:
        enabled: true
        mask: 536862720
      job_rebroadcast: 30s
    nodes:
      - id: real-node
        host: "{host}"
        port: {port}
        user: "{user}"
        password: "{password}"
        priority: 0
        tls_verify: {tls_verify}
        zmq:
          enabled: {str(zmq_enabled).lower()}
          endpoint: "{zmq_endpoint}"
"""
    try:
        fd = os.open(args.out, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(cfg)
    except OSError as e:
        fail(f"cannot write temporary config: {e}")

    if args.env_out:
        env = (f"COIN={args.coin.upper()}\n"
               f"POOL_ID={pool_id}\n"
               f"NODE={host}:{port}\n"
               f"HEIGHT={height if height is not None else ''}\n")
        with open(args.env_out, "w", encoding="utf-8") as f:
            f.write(env)

    print(f"prepare: coin={args.coin.upper()} pool_id={pool_id} node={host}:{port} "
          f"wallet=<redacted:{len(wallet)} chars> chain={chain or '?'} "
          f"height={height if height is not None else '?'} "
          f"stratum_port={args.stratum_port} api_port={args.api_port}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
