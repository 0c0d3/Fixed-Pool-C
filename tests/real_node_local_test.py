#!/usr/bin/env python3
"""Local end-to-end test of the real-node harness against a mock JSON-RPC node.

Runs tests/real_node_all.sh with SP_REAL_ALLOW_NONROOT=1 and a synthetic
production-like config. Does not need root and does not touch real nodes.
"""

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PROJECT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HEIGHT = 12345
NTIME = 0x65B00000
PREV = "0000000000000000000000000000000000000000000000000000000000000002"
TX_DATA = "01000000"
TXID = hashlib.sha256(hashlib.sha256(bytes.fromhex(TX_DATA)).digest()).digest()[::-1].hex()

WALLETS = {
    "DGB": "D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z",
    "BTC": "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4",
    "BCH": "bitcoincash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvcnueldtz",
    "XEC": "ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4",
}
FAKE_PASSWORD = "mock-rpc-pass"


class MockNode(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(length) or b"{}")
        method = req.get("method")
        if method == "getblockchaininfo":
            result = {"blocks": HEIGHT, "chain": "main", "bestblockhash": PREV}
        elif method == "validateaddress":
            result = {"isvalid": True}
        elif method == "getblocktemplate":
            result = {
                "version": 0x20000000,
                "previousblockhash": PREV,
                "transactions": [{"data": TX_DATA, "txid": TXID}],
                "coinbasevalue": 5000000000,
                "bits": "207fffff",
                "curtime": NTIME,
                "height": HEIGHT,
            }
        elif method == "submitblock":
            result = None
        elif method == "getblockhash":
            result = PREV
        else:
            result = None
        payload = {"result": result, "error": None, "id": req.get("id")}
        data = json.dumps(payload).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def main():
    if len(sys.argv) != 2:
        print("usage: real_node_local_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    binary = os.path.abspath(sys.argv[1])
    mock = ThreadingHTTPServer(("127.0.0.1", 0), MockNode)
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    rpc_port = mock.server_address[1]

    workdir = tempfile.mkdtemp(prefix="spiral-real-local-")
    prod_cfg = os.path.join(workdir, "config-prod.yaml")
    with open(prod_cfg, "w") as f:
        f.write("version: 1\ncoins:\n")
        for coin, wallet in WALLETS.items():
            f.write(f"""\
  - symbol: {coin}
    pool_id: {coin.lower()}_mock
    enabled: true
    address: "{wallet}"
    stratum:
      port: 3333
      extranonce2_size: 8
      difficulty:
        initial: 1.0
    nodes:
      - id: primary
        host: 127.0.0.1
        port: {rpc_port}
        user: mockuser
        password: "{FAKE_PASSWORD}"
        priority: 0
        zmq:
          enabled: false
""")

    evdir = os.path.join(PROJECT, "evidence", "real-node-harness")
    os.makedirs(evdir, exist_ok=True)
    summary_path = os.path.join(evdir, "local-summary.txt")
    log_path = os.path.join(evdir, "local-all.log")

    env = os.environ.copy()
    env.update({
        "SP_REAL_CONFIG": prod_cfg,
        "SP_REAL_ALLOW_NONROOT": "1",
        "SP_REAL_BIN": binary,
        "SP_REAL_DASHBOARD_DIR": os.path.join(PROJECT, "dashboard"),
        "SP_REAL_SUMMARY_FILE": summary_path,
        "SP_REAL_CLIENT_TIMEOUT": "120",
    })
    try:
        proc = subprocess.run(["bash", os.path.join(PROJECT, "tests", "real_node_all.sh")],
                              env=env, cwd=PROJECT, capture_output=True, text=True,
                              timeout=600)
    finally:
        mock.shutdown()
        shutil.rmtree(workdir, ignore_errors=True)
    output = proc.stdout + proc.stderr
    with open(log_path, "w") as f:
        f.write(output)

    failures = 0
    passes = output.count("status=PASS")
    fails = output.count("status=FAIL")
    if proc.returncode != 0:
        print(f"FAIL harness exit code {proc.returncode}")
        failures += 1
    if passes < 4 or fails != 0:
        print(f"FAIL expected 4 PASS, got passes={passes} fails={fails}")
        failures += 1
    # Secret hygiene: neither wallets nor the RPC password may leak to stdout.
    for coin, wallet in WALLETS.items():
        if wallet in output:
            print(f"FAIL wallet for {coin} leaked to output")
            failures += 1
    if FAKE_PASSWORD in output:
        print("FAIL RPC password leaked to output")
        failures += 1
    if failures == 0:
        print(f"PASS real-node harness local test (4 coins), evidence: {log_path}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
