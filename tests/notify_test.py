#!/usr/bin/env python3
"""systemd notification: READY=1 and WATCHDOG=1 must reach $NOTIFY_SOCKET
(WatchdogSec=30 in units/spiral-pool-c@.service depends on it)."""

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

CONFIG = """\
version: 1
global:
  log_level: info
  api_enabled: true
  api_port: {api_port}
  api_bind_address: "127.0.0.1"
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_notify
    enabled: true
    stratum:
      port: {port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
    test_template:
      job_id: job-notify
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
"""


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


def main():
    if len(sys.argv) != 2:
        print("usage: notify_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    workdir = tempfile.mkdtemp(prefix="spiral-notify-")
    notify_path = os.path.join(workdir, "notify.sock")
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    sock.bind(notify_path)
    sock.settimeout(20)

    cfg = os.path.join(workdir, "pool.yaml")
    with open(cfg, "w") as f:
        f.write(CONFIG.format(api_port=free_port(), port=free_port(), cb1=CB1,
                              cb2=CB2))
    logpath = os.path.join(workdir, "pool.log")
    logf = open(logpath, "wb")
    env = os.environ.copy()
    env["NOTIFY_SOCKET"] = notify_path
    proc = subprocess.Popen([server, "-config", cfg], env=env, stdout=logf,
                            stderr=logf)
    msgs = []
    try:
        end = time.time() + 20
        while time.time() < end:
            try:
                data, _ = sock.recvfrom(4096)
            except socket.timeout:
                break
            text = data.decode("utf-8", "replace")
            msgs.extend(text.splitlines())
            if any(m.startswith("READY=1") for m in msgs) and any(
                    m.startswith("WATCHDOG=1") for m in msgs):
                break
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()
        sock.close()

    check(any(m.startswith("READY=1") for m in msgs), "READY=1 sent to systemd")
    check(any(m.startswith("WATCHDOG=1") for m in msgs),
          "WATCHDOG=1 sent to systemd")
    print(f"\nnotify test: {failures} failure(s), workdir: {workdir}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
