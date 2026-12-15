#!/usr/bin/env python3
"""Local SV2 interop reproduction on a parallel instance (no sudo).

Starts the C pool with a static template on free ports, derives the authority
token (base58check) and connects the C test client in both NX variants:
act2-only (the Spiral Go variant) and act3 (standard NX, SRI/Braiins style).
Saves the client output plus the server's per-message log lines as evidence.
"""

import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

failures = 0

CB1 = ("0100000001000000000000000000000000000000000000000000000000000000"
       "0000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c")
CB2 = ("ffffffff01e8030000000000001976a91400000000000000000000000000000000"
       "000000000088ac00000000")
BRANCH = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
WALLET = "D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z"

CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: false
  stratum_v2_key_dir: {keydir}
database:
  enabled: false
coins:
  - symbol: DGB
    pool_id: dgb_sv2_interop
    enabled: true
    stratum:
      port: {v1}
      port_v2: {v2}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 16
      version_rolling:
        enabled: true
        mask: 536862720
    test_template:
      job_id: job-sv2-interop
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
      merkle:
        - "{branch}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
"""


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


class FragmentingProxy:
    """TCP proxy that re-chunks client->server writes (server->client is
    forwarded as-is).

    A real network may split the 80-byte Noise act3 across segments. The SV2
    server must still detect it; stopping the probe at 48 bytes made a
    fragmented act3 look like "no act3" and killed the connection.
    """

    def __init__(self, target_port):
        self.target_port = target_port
        self.stop = False
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(8)
        self.port = self.sock.getsockname()[1]
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.thread.start()

    def _accept_loop(self):
        while not self.stop:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            try:
                upstream = socket.create_connection(("127.0.0.1", self.target_port))
            except OSError:
                conn.close()
                continue
            threading.Thread(target=self._pump, args=(conn, upstream, True),
                             daemon=True).start()
            threading.Thread(target=self._pump, args=(upstream, conn, False),
                             daemon=True).start()

    @staticmethod
    def _pump(src, dst, fragment):
        try:
            while True:
                data = src.recv(4096)
                if not data:
                    break
                if fragment:
                    # 48 bytes is exactly the old probe cutoff: the server
                    # must wait for the full 80-byte act3 instead of
                    # deciding on a partial read.
                    for i in range(0, len(data), 48):
                        dst.sendall(data[i:i + 48])
                        time.sleep(0.15)
                else:
                    dst.sendall(data)
        except OSError:
            pass
        finally:
            try:
                dst.shutdown(socket.SHUT_WR)
            except OSError:
                pass

    def close(self):
        self.stop = True
        try:
            self.sock.close()
        except OSError:
            pass


def main():
    if len(sys.argv) != 4:
        print("usage: sv2_interop_local_test.py <spiral-pool> <sv2_client> "
              "<sv2_pubkey>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    client = os.path.abspath(sys.argv[2])
    pubkey_tool = os.path.abspath(sys.argv[3])

    workdir = tempfile.mkdtemp(prefix="spiral-sv2-interop-")
    keydir = os.path.join(workdir, "keys")
    cfg = os.path.join(workdir, "pool.yaml")
    log_path = os.path.join(workdir, "pool.log")
    v1, v2 = free_port(), free_port()
    with open(cfg, "w") as f:
        f.write(CONFIG.format(keydir=keydir, v1=v1, v2=v2, cb1=CB1, cb2=CB2,
                              branch=BRANCH))
    logf = open(log_path, "wb")
    proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)
    evidence = []
    try:
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                p = socket.create_connection(("127.0.0.1", v2), timeout=0.3)
                p.close()
                break
            except OSError:
                if proc.poll() is not None:
                    raise RuntimeError("server exited early")
                time.sleep(0.1)
        else:
            raise RuntimeError("SV2 port did not listen")

        token = subprocess.check_output(
            [pubkey_tool, "--token", os.path.join(keydir, "authority.key")],
            text=True).strip()
        pub_hex = subprocess.check_output(
            [pubkey_tool, os.path.join(keydir, "authority.key")],
            text=True).strip()
        print(f"authority x-only: {pub_hex}")
        print(f"authority token : {token}")
        evidence.append(f"authority x-only: {pub_hex}")
        evidence.append(f"authority token : {token}")

        proxy = FragmentingProxy(v2)
        runs = [
            ([], "standard NX act2 (Spiral Go variant)", v2),
            (["--nx3"], "standard NX act3 (SRI/Braiins style)", v2),
            (["--extended", "--nx3"], "extended NX act3", v2),
            (["--nx3"], "standard NX act3 through a fragmenting proxy", proxy.port),
        ]
        try:
            for mode, label, port in runs:
                url = f"stratum2+tcp://127.0.0.1:{port}/{token}"
                res = subprocess.run([client, "--url", url, "--identity",
                                      f"{WALLET}.rig", *mode],
                                     capture_output=True, text=True, timeout=120)
                out = res.stdout + res.stderr
                print(f"--- {label} ---")
                print(out.strip())
                evidence.append(f"--- {label} ---\n{out.strip()}")
                check(res.returncode == 0 and "PASS share accepted" in out,
                      f"SV2 {label} share accepted")
        finally:
            proxy.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()

    log = open(log_path, "rb").read().decode("utf-8", "replace")
    interesting = [l for l in log.splitlines()
                   if re.search(r"sv2 (recv|send|setup|channel|share)", l)]
    check(any("sv2 recv type=0x00" in l for l in interesting),
          "server logged SetupConnection received")
    check(any("sv2 send type=0x01" in l for l in interesting),
          "server logged SetupConnection.Success sent")
    check(any("sv2 recv type=0x10" in l or "sv2 recv type=0x13" in l
              for l in interesting),
          "server logged channel open received")
    check(any("sv2 share accepted" in l for l in interesting),
          "server logged accepted shares")
    evidence.append("--- server log (sv2 lines) ---")
    evidence.extend(interesting[:80])

    evdir = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                         "evidence", "sv2-interop")
    os.makedirs(evdir, exist_ok=True)
    with open(os.path.join(evdir, "local.log"), "w") as f:
        f.write("\n".join(evidence) + "\n")
    print(f"\nsv2 interop local test: {failures} failure(s), "
          f"evidence: {evdir}/local.log")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
