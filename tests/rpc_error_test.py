#!/usr/bin/env python3
"""Regression: daemon JSON-RPC errors are surfaced (redacted) and the
getblocktemplate params match the Go pool per coin (DGB rules+algo, BTC segwit).
"""

import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

failures = 0
gbt_params = []


def check(cond, what):
    global failures
    if cond:
        print(f"PASS {what}")
    else:
        print(f"FAIL {what}")
        failures += 1


class Daemon(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(length) or b"{}")
        method = req.get("method")
        if method == "getblocktemplate":
            gbt_params.append(req.get("params"))
            payload = {"result": None,
                       "error": {"code": -8, "message": "mock daemon says no"},
                       "id": req.get("id")}
            data = json.dumps(payload).encode()
            self.send_response(500)
        elif method == "getblockchaininfo":
            payload = {"result": {"blocks": 100, "chain": "main"}, "error": None,
                       "id": req.get("id")}
            data = json.dumps(payload).encode()
            self.send_response(200)
        else:
            payload = {"result": None, "error": {"code": -32601, "message": "no"},
                       "id": req.get("id")}
            data = json.dumps(payload).encode()
            self.send_response(500)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: false
database:
  enabled: false
coins:
  - symbol: {symbol}
    pool_id: {symbol}_rpc_err
    enabled: true
    address: ""
    coinbase_text: "Spiral Pool"
    coinbase_script_hex: "76a914{hash20}88ac"
    stratum:
      port: {port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 4
    nodes:
      - id: mock
        host: 127.0.0.1
        port: {rpc_port}
        user: rpcuser
        password: "secretpass"
"""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def run_coin(server, workdir, daemon_port, symbol):
    start_idx = len(gbt_params)
    cfg = os.path.join(workdir, f"{symbol}.yaml")
    with open(cfg, "w") as f:
        f.write(CONFIG.format(symbol=symbol, port=free_port(), rpc_port=daemon_port,
                              hash20="11" * 20))
    logpath = os.path.join(workdir, f"{symbol}.log")
    with open(logpath, "wb") as logf:
        proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)
        try:
            deadline = time.time() + 10
            log = ""
            while time.time() < deadline:
                time.sleep(0.2)
                with open(logpath, "rb") as r:
                    log = r.read().decode("utf-8", "replace")
                if "getblocktemplate failed" in log:
                    break
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    return log, gbt_params[start_idx:]


def main():
    if len(sys.argv) != 2:
        print("usage: rpc_error_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    daemon = ThreadingHTTPServer(("127.0.0.1", 0), Daemon)
    threading.Thread(target=daemon.serve_forever, daemon=True).start()
    port = daemon.server_address[1]
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-rpcerr-")

    log_dgb, params_dgb = run_coin(server, workdir, port, "DGB")
    log_btc, params_btc = run_coin(server, workdir, port, "BTC")

    check("HTTP 500: RPC error -8: mock daemon says no" in log_dgb,
          "daemon error code/message surfaced in the pool log")
    check("rpcuser" not in log_dgb and "secretpass" not in log_dgb,
          "RPC credentials are not echoed")
    # A deterministic JSON-RPC error must not be retried like a transport
    # error: one getblocktemplate attempt per refresh (before the fix it was
    # retried 3 times).
    check(len(params_dgb) < 3,
          f"daemon JSON-RPC errors are not retried (GBT attempts: {len(params_dgb)})")
    check(bool(params_dgb) and bool(params_btc), "getblocktemplate params recorded")
    check(bool(params_dgb) and all(p == [{"rules": ["segwit", "digidollar-oracle"]},
                                        "sha256d"] for p in params_dgb),
          "DGB sends rules + sha256d multi-algo param")
    check(bool(params_btc) and all(p == [{"rules": ["segwit"]}] for p in params_btc),
          "BTC sends the segwit rule")

    daemon.shutdown()
    print(f"\nrpc error test: {failures} failure(s), workdir: {workdir}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
