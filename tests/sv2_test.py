#!/usr/bin/env python3
"""Stratum V2 end-to-end test: C server + C test client over a static job."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import time

failures = 0

CB1 = ("0100000001000000000000000000000000000000000000000000000000000000"
       "0000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c")
CB2 = ("ffffffff01e8030000000000001976a91400000000000000000000000000000000"
       "000000000088ac00000000")
BRANCH = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
WALLET = "D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z"
DGB_WALLET = "D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z"

CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: true
  api_port: {api_port}
  api_bind_address: 127.0.0.1
  stratum_v2_key_dir: {keydir}
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_sv2
    enabled: true
    stratum:
      port: {v1_port}
      port_v2: {v2_port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 16
      version_rolling:
        enabled: true
        mask: 536862720
    test_template:
      job_id: job-sv2
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
      merkle:
        - "{branch}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
{coin2}"""


def check(cond, what):
    global failures
    if cond:
        print(f"PASS {what}")
    else:
        print(f"FAIL {what}")
        failures += 1


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def main():
    if len(sys.argv) != 3:
        print("usage: sv2_test.py <path-to-spiral-pool> <path-to-sv2_client>",
              file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    client = os.path.abspath(sys.argv[2])
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-sv2-")
    keydir = os.path.join(workdir, "keys")
    cfg_path = os.path.join(workdir, "pool.yaml")
    log_path = os.path.join(workdir, "pool.log")
    v1_port = free_port()
    v2_port = free_port()
    v2_port2 = free_port()
    api_port = free_port()
    coin2 = f"""  - symbol: DGB
    pool_id: dgb_sv2
    enabled: true
    stratum:
      port: {free_port()}
      port_v2: {v2_port2}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 16
    test_template:
      job_id: job-sv2-dgb
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{CB1}"
      coinb2: "{CB2}"
      merkle:
        - "{BRANCH}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
"""
    with open(cfg_path, "w") as f:
        f.write(CONFIG.format(keydir=keydir, v1_port=v1_port, v2_port=v2_port,
                              api_port=api_port, cb1=CB1, cb2=CB2, branch=BRANCH,
                              coin2=coin2))
    logf = open(log_path, "wb")
    proc = subprocess.Popen([server, "-config", cfg_path], stdout=logf, stderr=logf)
    try:
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                p = socket.create_connection(("127.0.0.1", v2_port), timeout=0.3)
                p.close()
                break
            except OSError:
                if proc.poll() is not None:
                    raise RuntimeError("server exited early")
                time.sleep(0.1)
        else:
            raise RuntimeError("SV2 port did not listen")

        runs = [([], v2_port, WALLET, "standard XEC"),
                (["--nx3"], v2_port, WALLET, "standard XEC (NX act3)"),
                (["--extended"], v2_port, WALLET, "extended XEC"),
                (["--extended", "--nx3"], v2_port, WALLET, "extended XEC (NX act3)"),
                (["--nx3-xonly"], v2_port, WALLET, "standard XEC (NX act3 x-only)"),
                ([], v2_port2, DGB_WALLET, "standard DGB")]
        for mode, rport, identity, label in runs:
            res = subprocess.run([client, "--host", "127.0.0.1", "--port",
                                  str(rport), "--identity",
                                  f"{identity}.rig", *mode],
                                 capture_output=True, text=True, timeout=120)
            out = res.stdout + res.stderr
            print(f"--- sv2 client ({label}) ---")
            print(out.strip())
            check(res.returncode == 0 and "PASS share accepted" in out,
                  f"SV2 {label} channel share accepted")
        wrong = subprocess.run(
            [client, "--url", f"stratum2+tcp://127.0.0.1:{v2_port}/{'00' * 32}",
             "--identity", f"{WALLET}.rig"],
            capture_output=True, text=True, timeout=120)
        out = wrong.stdout + wrong.stderr
        print("--- sv2 client (wrong authority) ---")
        print(out.strip())
        check(wrong.returncode != 0 and "not signed by the authority key" in out,
              "SV2 client rejects a wrong authority pubkey")

        # Every accepted SV2 share must land in the stats ring exactly once.
        # The regression recorded it twice: once under the bare worker name and
        # once under the full identity, doubling the dashboard hashrate.
        import urllib.request
        with urllib.request.urlopen(f"http://127.0.0.1:{api_port}/api/users",
                                    timeout=5) as resp:
            users = json.loads(resp.read())
        entries = users.get("workers", [])
        bare = [w for w in entries if w.get("worker") == "rig"]
        full = [w for w in entries if str(w.get("worker", "")).endswith(".rig")]
        check(all(w.get("shares", 0) == 0 for w in bare),
              "no SV2 share is attributed to the bare worker name")
        check(any(w.get("shares", 0) > 0 for w in full),
              "SV2 shares are attributed to the full worker identity")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()

    log = open(log_path, "rb").read().decode("utf-8", "replace")
    check("sv2 channel opened" in log, "server log records channel open")
    check("sv2 share accepted" in log, "server log records accepted share")
    check("WARNING: ThreadSanitizer" not in log, "no ThreadSanitizer reports")
    key_ok = True
    for name in ("authority.key", "static.key"):
        path = os.path.join(keydir, name)
        if not os.path.isfile(path) or (os.stat(path).st_mode & 0o777) != 0o600:
            key_ok = False
    check(key_ok, "SV2 key files created with mode 0600")
    print(f"\nsv2 test: {failures} failure(s), log: {log_path}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
