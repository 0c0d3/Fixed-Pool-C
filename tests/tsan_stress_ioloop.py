#!/usr/bin/env python3
"""Concurrency stress for TSan with several epoll loop threads (ioThreads>1),
TLS and SV2 thread-per-connection paths, vardiff retargets and job
rebroadcasts.

Unlike tests/tsan_stress.py this forces ioThreads > 1 (SO_REUSEPORT loops),
mixes valid and garbage TLS/SV2 handshakes, keeps long-lived subscribers that
receive broadcasts, and optionally runs the real load generator against the
pool so accepted shares hit vardiff, the session lock and the writer path.

usage: tsan_stress_ioloop.py <spiral-pool-tsan> [--io-threads N] [--seconds S]
                             [--loadgen PATH] [--api] [--no-banning]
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
import urllib.request

CB1 = ("0100000001000000000000000000000000000000000000000000000000000000"
       "0000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c")
CB2 = ("ffffffff01e8030000000000001976a91400000000000000000000000000000000"
       "000000000088ac00000000")

CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: {api_enabled}
  api_port: {api_port}
  api_bind_address: 127.0.0.1
  stratum_v2_key_dir: {keydir}
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_ioloop
    enabled: true
    stratum:
      port: {v1_port}
      port_tls: {tls_port}
      port_v2: {v2_port}
      ioThreads: {io_threads}
      tls:
        cert_file: {cert}
        key_file: {key}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
        varDiff:
          enabled: true
          minDiff: 0.000000001
          maxDiff: 1000
          targetTime: 2
          retargetTime: 2
      connection:
        maxConnections: 4096
        maxConnectionsPerIP: 4096
        timeout: 60
      banning:
        enabled: {banning}
        banDuration: 1s
        invalidSharesThreshold: 2
      job_rebroadcast: 1s
      rate_limit: 1000
    test_template:
      job_id: job-ioloop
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


def v1_churn(port, stop):
    while not stop.is_set():
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=2)
            s.settimeout(2)
            s.sendall(b'{"id":1,"method":"mining.subscribe","params":["churn"]}\n')
            s.sendall(b'{"id":2,"method":"mining.authorize","params":["w","x"]}\n')
            s.sendall(b'{"id":3,"method":"mining.configure",'
                      b'"params":[["version-rolling"],{"version-rolling.mask":"1fffe000"}]}\n')
            s.sendall(b'{"id":4,"method":"mining.suggest_difficulty","params":[64]}\n')
            s.sendall(b'{"id":5,"method":"mining.submit",'
                      b'"params":["w","job","0000000000000000","65b00000","00000001"]}\n')
            s.sendall(b'not json at all\n')
            s.sendall(b'also not json\n')
            s.sendall(b'{"id":6,"method":"mining.subscribe"}\n')
            time.sleep(0.01)
            s.close()
        except OSError:
            time.sleep(0.02)


def v1_partial(port, stop):
    """Slowloris-style half lines and oversized lines."""
    while not stop.is_set():
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=2)
            s.sendall(b'{"id":1,"method":"mining.subscribe","params":[')
            time.sleep(0.05)
            s.sendall(b'"x"]}\n' + b'{"id":2,"method":"mining.subscribe","params":["y"]}\n')
            s.sendall(b'a' * 20000)
            time.sleep(0.02)
            s.close()
        except OSError:
            time.sleep(0.02)


def tls_churn(port, stop, valid):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    while not stop.is_set():
        try:
            raw = socket.create_connection(("127.0.0.1", port), timeout=2)
            if not valid:
                raw.sendall(b"\x16\x03\x01\x00\x40garbage-garbage-garbage")
                raw.close()
                continue
            sock = ctx.wrap_socket(raw, server_hostname="localhost")
            sock.sendall(b'{"id":1,"method":"mining.subscribe","params":["tls"]}\n')
            sock.sendall(b'{"id":2,"method":"mining.authorize","params":["tls.rig","x"]}\n')
            time.sleep(0.05)
            sock.close()
        except (OSError, ssl.SSLError):
            time.sleep(0.02)


API_PATHS = ["/api/stats", "/api/pools", "/api/users", "/api/blocks",
             "/api/pool", "/api/pools/xec_ioloop", "/api/pools/xec_ioloop/stats",
             "/api/pools/xec_ioloop/connections", "/api/pools/xec_ioloop/blocks",
             "/health"]


def api_hammer(port, stop):
    while not stop.is_set():
        for path in API_PATHS:
            try:
                with urllib.request.urlopen(
                        f"http://127.0.0.1:{port}{path}", timeout=5) as r:
                    r.read()
            except OSError:
                time.sleep(0.02)


def sv2_garbage(port, stop):
    while not stop.is_set():
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=2)
            s.sendall(b"\x00" * 64)
            s.close()
        except OSError:
            time.sleep(0.02)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("server")
    ap.add_argument("--io-threads", type=int, default=4)
    ap.add_argument("--seconds", type=float, default=15)
    ap.add_argument("--loadgen", default=None)
    ap.add_argument("--no-banning", action="store_true")
    ap.add_argument("--api", action="store_true")
    args = ap.parse_args()
    server = os.path.abspath(args.server)
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-ioloop-")
    cert = os.path.join(workdir, "cert.pem")
    key = os.path.join(workdir, "key.pem")
    keydir = os.path.join(workdir, "keys")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1",
                    "-subj", "/CN=localhost"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    v1_port, tls_port, v2_port = free_port(), free_port(), free_port()
    api_port = free_port()
    cfg = os.path.join(workdir, "pool.yaml")
    logpath = os.path.join(workdir, "pool.log")
    with open(cfg, "w") as f:
        f.write(CONFIG.format(keydir=keydir, v1_port=v1_port,
                              tls_port=tls_port, v2_port=v2_port,
                              io_threads=args.io_threads, cert=cert, key=key,
                              cb1=CB1, cb2=CB2,
                              api_enabled="true" if args.api else "false",
                              api_port=api_port,
                              banning="false" if args.no_banning else "true"))
    logf = open(logpath, "wb")
    proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)
    stop = threading.Event()
    workers = []
    load = None
    try:
        time.sleep(1.0)
        for _ in range(4):
            workers.append(threading.Thread(target=v1_churn, args=(v1_port, stop)))
        workers.append(threading.Thread(target=v1_partial, args=(v1_port, stop)))
        for _ in range(3):
            workers.append(threading.Thread(target=tls_churn, args=(tls_port, stop, True)))
        for _ in range(3):
            workers.append(threading.Thread(target=tls_churn, args=(tls_port, stop, False)))
        for _ in range(3):
            workers.append(threading.Thread(target=sv2_garbage, args=(v2_port, stop)))
        if args.api:
            for _ in range(3):
                workers.append(threading.Thread(target=api_hammer, args=(api_port, stop)))
        if args.loadgen:
            load = subprocess.Popen([os.path.abspath(args.loadgen),
                                     "--port", str(v1_port), "--conns", "8",
                                     "--rate", "40", "--duration",
                                     str(int(args.seconds)), "--warmup", "1"],
                                    stdout=subprocess.DEVNULL,
                                    stderr=subprocess.DEVNULL)
        for t in workers:
            t.start()
        time.sleep(args.seconds)
        stop.set()
        for t in workers:
            t.join(timeout=5)
        if load is not None:
            try:
                load.wait(timeout=30)
            except subprocess.TimeoutExpired:
                load.kill()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()
    log = open(logpath, "rb").read().decode("utf-8", "replace")
    races = log.count("WARNING: ThreadSanitizer")
    deadlocks = log.count("WARNING: ThreadSanitizer: lock-order-inversion")
    if races:
        print(f"FAIL tsan: {races} report(s) ({deadlocks} lock-order-inversion)")
        shown = 0
        for line in log.splitlines():
            if "ThreadSanitizer" in line or "data race" in line:
                print("  " + line)
                shown += 1
                if shown > 40:
                    break
        print(f"log: {logpath}")
        return 1
    print(f"PASS tsan ioThreads={args.io_threads}: no reports, log: {logpath}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
