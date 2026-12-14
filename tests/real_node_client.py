#!/usr/bin/env python3
"""Stratum client used by tests/real_node_test.sh.

Connects to the local C pool (which talks to the real node), mines a share at
the session test difficulty (password d=...), submits it and cross-checks the
job height from the pool API against the node's getblockchaininfo.

Secrets (wallet, RPC credentials) are read from the 0600 pool config and are
never printed.
"""

import argparse
import base64
import hashlib
import json
import os
import re
import socket
import ssl
import struct
import sys
import time
import urllib.error
import urllib.request

MAX_TARGET = 0xFFFF << 208


def sha256d(data):
    return hashlib.sha256(hashlib.sha256(data).digest()).digest()


def target_from_bits(bits):
    exp = bits >> 24
    mant = bits & 0x7FFFFF
    if mant == 0 or (bits & 0x00800000):
        raise ValueError("bad nbits")
    if exp <= 3:
        return mant >> (8 * (3 - exp))
    return mant << (8 * (exp - 3))


def difficulty_to_target(diff):
    if diff <= 0:
        raise ValueError("bad difficulty")
    return int(MAX_TARGET / diff)


def parse_pool_config(path):
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    cfg = {}
    m = re.search(r'^\s+address: "(.*)"\s*$', text, re.M)
    cfg["address"] = m.group(1) if m else ""
    m = re.search(r"extranonce2_size: (\d+)", text)
    cfg["en2_size"] = int(m.group(1)) if m else 8
    node_text = text.split("nodes:", 1)[1] if "nodes:" in text else ""
    m = re.search(r'^\s+host: "(.*)"\s*$', node_text, re.M)
    cfg["rpc_host"] = m.group(1) if m else ""
    m = re.search(r"^\s+port: (\d+)", node_text, re.M)
    cfg["rpc_port"] = int(m.group(1)) if m else 0
    m = re.search(r'^\s+user: "(.*)"\s*$', node_text, re.M)
    cfg["rpc_user"] = m.group(1) if m else ""
    m = re.search(r'^\s+password: "(.*)"\s*$', node_text, re.M)
    cfg["rpc_password"] = m.group(1) if m else ""
    m = re.search(r"^\s+tls_verify: (\d)", node_text, re.M)
    cfg["tls_verify"] = int(m.group(1)) if m else 1
    return cfg


