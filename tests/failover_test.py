#!/usr/bin/env python3
"""Node failover (PR-04): the primary node is dead, the pool must keep mining
through the backup node and expose which node is active in /metrics."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

failures = 0
HEIGHT = 1234
NTIME = 0x6553F100
NBITS = 0x207FFFFF
PREV = "0" * 63 + "2"
COINBASE_VALUE = 5000000000


def check(cond, what):
    global failures
    print(("PASS " if cond else "FAIL ") + what)
    if not cond:
        failures += 1


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class MockNode(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(length) or b"{}")
        method = req.get("method")
        result = None
        if method == "getblocktemplate":
            result = {
                "version": 0x20000000,
                "previousblockhash": PREV,
                "transactions": [],
                "coinbasevalue": COINBASE_VALUE,
                "bits": f"{NBITS:08x}",
                "curtime": NTIME,
                "height": HEIGHT,
            }
        elif method == "getblockchaininfo":
            result = {"blocks": HEIGHT, "chain": "test"}
        elif method == "getmininginfo":
            result = {"blocks": HEIGHT, "difficulty": 1.0,
                      "networkhashps": 123.0}
        elif method == "getnetworkinfo":
            result = {"subversion": "/Mock:1.0/", "connections": 1}
        payload = {"result": result, "error": None, "id": req.get("id")}
        data = json.dumps(payload).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: true
  api_port: {api_port}
  api_bind_address: 127.0.0.1
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_failover
    enabled: true
    coinbase_script_hex: "76a914000000000000000000000000000000000000000088ac"
    stratum:
      port: {port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 8
      job_rebroadcast: 2s
    nodes:
      - id: primary
        host: 127.0.0.1
        port: {dead_port}
        user: u
        password: p
        priority: 0
      - id: backup
        host: 127.0.0.1
        port: {rpc_port}
        user: u
        password: p
        priority: 1
"""


def main():
    if len(sys.argv) != 2:
        print("usage: failover_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    workdir = tempfile.mkdtemp(prefix="spiral-failover-")
    rpc_port = free_port()
    dead_port = free_port()  # nothing listens here
    api_port = free_port()
    stratum_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", rpc_port), MockNode)
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    cfg = os.path.join(workdir, "pool.yaml")
    with open(cfg, "w") as f:
        f.write(CONFIG.format(api_port=api_port, port=stratum_port,
                              rpc_port=rpc_port, dead_port=dead_port))
    logpath = os.path.join(workdir, "pool.log")
    logf = open(logpath, "wb")
    proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)
    try:
        deadline = time.time() + 20
        sock = None
        while time.time() < deadline:
            try:
                sock = socket.create_connection(("127.0.0.1", stratum_port),
                                                timeout=1)
                break
            except OSError:
                if proc.poll() is not None:
                    raise RuntimeError("server exited early")
                time.sleep(0.1)
        check(sock is not None, "stratum listener started through the backup node")
        if sock is not None:
            sock.settimeout(20)
            sock.sendall(b'{"id":1,"method":"mining.subscribe","params":["f/1"]}\n')
            buf = b""
            got_notify = False
            end = time.time() + 20
            while time.time() < end and not got_notify:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    try:
                        msg = json.loads(line)
                    except json.JSONDecodeError:
                        continue
                    if msg.get("method") == "mining.notify":
                        got_notify = True
            check(got_notify, "job delivered from the backup node")
            sock.close()

        with urllib.request.urlopen(
                f"http://127.0.0.1:{api_port}/metrics", timeout=5) as resp:
            metrics = resp.read().decode()
        check('sp_node_active{pool="xec_failover",node="backup"} 1' in metrics,
              "/metrics reports the backup node active")
        check('sp_node_up{pool="xec_failover",node="primary"} 0' in metrics,
              "/metrics reports the primary node down")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()
        mock.shutdown()

    log = open(logpath, "rb").read().decode("utf-8", "replace")
    check("node failover" in log, "failover is logged")
    print(f"\nfailover test: {failures} failure(s), workdir: {workdir}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
