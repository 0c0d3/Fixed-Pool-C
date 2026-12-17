#!/usr/bin/env python3
"""Regression: one TLS record larger than the pool's 4 KiB read buffer.

OpenSSL's SSL_read() returns at most the caller's buffer size and keeps the
rest of the decrypted record buffered inside the SSL object. If the session
loop only reads after a new socket edge (epoll/poll), the buffered bytes are
never processed: the second request in the same record gets no response
until the slowloris deadline closes the connection.

The client sends mining.subscribe (with a 5 KB user agent) followed by
mining.authorize in a single write (one TLS record > 4096 bytes) and waits
for the authorize response.

usage: tls_pending_test.py <path-to-spiral-pool>
"""
import json
import os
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
  log_level: warn
  api_enabled: false
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_tlspending
    enabled: true
    stratum:
      port_tls: {tls_port}
      tls:
        cert_file: {cert}
        key_file: {key}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 64
        maxConnectionsPerIP: 64
      job_rebroadcast: 60s
    test_template:
      job_id: job-tlspending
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


def main():
    if len(sys.argv) != 2:
        print("usage: tls_pending_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-tlspending-")
    cert = os.path.join(workdir, "cert.pem")
    key = os.path.join(workdir, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1",
                    "-subj", "/CN=localhost"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    port = free_port()
    cfg = os.path.join(workdir, "pool.yaml")
    with open(cfg, "w") as f:
        f.write(CONFIG.format(tls_port=port, cert=cert, key=key, cb1=CB1, cb2=CB2))
    proc = subprocess.Popen([server, "-config", cfg],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ok = False
    try:
        time.sleep(1.0)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        raw = socket.create_connection(("127.0.0.1", port), timeout=5)
        sock = ctx.wrap_socket(raw, server_hostname="localhost")
        sock.settimeout(5)
        req = (json.dumps({"id": 1, "method": "mining.subscribe",
                           "params": ["u" * 5000]}) + "\n" +
               json.dumps({"id": 2, "method": "mining.authorize",
                           "params": ["w.1", "x"]}) + "\n")
        sock.sendall(req.encode())
        buf = b""
        deadline = time.time() + 8.0
        while time.time() < deadline and b'"id":2' not in buf:
            try:
                chunk = sock.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                break
            buf += chunk
        ok = b'"id":2' in buf and b'"result":true' in buf.replace(b" ", b"")
        print(("PASS" if ok else "FAIL") +
              f": second request of a >4 KiB TLS record answered={ok}")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
