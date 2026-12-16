#!/usr/bin/env python3
"""TLS read/write overlap stress.

Every connection subscribes and authorizes, then keeps writing short request
lines while the pool broadcasts mining.notify to it. The session thread calls
SSL_read on the same SSL object the broadcaster calls SSL_write on: this is
the workload that exposes the unsynchronised OpenSSL object use.

usage: tls_rw_overlap.py <server> [--seconds S] [--conns N]
"""

import argparse
import json
import os
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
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
    pool_id: xec_tlsrw
    enabled: true
    stratum:
      port_tls: {tls_port}
      ioThreads: 4
      tls:
        cert_file: {cert}
        key_file: {key}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 4096
        maxConnectionsPerIP: 4096
        timeout: 60
      job_rebroadcast: 1s
      rate_limit: 100000
    test_template:
      job_id: job-tlsrw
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


def worker(port, stop, ctx):
    while not stop.is_set():
        try:
            raw = socket.create_connection(("127.0.0.1", port), timeout=5)
            sock = ctx.wrap_socket(raw, server_hostname="localhost")
            sock.settimeout(5)
            sock.sendall(b'{"id":1,"method":"mining.subscribe","params":["tlsrw"]}\n')
            sock.sendall(b'{"id":2,"method":"mining.authorize","params":["tlsrw.rig","x"]}\n')
            sock.setblocking(False)
            rx = b""
            i = 0
            while not stop.is_set():
                i += 1
                try:
                    sock.sendall(
                        ('{"id":%d,"method":"mining.extranonce.subscribe",'
                         '"params":[]}\n' % i).encode())
                except (OSError, ssl.SSLError):
                    break
                try:
                    chunk = sock.recv(65536)
                    if not chunk:
                        break
                    rx += chunk
                    while b"\n" in rx:
                        _, rx = rx.split(b"\n", 1)
                except BlockingIOError:
                    pass
                except (OSError, ssl.SSLError):
                    break
                time.sleep(0.002)
            sock.close()
        except (OSError, ssl.SSLError):
            time.sleep(0.05)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("server")
    ap.add_argument("--seconds", type=float, default=15)
    ap.add_argument("--conns", type=int, default=8)
    args = ap.parse_args()
    server = os.path.abspath(args.server)
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-tlsrw-")
    cert = os.path.join(workdir, "cert.pem")
    key = os.path.join(workdir, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1",
                    "-subj", "/CN=localhost"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    tls_port = free_port()
    cfg = os.path.join(workdir, "pool.yaml")
    logpath = os.path.join(workdir, "pool.log")
    with open(cfg, "w") as f:
        f.write(CONFIG.format(tls_port=tls_port, cert=cert, key=key,
                              cb1=CB1, cb2=CB2))
    logf = open(logpath, "wb")
    proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    stop = threading.Event()
    threads = [threading.Thread(target=worker, args=(tls_port, stop, ctx))
               for _ in range(args.conns)]
    try:
        time.sleep(1.0)
        for t in threads:
            t.start()
        time.sleep(args.seconds)
        stop.set()
        for t in threads:
            t.join(timeout=5)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()
    log = open(logpath, "rb").read().decode("utf-8", "replace")
    bad = ("AddressSanitizer" in log or "ThreadSanitizer" in log or
           "TLS-RACE" in log)
    overlaps = log.count("TLS-RACE")
    print(f"TLS-RACE overlap observations: {overlaps}")
    if bad:
        print("FAIL: sanitizer/race marker in log")
        for line in log.splitlines():
            if ("ERROR:" in line or "SUMMARY:" in line or "TLS-RACE" in line or
                    "READ of size" in line):
                print("  " + line)
        print(f"log: {logpath}")
        return 1
    print(f"PASS: no report, log: {logpath}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