class Stratum:
    def __init__(self, host, port, timeout):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        self.next_id = 1

    def send(self, obj):
        self.sock.sendall(json.dumps(obj).encode() + b"\n")

    def read_msg(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(8192)
            if not chunk:
                raise EOFError("pool closed connection")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def drain(self, seconds):
        """Read pending messages until the socket times out."""
        old = self.sock.gettimeout()
        self.sock.settimeout(seconds)
        msgs = []
        try:
            while True:
                msgs.append(self.read_msg())
        except (socket.timeout, TimeoutError, EOFError, OSError):
            pass
        finally:
            self.sock.settimeout(old)
        return msgs

    def wait(self, pred, timeout):
        end = time.time() + timeout
        while time.time() < end:
            msg = self.read_msg()
            if pred(msg):
                return msg
        raise TimeoutError("waiting for stratum message")


def rpc_call(cfg, method, params):
    host = cfg["rpc_host"]
    port = cfg["rpc_port"]
    if host.startswith("http://") or host.startswith("https://"):
        url = host.rstrip("/") + "/"
    else:
        url = f"http://{host}:{port}/"
    payload = json.dumps({"jsonrpc": "1.0", "id": "real-node-client",
                          "method": method, "params": params}).encode()
    req = urllib.request.Request(url, data=payload, headers={
        "Content-Type": "application/json",
        "Authorization": "Basic " + base64.b64encode(
            f"{cfg['rpc_user']}:{cfg['rpc_password']}".encode()).decode(),
    })
    ctx = None
    if url.startswith("https://"):
        ctx = ssl.create_default_context()
        if not cfg["tls_verify"]:
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE
    with urllib.request.urlopen(req, timeout=15, context=ctx) as resp:
        doc = json.loads(resp.read())
    if doc.get("error"):
        raise RuntimeError(f"RPC error {doc['error'].get('code')}: "
                           f"{doc['error'].get('message')}")
    return doc.get("result")


def api_get(api_port, pool_id, path):
    url = f"http://127.0.0.1:{api_port}/api/pools/{pool_id}{path}"
    with urllib.request.urlopen(url, timeout=10) as resp:
        return json.loads(resp.read())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--pool-config", required=True)
    ap.add_argument("--pool-id", required=True)
    ap.add_argument("--api-port", type=int, required=True)
    ap.add_argument("--max-hashes", type=int, default=100_000_000)
    ap.add_argument("--timeout", type=int, default=300)
    args = ap.parse_args()

    cfg = parse_pool_config(args.pool_config)
    wallet = cfg["address"]
    if not wallet:
        print("client: FAIL no wallet address in pool config")
        return 1
    en2_size = cfg["en2_size"]
    password = os.environ.get("SP_MINER_PASSWORD", "x;d=0.001")

    client = Stratum(args.host, args.port, args.timeout)
    client.send({"id": client.next_id, "method": "mining.subscribe",
                 "params": ["spiral-c-real-node/1.0"]})
    sub = client.wait(lambda m: m.get("id") == 1, args.timeout)
    if sub.get("error") is not None or not sub.get("result"):
        print(f"client: FAIL subscribe error={sub.get('error')}")
        return 1
    en1 = sub["result"][1]
    en2_size_srv = int(sub["result"][2])
    if en2_size_srv != en2_size:
        en2_size = en2_size_srv

    client.send({"id": 2, "method": "mining.authorize",
                 "params": [wallet, password]})
    difficulty = 1.0
    notify = None
    end = time.time() + args.timeout
    while time.time() < end and notify is None:
        msg = client.read_msg()
        if msg.get("id") == 2:
            if msg.get("result") is not True:
                print(f"client: FAIL authorize result={msg.get('result')} "
                      f"error={msg.get('error')}")
                return 1
        elif msg.get("method") == "mining.set_difficulty":
            difficulty = float(msg["params"][0])
        elif msg.get("method") == "mining.notify":
            notify = msg
    if notify is None:
        print("client: FAIL no mining.notify from pool "
              "(node unreachable or no template)")
        return 1
    # The d= override arrives after the authorize response; pick it up.
    for msg in client.drain(0.5):
        if msg.get("method") == "mining.set_difficulty":
            difficulty = float(msg["params"][0])

    p = notify["params"]
    job_id, prevhash, cb1, cb2, branches, version_s, nbits_s, ntime_s = p[:8]
    version = int(version_s, 16)
    nbits = int(nbits_s, 16)
    ntime = int(ntime_s, 16)
    en2 = "00" * en2_size
    coinbase = (bytes.fromhex(cb1) + bytes.fromhex(en1) + bytes.fromhex(en2) +
                bytes.fromhex(cb2))
    merkle = sha256d(coinbase)
    for b in branches:
        merkle = sha256d(merkle + bytes.fromhex(b))
    prev = b"".join(bytes.fromhex(prevhash)[i:i + 4][::-1] for i in range(0, 32, 4))

    share_target = difficulty_to_target(difficulty)
    net_target = target_from_bits(nbits)
    target = max(share_target, net_target)  # easiest of the two

    start = time.time()
    nonce = None
    hashes = 0
    for n in range(args.max_hashes):
        header = (struct.pack("<I", version) + prev + merkle +
                  struct.pack("<I", ntime) + struct.pack("<I", nbits) +
                  struct.pack("<I", n))
        if int.from_bytes(sha256d(header), "little") <= target:
            nonce = n
            hashes = n + 1
            break
        if (n & 0xFFFFF) == 0 and time.time() - start > args.timeout:
            break
    if nonce is None:
        print(f"client: FAIL no nonce found (hashes<={args.max_hashes}, "
              f"difficulty={difficulty:g}, elapsed={time.time() - start:.1f}s)")
        return 1

    client.send({"id": 3, "method": "mining.submit",
                 "params": [wallet, job_id, en2, ntime_s, f"{nonce:08x}"]})
    res = client.wait(lambda m: m.get("id") == 3, args.timeout)
    accepted = res.get("result") is True
    print(f"client: job_id={job_id} ntime={ntime_s} nonce={nonce:08x} "
          f"hashes={hashes} difficulty={difficulty:g} accepted={str(accepted).lower()}")
    if not accepted:
        print(f"client: FAIL submit error={res.get('error')}")
        return 1

    api_height = None
    for _ in range(10):
        try:
            stats = api_get(args.api_port, args.pool_id, "/stats")
            api_height = int(stats.get("blockHeight") or 0)
            break
        except (urllib.error.URLError, OSError, ValueError, json.JSONDecodeError):
            time.sleep(0.2)
    node_height = None
    node_best = ""
    try:
        info = rpc_call(cfg, "getblockchaininfo", [])
        node_height = int(info.get("blocks"))
        node_best = str(info.get("bestblockhash") or "")
    except Exception as e:  # noqa: BLE001 - report exact reason
        print(f"client: FAIL node getblockchaininfo: {type(e).__name__}: {e}")
        return 1

    height_match = (api_height is not None and
                    abs(int(api_height) - node_height) <= 1)
    # prevhash is Stratum group-reversed; convert back to display order.
    ph = bytes.fromhex(prevhash)
    display = b"".join(ph[i:i + 4] for i in range(28, -1, -4)).hex()
    prev_match = node_best == "" or display == node_best
    print(f"client: api_height={api_height} node_height={node_height} "
          f"height_match={str(height_match).lower()}")
    print(f"client: prevhash_stratum={prevhash}")
    print(f"client: prevhash_display={display} node_best={node_best} "
          f"prev_match={str(prev_match).lower()}")
    if not height_match:
        print("client: FAIL job height does not match node height")
        return 1
    if not prev_match:
        print("client: WARN node tip moved since template (height still matches)")
    print("client: PASS share accepted and height verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
