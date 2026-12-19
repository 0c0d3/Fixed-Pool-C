#!/usr/bin/env python3
"""Concurrency stress for TSan (SPC-01/04/05/08): connect/subscribe/drop while
jobs are rebroadcast every second, with a few long-lived readers."""

import json
import os
import socket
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
  log_level: debug
  api_enabled: false
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_tsan
    enabled: true
    stratum:
      port: {port}
      ioThreads: 4
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 512
        maxConnectionsPerIP: 512
      banning:
        enabled: true
        banDuration: 1s
        invalidSharesThreshold: 2
      job_rebroadcast: 1s
    test_template:
      job_id: job-tsan
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
{nodes}
"""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def main():
    if len(sys.argv) not in (2, 3):
        print("usage: tsan_stress.py <path-to-spiral-pool-tsan> [zmq_pub]",
              file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    zmq_pub = os.path.abspath(sys.argv[2]) if len(sys.argv) == 3 else None
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-tsan-")
    cfg = os.path.join(workdir, "pool.yaml")
    logpath = os.path.join(workdir, "pool.log")
    port = free_port()
    nodes = ""
    pub_proc = None
    if zmq_pub:
        zmq_port = free_port()
        nodes = (
            "    nodes:\n"
            "      - id: zmqnode\n"
            "        host: 127.0.0.1\n"
            "        port: 18443\n"
            "        user: u\n"
            "        password: p\n"
            "        zmq:\n"
            "          enabled: true\n"
            f"          endpoint: \"tcp://127.0.0.1:{zmq_port}\"\n"
        )
        pub_proc = subprocess.Popen([zmq_pub, f"tcp://127.0.0.1:{zmq_port}", "1000"],
                                    stdout=subprocess.DEVNULL,
                                    stderr=subprocess.DEVNULL)
        time.sleep(0.5)
    with open(cfg, "w") as f:
        f.write(CONFIG.format(port=port, cb1=CB1, cb2=CB2, nodes=nodes))
    logf = open(logpath, "wb")
    proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)

    stop = threading.Event()

    def long_reader():
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=5)
            s.settimeout(5)
            s.sendall(json.dumps({"id": 1, "method": "mining.subscribe",
                                  "params": ["tsan/1.0"]}).encode() + b"\n")
            s.sendall(json.dumps({"id": 2, "method": "mining.authorize",
                                  "params": ["tsan.rig", "x"]}).encode() + b"\n")
            buf = b""
            while not stop.is_set():
                try:
                    chunk = s.recv(4096)
                except socket.timeout:
                    continue
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    _, buf = buf.split(b"\n", 1)
            s.close()
        except OSError:
            pass

    def churn():
        while not stop.is_set():
            try:
                s = socket.create_connection(("127.0.0.1", port), timeout=2)
                s.sendall(b'{"id":1,"method":"mining.subscribe","params":["churn"]}\n')
                s.sendall(b'{"id":2,"method":"mining.authorize","params":["w","x"]}\n')
                # Two malformed lines cross invalidSharesThreshold, so the ban
                # ring is written while other threads read it on accept.
                s.sendall(b'not json\n')
                s.sendall(b'also not json\n')
                time.sleep(0.01)
                s.close()
            except OSError:
                time.sleep(0.05)

    readers = [threading.Thread(target=long_reader, daemon=True) for _ in range(4)]
    churners = [threading.Thread(target=churn, daemon=True) for _ in range(4)]
    for t in readers + churners:
        t.start()
    time.sleep(8)
    stop.set()
    for t in readers + churners:
        t.join(timeout=5)
    proc.terminate()
    try:
        rc = proc.wait(timeout=15)
    except subprocess.TimeoutExpired:
        proc.kill()
        rc = proc.wait()
    if pub_proc is not None:
        pub_proc.terminate()
        try:
            pub_proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pub_proc.kill()
            pub_proc.wait()
    logf.close()

    log = open(logpath, "rb").read().decode("utf-8", "replace")
    races = log.count("WARNING: ThreadSanitizer")
    if races:
        print(f"FAIL tsan: {races} race report(s)")
        for line in log.splitlines():
            if "ThreadSanitizer" in line or "data race" in line:
                print("  " + line)
        return 1
    print(f"PASS tsan: no race reports (server exit {rc}), log: {logpath}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
