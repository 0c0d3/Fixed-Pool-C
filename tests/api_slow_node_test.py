#!/usr/bin/env python3
"""Regression: one API request waiting on a slow node RPC must not stall the
whole HTTP API.

The fake node answers the two startup RPCs (getblockchaininfo,
getblocktemplate) immediately, then delays every further answer by 3 s.
While GET /api/stats is waiting on getmininginfo, GET /health must still be
answered promptly: with a single libmicrohttpd thread it is queued behind the
slow request and the 1.5 s client timeout expires.
"""

import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: true
  api_port: {api_port}
  api_bind_address: "127.0.0.1"
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_slow
    enabled: true
    coinbase_script_hex: "76a914000000000000000000000000000000000000000088ac"
    stratum:
      port: {port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
    nodes:
      - id: n1
        host: 127.0.0.1
        port: {rpc_port}
        user: u
        password: p
"""

failures = 0
SLOW_DELAY = 3.0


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


class FakeNode(threading.Thread):
    def __init__(self, port, answer_immediately):
        super().__init__(daemon=True)
        self.port = port
        self.answer_immediately = answer_immediately
        self.count = 0
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.slow_started = threading.Event()

    def run(self):
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", self.port))
        srv.listen(16)
        srv.settimeout(0.2)
        while not self.stop.is_set():
            try:
                c, _ = srv.accept()
            except socket.timeout:
                continue
            threading.Thread(target=self.handle, args=(c,), daemon=True).start()
        srv.close()

    def handle(self, c):
        try:
            buf = b""
            while b"\r\n\r\n" not in buf:
                d = c.recv(4096)
                if not d:
                    return
                buf += d
            head, _, rest = buf.partition(b"\r\n\r\n")
            clen = 0
            for line in head.split(b"\r\n"):
                if line.lower().startswith(b"content-length:"):
                    clen = int(line.split(b":")[1])
            while len(rest) < clen:
                d = c.recv(4096)
                if not d:
                    return
                rest += d
            with self.lock:
                self.count += 1
                n = self.count
            if n > self.answer_immediately:
                self.slow_started.set()
                time.sleep(SLOW_DELAY)
            body = json.dumps({"result": None,
                               "error": {"code": -1, "message": "mock"},
                               "id": "spiral-c"}).encode()
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                      b"Content-Length: " + str(len(body)).encode() +
                      b"\r\nConnection: close\r\n\r\n" + body)
        except OSError:
            pass
        finally:
            try:
                c.close()
            except OSError:
                pass


def http_get(url, timeout):
    t0 = time.time()
    try:
        with urllib.request.urlopen(url, timeout=timeout) as r:
            r.read()
            return time.time() - t0, r.status
    except urllib.error.HTTPError as e:
        try:
            e.read()
        except OSError:
            pass
        return time.time() - t0, e.code
    except OSError:
        return time.time() - t0, 0


def main():
    if len(sys.argv) != 2:
        print("usage: api_slow_node_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-slow-node-")
    rpc_port = free_port()
    api_port = free_port()
    node = FakeNode(rpc_port, answer_immediately=2)
    node.start()
    cfg = os.path.join(workdir, "pool.yaml")
    with open(cfg, "w") as f:
        f.write(CONFIG.format(api_port=api_port, port=free_port(), rpc_port=rpc_port))
    logpath = os.path.join(workdir, "pool.log")
    logf = open(logpath, "wb")
    proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)
    try:
        for _ in range(200):
            if node.count >= 2:
                break
            time.sleep(0.05)
        for _ in range(200):
            try:
                s = socket.create_connection(("127.0.0.1", api_port), timeout=0.2)
                s.close()
                break
            except OSError:
                time.sleep(0.05)
        base = f"http://127.0.0.1:{api_port}"
        elapsed, status = http_get(base + "/live", timeout=2)
        check(status == 200 and elapsed < 1.0,
              f"baseline /live answers 200 promptly ({elapsed:.2f}s)")
        elapsed, status = http_get(base + "/health", timeout=2)
        # Readiness may legitimately be 503 (the fake node never returns a
        # template); what matters here is that it answers without waiting.
        check(status in (200, 503) and elapsed < 1.0,
              f"baseline /health answers promptly ({elapsed:.2f}s, {status})")

        slow_result = {}

        def slow_request():
            slow_result["result"] = http_get(base + "/api/stats", timeout=30)

        slow = threading.Thread(target=slow_request, daemon=True)
        slow.start()
        check(node.slow_started.wait(timeout=10),
              "the node received the getmininginfo request and is delaying it")
        elapsed, status = http_get(base + "/health", timeout=1.5)
        check(status in (200, 503) and elapsed < 1.0,
              f"/health answered while /api/stats waits on the node ({elapsed:.2f}s)")
        slow.join(timeout=30)
        check(slow_result.get("result", (0, 0))[1] != 0,
              "/api/stats eventually completes")

        # Without a database the long windows must fall back to the 15m
        # estimate: present in the payload, equal, and never a crash.
        try:
            with urllib.request.urlopen(base + "/api/stats", timeout=10) as r:
                pool_obj = json.loads(r.read().decode()).get("pool", {})
            fetched = True
        except (OSError, ValueError) as exc:
            pool_obj = {}
            fetched = False
            check(False, f"/api/stats readable for the fallback check ({exc})")
        if fetched:
            check(all(k in pool_obj for k in
                      ("hashrate1hr", "hashrate6hr", "hashrate1d",
                       "hashrate7d")),
                  "long hashrate windows are present in /api/stats")
            check(all(pool_obj.get(k) == pool_obj.get("hashrate15m")
                      for k in ("hashrate1hr", "hashrate6hr", "hashrate1d",
                                "hashrate7d")),
                  "long windows fall back to the 15m estimate without a "
                  "database")
    finally:
        node.stop.set()
        proc.terminate()
        try:
            proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()

    print(f"\napi slow node test: {failures} failure(s), workdir: {workdir}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
