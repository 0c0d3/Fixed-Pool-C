#!/usr/bin/env python3
"""TLS stratum listener test: self-signed cert, Stratum handshake over TLS."""

import json
import os
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import time

failures = 0

CB1 = ("0100000001000000000000000000000000000000000000000000000000000000"
       "0000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c")
CB2 = ("ffffffff01e8030000000000001976a91400000000000000000000000000000000"
       "000000000088ac00000000")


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


CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: false
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_tls
    enabled: true
    stratum:
      port_tls: {port}
      tls:
        cert_file: {cert}
        key_file: {key}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 8
    test_template:
      job_id: job-tls
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
"""


def main():
    if len(sys.argv) != 2:
        print("usage: tls_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    if shutil.which("openssl") is None:
        print("SKIP tls test: openssl CLI not found")
        return 0
    server = os.path.abspath(sys.argv[1])
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-tls-")
    cert = os.path.join(workdir, "cert.pem")
    key = os.path.join(workdir, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1",
                    "-subj", "/CN=localhost"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    port = free_port()
    cfg_path = os.path.join(workdir, "pool.yaml")
    log_path = os.path.join(workdir, "pool.log")
    with open(cfg_path, "w") as f:
        f.write(CONFIG.format(port=port, cert=cert, key=key, cb1=CB1, cb2=CB2))
    logf = open(log_path, "wb")
    proc = subprocess.Popen([server, "-config", cfg_path], stdout=logf, stderr=logf)
    try:
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                probe = socket.create_connection(("127.0.0.1", port), timeout=0.5)
                probe.close()
                break
            except OSError:
                if proc.poll() is not None:
                    raise RuntimeError("server exited early")
                time.sleep(0.1)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        raw = socket.create_connection(("127.0.0.1", port), timeout=10)
        sock = ctx.wrap_socket(raw, server_hostname="localhost")
        check(sock.version() in ("TLSv1.2", "TLSv1.3"), f"TLS negotiated ({sock.version()})")
        sock.sendall(json.dumps({"id": 1, "method": "mining.subscribe",
                                 "params": ["tls-test/1.0"]}).encode() + b"\n")
        buf = b""
        msgs = []
        end = time.time() + 10
        while time.time() < end and len(msgs) < 3:
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                msgs.append(json.loads(line))
            if len(msgs) >= 3:
                break
            chunk = sock.recv(4096)
            if not chunk:
                break
            buf += chunk
        check(len(msgs) >= 3, "subscribe response + set_difficulty + notify over TLS")
        if len(msgs) >= 3:
            check(msgs[0].get("id") == 1 and msgs[0].get("error") is None,
                  "subscribe response over TLS")
            check(msgs[1].get("method") == "mining.set_difficulty",
                  "set_difficulty over TLS")
            check(msgs[2].get("method") == "mining.notify", "notify over TLS")
        sock.sendall(json.dumps({"id": 2, "method": "mining.authorize",
                                 "params": ["tls.rig", "x"]}).encode() + b"\n")
        while b"\n" not in buf:
            buf += sock.recv(4096)
        auth = json.loads(buf.split(b"\n", 1)[0])
        check(auth.get("id") == 2 and auth.get("result") is True,
              "authorize over TLS")
        sock.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()
    print(f"\ntls test: {failures} failure(s), log: {log_path}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
