#!/usr/bin/env python3
"""Targeted reproducer for the listener use-after-free (AG-02).

The listener hands the accepted fd to a detached session thread and only
afterwards logs `s->ip`. The session thread can already have unlinked and
freed the session (the last reference) when the listener dereferences it.

A TLS or SV2 connection that is closed immediately makes the handshake fail
instantly, so the session thread reaches session_unlink_and_release while the
listener is still between pthread_create() and the log line. Run it against
the ASan build: the log then contains a heap-use-after-free report.
"""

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
  log_level: debug
  api_enabled: false
  stratum_v2_key_dir: {keydir}
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_uaf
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
      connection:
        maxConnections: 4096
        maxConnectionsPerIP: 4096
    test_template:
      job_id: job-uaf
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


def hammer(port, tls, stop, attempts):
    ctx = None
    if tls:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
    while not stop.is_set():
        try:
            raw = socket.create_connection(("127.0.0.1", port), timeout=1)
            raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            if tls:
                try:
                    ctx.wrap_socket(raw, server_hostname="localhost")
                except (OSError, ssl.SSLError):
                    pass
            raw.close()
            with attempts_lock:
                attempts[0] += 1
        except OSError:
            time.sleep(0.01)


attempts_lock = threading.Lock()


def main():
    if len(sys.argv) < 2:
        print("usage: asan_uaf_listener.py <path-to-spiral-pool-asan> [seconds]",
              file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 10.0
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-uaf-")
    cert = os.path.join(workdir, "cert.pem")
    key = os.path.join(workdir, "key.pem")
    keydir = os.path.join(workdir, "keys")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1",
                    "-subj", "/CN=localhost"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    v1_port, tls_port, v2_port = free_port(), free_port(), free_port()
    cfg_path = os.path.join(workdir, "pool.yaml")
    log_path = os.path.join(workdir, "pool.log")
    with open(cfg_path, "w") as f:
        f.write(CONFIG.format(keydir=keydir, v1_port=v1_port,
                              tls_port=tls_port, v2_port=v2_port,
                              io_threads=4, cert=cert, key=key,
                              cb1=CB1, cb2=CB2))
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0:abort_on_error=0:halt_on_error=0"
    env["UBSAN_OPTIONS"] = "halt_on_error=0:print_stacktrace=1"
    logf = open(log_path, "wb")
    proc = subprocess.Popen([server, "-config", cfg_path], stdout=logf,
                            stderr=logf, env=env)
    stop = threading.Event()
    attempts = [0]
    threads = []
    try:
        time.sleep(1.0)
        for _ in range(6):
            threads.append(threading.Thread(target=hammer,
                                            args=(tls_port, True, stop, attempts),
                                            daemon=True))
        for _ in range(6):
            threads.append(threading.Thread(target=hammer,
                                            args=(v2_port, False, stop, attempts),
                                            daemon=True))
        for t in threads:
            t.start()
        time.sleep(seconds)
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
    log = open(log_path, "rb").read().decode("utf-8", "replace")
    bad = ("heap-use-after-free" in log or "AddressSanitizer" in log or
           "ThreadSanitizer" in log)
    print(f"connections attempted: {attempts[0]}")
    if bad:
        print("FAIL: sanitizer report in log")
        for line in log.splitlines():
            if ("ERROR:" in line or "SUMMARY:" in line or
                    "READ of size" in line or "#0 " in line or "#1 " in line):
                print("  " + line)
        print(f"log: {log_path}")
        return 1
    print(f"PASS: no sanitizer report ({attempts[0]} connections), log: {log_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
