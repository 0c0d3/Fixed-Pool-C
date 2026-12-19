#!/usr/bin/env python3
"""Measure job delivery latency to an idle Stratum V2 session.

A mock bitcoin-style RPC node serves getblocktemplate; the pool subscribes to
a hashblock ZMQ publisher. The C test client opens one SV2 channel and then
idles. For each round the harness changes the mock's previousblockhash and
publishes one hashblock; the pool refreshes the template and broadcasts, and
the client timestamps the NewMiningJob it receives. Both sides use
CLOCK_MONOTONIC, so the difference is an end-to-end delivery latency.

Before the SV2 wakeup fd this was bounded by the session's 1 s poll timeout
(mean ~500 ms, max ~1000 ms); the test asserts the new path is well below it.

    sv2_latency_test.py <pool> <sv2_client> <zmq_pub>
"""

import base64
import json
import os
import queue
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

WALLET = "D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z"
COINBASE_SCRIPT = "76a914" + "11" * 20 + "88ac"

STATE = {
    "prev": "00" * 31 + "02",
    "height": 1234,
    "ntime": int(time.time()),
}
STATE_LOCK = threading.Lock()
GBT_CALLS = []

POOL_CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: false
  stratum_v2_key_dir: {keydir}
database:
  enabled: false
coins:
  - symbol: DGB
    pool_id: dgb_latency
    enabled: true
    address: ""
    coinbase_text: "Spiral Pool"
    coinbase_script_hex: "{cbscript}"
    stratum:
      port: 0
      port_v2: {v2_port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 16
      job_rebroadcast: 3600s
    nodes:
      - id: mock
        host: 127.0.0.1
        port: {rpc_port}
        user: rpcuser
        password: rpcpass
        priority: 0
        zmq:
          enabled: true
          endpoint: "tcp://127.0.0.1:{zmq_port}"
"""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def wait_port(port, proc=None, timeout=15.0):
    end = time.time() + timeout
    while time.time() < end:
        if proc is not None and proc.poll() is not None:
            return False
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


class MockNode(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _auth_ok(self):
        auth = self.headers.get("Authorization", "")
        if not auth.startswith("Basic "):
            return False
        try:
            return base64.b64decode(auth[6:]).decode() == "rpcuser:rpcpass"
        except Exception:
            return False

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        try:
            req = json.loads(self.rfile.read(length))
        except json.JSONDecodeError:
            req = {}
        if not self._auth_ok():
            self.send_response(401)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        method = req.get("method")
        with STATE_LOCK:
            prev = STATE["prev"]
            height = STATE["height"]
            ntime = STATE["ntime"]
        if method == "getblocktemplate":
            GBT_CALLS.append(time.monotonic())
            result = {
                "version": 0x20000000,
                "previousblockhash": prev,
                "transactions": [],
                "coinbasevalue": 5000000000,
                "bits": "207fffff",
                "curtime": ntime,
                "height": height,
            }
        elif method == "getblockchaininfo":
            result = {"blocks": height, "chain": "test"}
        elif method == "getmininginfo":
            result = {"blocks": height, "difficulty": 1.0, "networkhashps": 1.0}
        elif method == "getnetworkinfo":
            result = {"subversion": "/Mock:1.0/", "connections": 1}
        elif method == "getblockhash":
            result = prev
        else:
            result = None
        data = json.dumps({"result": result, "error": None,
                           "id": req.get("id")}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def reader_thread(stream, q):
    for line in stream:
        q.put(line)
    q.put(None)


def get_line(q, timeout):
    try:
        return q.get(timeout=timeout)
    except queue.Empty:
        return None


def main():
    if len(sys.argv) != 4:
        print("usage: sv2_latency_test.py <pool> <sv2_client> <zmq_pub>",
              file=sys.stderr)
        return 2
    pool_bin = os.path.abspath(sys.argv[1])
    client_bin = os.path.abspath(sys.argv[2])
    pub_bin = os.path.abspath(sys.argv[3])
    workdir = tempfile.mkdtemp(prefix="spiral-sv2-latency-")
    cfg_path = os.path.join(workdir, "pool.yaml")
    log_path = os.path.join(workdir, "pool.log")
    keydir = os.path.join(workdir, "keys")
    v2_port = free_port()
    rpc_port = free_port()
    zmq_port = free_port()

    node = ThreadingHTTPServer(("127.0.0.1", rpc_port), MockNode)
    node.daemon_threads = True
    threading.Thread(target=node.serve_forever, daemon=True).start()

    pub = subprocess.Popen([pub_bin, f"tcp://127.0.0.1:{zmq_port}", "0"],
                           stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
    time.sleep(0.5)

    with open(cfg_path, "w") as f:
        f.write(POOL_CONFIG.format(keydir=keydir, cbscript=COINBASE_SCRIPT,
                                   v2_port=v2_port, rpc_port=rpc_port,
                                   zmq_port=zmq_port))
    logf = open(log_path, "wb")
    pool = subprocess.Popen([pool_bin, "-config", cfg_path], stdout=logf,
                            stderr=logf)
    client = None
    failures = 0
    try:
        if not wait_port(v2_port, pool):
            print("FAIL SV2 port did not listen")
            return 1
        client = subprocess.Popen(
            [client_bin, "--host", "127.0.0.1", "--port", str(v2_port),
             "--identity", f"{WALLET}.rig", "--idle", "30"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        q = queue.Queue()
        threading.Thread(target=reader_thread, args=(client.stdout, q),
                         daemon=True).start()
        deadline = time.time() + 15
        ready = False
        while time.time() < deadline:
            line = get_line(q, 1.0)
            if line is None:
                continue
            if "idle ready" in line:
                ready = True
                break
            if "incomplete" in line or "failed" in line:
                print(f"FAIL client setup: {line.strip()}")
                return 1
        if not ready:
            print("FAIL SV2 client did not reach idle")
            return 1

        # Drop any job message already queued by the setup exchange.
        last_id = -1
        drain_until = time.time() + 0.3
        while time.time() < drain_until:
            line = get_line(q, 0.05)
            if line:
                m = re.search(r"job (\d+) at", line)
                if m:
                    last_id = int(m.group(1))

        latencies = []
        for round_no in range(6):
            with STATE_LOCK:
                STATE["prev"] = f"{round_no + 3:064x}"
            t0 = time.monotonic()
            pub.stdin.write(b"go\n")
            pub.stdin.flush()
            got = None
            end = time.time() + 3.0
            while time.time() < end:
                line = get_line(q, max(0.01, end - time.time()))
                if line is None:
                    break
                m = re.search(r"job (\d+) at ([0-9.]+)", line)
                if not m:
                    continue
                job_id = int(m.group(1))
                if job_id <= last_id:
                    continue
                last_id = job_id
                got = float(m.group(2)) - t0
                break
            if got is None:
                print(f"FAIL round {round_no}: no new job within 3 s")
                failures += 1
                continue
            if round_no > 0:  # first round warms caches
                latencies.append(got)
            print(f"round {round_no}: {got * 1000:.3f} ms")
            # The pool coalesces hashblock notifications within 1 s (several
            # nodes reporting the same block); keep rounds outside that window.
            time.sleep(1.1)
        if latencies:
            ordered = sorted(latencies)
            median = ordered[len(ordered) // 2]
            print(f"SV2 idle job delivery: median={median * 1000:.3f} ms "
                  f"max={max(latencies) * 1000:.3f} ms")
            # The old code was bounded by the 1 s poll (~500 ms median).
            if median > 0.150:
                print("FAIL median latency is not below the 1 s poll bound")
                failures += 1
        else:
            print("FAIL no latency samples")
            failures += 1

        # Teardown ordering: the pool must survive the client going away and
        # still accept a new SV2 connection.
        client.terminate()
        client.wait(timeout=10)
        client = None
        time.sleep(0.3)
        if pool.poll() is not None:
            print("FAIL pool exited after the client disconnected")
            failures += 1
        elif not wait_port(v2_port, pool, timeout=5):
            print("FAIL SV2 port not accepting after teardown")
            failures += 1
        else:
            print("PASS session teardown leaves the pool listening")
        print(f"sv2 latency: {failures} failure(s), log: {log_path}")
        return 1 if failures else 0
    finally:
        if client is not None:
            client.terminate()
            try:
                client.wait(timeout=5)
            except subprocess.TimeoutExpired:
                client.kill()
                client.wait()
        pool.terminate()
        try:
            pool.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pool.kill()
            pool.wait()
        pub.terminate()
        try:
            pub.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pub.kill()
            pub.wait()
        node.shutdown()
        logf.close()


if __name__ == "__main__":
    sys.exit(main())
