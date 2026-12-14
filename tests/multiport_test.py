#!/usr/bin/env python3
"""Multi-coin / multi-port smoke test: two coins, two stratum ports, isolated jobs."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import time

failures = 0


def check(cond, what):
    global failures
    if cond:
        print(f"PASS {what}")
    else:
        print(f"FAIL {what}")
        failures += 1


CB1 = ("0100000001000000000000000000000000000000000000000000000000000000"
       "0000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c")
CB2 = ("ffffffff01e8030000000000001976a91400000000000000000000000000000000"
       "000000000088ac00000000")
BRANCH = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def coin_block(symbol, pool_id, port, job_id):
    return f"""\
  - symbol: {symbol}
    pool_id: {pool_id}
    enabled: true
    stratum:
      port: {port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 8
    test_template:
      job_id: {job_id}
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{CB1}"
      coinb2: "{CB2}"
      merkle:
        - "{BRANCH}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
"""


def read_until(sock, buf, pred, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            msg = json.loads(line)
            if pred(msg):
                return msg, buf
        chunk = sock.recv(4096)
        if not chunk:
            raise EOFError
        buf += chunk
    raise TimeoutError


def subscribe(port):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    s.sendall(json.dumps({"id": 1, "method": "mining.subscribe",
                          "params": ["multi-test/1.0"]}).encode() + b"\n")
    buf = b""
    sub, buf = read_until(s, buf, lambda m: m.get("id") == 1)
    notify, buf = read_until(s, buf, lambda m: m.get("method") == "mining.notify")
    s.sendall(json.dumps({"id": 2, "method": "mining.authorize",
                          "params": ["multi.rig", "x"]}).encode() + b"\n")
    auth, buf = read_until(s, buf, lambda m: m.get("id") == 2)
    return s, sub, notify, auth


def main():
    if len(sys.argv) != 2:
        print("usage: multiport_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    port_a = free_port()
    port_b = free_port()
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-multi-")
    cfg_path = os.path.join(workdir, "pool.yaml")
    log_path = os.path.join(workdir, "pool.log")
    with open(cfg_path, "w") as f:
        f.write("version: 1\n"
                "global:\n"
                "  log_level: info\n"
                "  api_enabled: false\n"
                "database:\n"
                "  enabled: false\n"
                "coins:\n")
        f.write(coin_block("XEC", "xec_multi", port_a, "job-xec"))
        f.write(coin_block("DGB", "dgb_multi", port_b, "job-dgb"))
    logf = open(log_path, "wb")
    proc = subprocess.Popen([server, "-config", cfg_path], stdout=logf, stderr=logf)
    try:
        deadline = time.time() + 10
        for port in (port_a, port_b):
            while time.time() < deadline:
                try:
                    probe = socket.create_connection(("127.0.0.1", port), timeout=0.5)
                    probe.close()
                    break
                except OSError:
                    if proc.poll() is not None:
                        raise RuntimeError("server exited early")
                    time.sleep(0.1)
        sa, sub_a, notify_a, auth_a = subscribe(port_a)
        sb, sub_b, notify_b, auth_b = subscribe(port_b)
        check(sub_a["result"][1] != sub_b["result"][1],
              "extranonce1 differs between sessions")
        check(notify_a["params"][0] == "job-xec", "port A serves XEC job")
        check(notify_b["params"][0] == "job-dgb", "port B serves DGB job")
        check(notify_a["params"][2] == CB1 and notify_b["params"][2] == CB1,
              "both ports serve their template")
        check(auth_a.get("result") is True and auth_b.get("result") is True,
              "authorize works on both ports")
        sa.close()
        sb.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()
    print(f"\nmultiport test: {failures} failure(s), log: {log_path}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
