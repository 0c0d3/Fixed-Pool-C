#!/usr/bin/env python3
"""Print a DGB node field (default: blocks) from the production RPC config.

Only non-secret values are printed. Used by tests/final_prod_dgb.sh.
"""

import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import real_node_config as rnc  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", required=True)
    ap.add_argument("--coin", default="DGB")
    ap.add_argument("--method", default="getblockchaininfo")
    ap.add_argument("--field", default="blocks")
    args = ap.parse_args()

    try:
        with open(args.config, "r", encoding="utf-8", errors="replace") as f:
            doc = rnc.yaml.safe_load(f)
    except OSError as e:
        print(f"node_info: cannot read config: {e}", file=sys.stderr)
        return 1
    coin = rnc.find_coin(doc, args.coin)
    if coin is None:
        print(f"node_info: coin {args.coin} not found", file=sys.stderr)
        return 1
    nodes = coin.get("nodes") or []
    usable = [n for n in nodes if isinstance(n, dict) and rnc.scalar(n.get("host")).strip()]
    if not usable:
        print("node_info: no node with host", file=sys.stderr)
        return 1
    node = sorted(usable, key=lambda n: int(n.get("priority") or 0))[0]
    host = rnc.scalar(node.get("host")).strip()
    port = int(node.get("port") or 0)
    user = rnc.scalar(node.get("user"))
    password = rnc.scalar(node.get("password"))
    tls_verify = 1 if node.get("tls_verify", 1) else 0
    try:
        result = rnc.rpc_call(rnc.rpc_url(host, port), user, password, args.method,
                              [], tls_verify)
    except RuntimeError as e:
        print(f"node_info: {e}", file=sys.stderr)
        return 1
    if isinstance(result, dict) and args.field in result:
        print(result[args.field])
        return 0
    print(json.dumps(result)[:200])
    return 0


if __name__ == "__main__":
    sys.exit(main())
