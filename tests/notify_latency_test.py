#!/usr/bin/env python3
"""Measure mining.notify delivery skew across plain and TLS sessions.

Starts the pool with a static template (test mode), connects N plain and M
TLS Stratum V1 clients, and timestamps every mining.notify on arrival. All
clients live in one process, so arrival times are directly comparable: the
skew per job is max(arrival) - min(arrival) across sessions. A TLS session
whose writer thread is not woken shows skew in the hundreds of milliseconds;
with the per-session wakeup fd it stays in the millisecond range.

Usage: notify_latency_test.py <path-to-spiral-pool> [plain] [tls] [seconds]
"""

import json
import os
import select
import socket
import ssl
import subprocess
import sys
import tempfile
import time

CB1 = ("0100000001000000000000000000000000000000000000000000000000000000"
       "0000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c")
CB2 = ("ffffffff01e8030000000000001976a91400000000000000000000000000000000"
       "000000000088ac00000000")

CONFIG = """\
version: 1
global:
  log_level: info
  api_enabled: false
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_notify
    enabled: true
    stratum:
      port: {port}
      port_tls: {tls_port}
      tls:
        cert_file: {cert}
        key_file: {key}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 1024
        maxConnectionsPerIP: 1024
      job_rebroadcast: 2s
      banning:
        enabled: false
    test_template:
      job_id: job-notify
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
"""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Client:
    def __init__(self, sock, kind, idx):
        self.sock = sock
        self.kind = kind
        self.idx = idx
        self.buf = b""
        self.notifies = []  # (job id, monotonic time)

    def send(self, obj):
        self.sock.sendall(json.dumps(obj).encode() + b"\n")

    def on_readable(self):
        data = self.sock.recv(65536)
        if not data:
            return False
        self.buf += data
        while b"\n" in self.buf:
            line, self.buf = self.buf.split(b"\n", 1)
            if not line.strip():
                continue
            try:
                msg = json.loads(line)
            except json.JSONDecodeError:
                continue
            if msg.get("method") == "mining.notify":
                self.notifies.append((msg["params"][0], time.monotonic()))
        return True


def main():
    server = os.path.abspath(sys.argv[1])
    n_plain = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    n_tls = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    seconds = float(sys.argv[4]) if len(sys.argv) > 4 else 12.0
    workdir = tempfile.mkdtemp(prefix="notify-lat-")
    cert = os.path.join(workdir, "cert.pem")
    key = os.path.join(workdir, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1",
                    "-subj", "/CN=localhost"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    port, tls_port = free_port(), free_port()
    cfg = os.path.join(workdir, "pool.yaml")
    log = os.path.join(workdir, "pool.log")
    with open(cfg, "w") as f:
        f.write(CONFIG.format(port=port, tls_port=tls_port, cert=cert, key=key,
                              cb1=CB1, cb2=CB2))
    logf = open(log, "wb")
    proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)
    clients = []
    try:
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", port), timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.05)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        for i in range(n_plain):
            s = socket.create_connection(("127.0.0.1", port), timeout=5)
            clients.append(Client(s, "plain", i))
        for i in range(n_tls):
            raw = socket.create_connection(("127.0.0.1", tls_port), timeout=5)
            s = ctx.wrap_socket(raw, server_hostname="localhost")
            clients.append(Client(s, "tls", i))
        for c in clients:
            c.send({"id": 1, "method": "mining.subscribe", "params": ["nl/1.0"]})
            c.send({"id": 2, "method": "mining.authorize", "params": ["w", "x"]})
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            r, _, _ = select.select([c.sock for c in clients], [], [], 0.2)
            for sock in r:
                for c in clients:
                    if c.sock is sock:
                        c.on_readable()
    finally:
        proc.terminate()
        proc.wait(timeout=10)
        for c in clients:
            c.sock.close()
        logf.close()

    # Job ids repeat on rebroadcast: align by (job id, occurrence per client).
    by_occ = {}
    occ = {ci: {} for ci in range(len(clients))}
    for ci, c in enumerate(clients):
        for jid, t in c.notifies:
            n = occ[ci].get(jid, 0)
            occ[ci][jid] = n + 1
            by_occ.setdefault((jid, n), {})[ci] = t
    skews = []
    tls_delta = []
    for key, per in sorted(by_occ.items()):
        if len(per) < len(clients):
            continue
        times = list(per.values())
        skews.append(max(times) - min(times))
        plain = [t for ci, t in per.items() if clients[ci].kind == "plain"]
        tls = [t for ci, t in per.items() if clients[ci].kind == "tls"]
        if plain and tls:
            tls_delta.append(max(tls) - min(plain))
    skews.sort()
    tls_delta.sort()

    def fmt(v, q):
        if not v:
            return "n/a"
        return f"{v[min(len(v) - 1, int(len(v) * q))] * 1e6:.0f}us"

    print(f"clients: {n_plain} plain + {n_tls} tls, broadcasts measured: {len(skews)}")
    print(f"skew across all sessions  p50={fmt(skews, .5)} "
          f"p95={fmt(skews, .95)} max={fmt(skews, 1)}")
    print(f"tls vs plain delta        p50={fmt(tls_delta, .5)} "
          f"p95={fmt(tls_delta, .95)} max={fmt(tls_delta, 1)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
