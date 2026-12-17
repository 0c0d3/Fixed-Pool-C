#!/usr/bin/env python3
"""Exercise the node -> job -> share -> submitblock flow without a real node.

A tiny JSON-RPC HTTP server mimics bitcoind (getblocktemplate/submitblock),
the C pool builds a job from it, a Stratum client mines a share and the pool
submits the assembled block back to the mock node.
"""

import base64
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

failures = 0
submitted_blocks = []
rpc_calls = []
auth_seen = []
SUBMIT_FAIL_UNTIL = [0.0]
LONG_USER = "u" * 127
LONG_PASS = "p" * 255

PREV_DISPLAY = "0000000000000000000000000000000000000000000000000000000000000002"
# Deliberately large template tx: the assembled block (and therefore the
# submitblock JSON request) no longer fits in 64 KiB. Regression for large
# blocks being impossible to submit.
TX_DATAS = [
    "01000000" + "ab" * 40000,
    "01000000" + "cd" * 120,
    "01000000" + "ef" * 60,
]
# DigiByte-like header version: the daemon sets 0x00800000 (DigiDollar BIP9
# signal), a bit INSIDE the BIP320 mask 0x1fffe000.
VERSION = 0x20800202
NBITS = 0x207fffff
NTIME = 0x6553f100
HEIGHT = 1234
COINBASE_VALUE = 5000000000
COINBASE_SCRIPT = "76a914" + "11" * 20 + "88ac"
WITNESS = "6a24aa21a9ed" + "ab" * 32
ORACLE = "6a0b" + "ee" * 11
MF_ADDR = "ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4"
MF_SCRIPT = "76a914" + "000102030405060708090a0b0c0d0e0f10111213" + "88ac"
MF_VALUE = 1000000
SR_SCRIPT = "a914" + "33" * 20 + "87"
SR_VALUE = 2000000
EN2 = "0011223344556677"


def check(cond, what):
    global failures
    if cond:
        print(f"PASS {what}")
    else:
        print(f"FAIL {what}")
        failures += 1


def sha256d(data):
    return hashlib.sha256(hashlib.sha256(data).digest()).digest()


TX_HASHES = [sha256d(bytes.fromhex(t)) for t in TX_DATAS]
TX_DISPLAY = [h[::-1].hex() for h in TX_HASHES]


def full_merkle_root(hashes):
    """Standard Bitcoin merkle root over an explicit leaf list."""
    level = [bytes(h) for h in hashes]
    while len(level) > 1:
        if len(level) % 2:
            level.append(level[-1])
        level = [sha256d(level[i] + level[i + 1]) for i in range(0, len(level), 2)]
    return level[0] if level else b""


class MockNode(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _auth_ok(self):
        auth = self.headers.get("Authorization", "")
        if not auth.startswith("Basic "):
            return False
        try:
            decoded = base64.b64decode(auth[6:]).decode()
        except Exception:
            return False
        auth_seen.append(decoded)
        return decoded in ("rpcuser:rpcpass", f"{LONG_USER}:{LONG_PASS}")

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        try:
            req = json.loads(body)
        except json.JSONDecodeError:
            req = {}
        rpc_calls.append(req.get("method"))
        if not self._auth_ok():
            self.send_response(401)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        method = req.get("method")
        result = None
        if method == "getblocktemplate":
            rules = []
            if req.get("params"):
                rules = req["params"][0].get("rules", [])
            if "digidollar-oracle" in rules:
                # DigiByte: segwit witness commitment + DigiDollar oracle output.
                result = {
                    "version": VERSION,
                    "previousblockhash": PREV_DISPLAY,
                    "transactions": [
                        {"data": t, "txid": d} for t, d in zip(TX_DATAS, TX_DISPLAY)
                    ],
                    "coinbasevalue": COINBASE_VALUE,
                    "bits": f"{NBITS:08x}",
                    "curtime": NTIME,
                    "height": HEIGHT,
                    "default_witness_commitment": WITNESS,
                    "default_oracle_commitment": ORACLE,
                }
            else:
                # eCash: mandatory MinerFund / StakingRewards coinbase outputs.
                result = {
                    "version": 0x20000000,
                    "previousblockhash": PREV_DISPLAY,
                    "transactions": [{"data": TX_DATAS[0], "txid": TX_DISPLAY[0]}],
                    "coinbasevalue": COINBASE_VALUE,
                    "bits": f"{NBITS:08x}",
                    "curtime": NTIME,
                    "height": HEIGHT,
                    "coinbasetxn": {
                        "minerfund": {"addresses": [MF_ADDR], "minimumvalue": MF_VALUE},
                        "stakingrewards": {
                            "payoutscript": {"hex": SR_SCRIPT},
                            "minimumvalue": SR_VALUE,
                        },
                    },
                }
        elif method == "submitblock":
            if time.time() < SUBMIT_FAIL_UNTIL[0]:
                # Simulated node outage: the pool must retry, not lose the block.
                self.send_response(500)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            submitted_blocks.append(req["params"][0])
            # First block: a competing block already won this height, so the
            # node answers BIP22 "inconclusive". Second: accepted (null).
            result = "inconclusive" if len(submitted_blocks) == 1 else None
        elif method == "getblockchaininfo":
            result = {"blocks": HEIGHT, "chain": "test"}
        elif method == "getmininginfo":
            result = {"blocks": HEIGHT, "difficulty": 456.5,
                      "networkhashps": 123456.0}
        elif method == "getnetworkinfo":
            result = {"subversion": "/Mock:1.0/", "connections": 7}
        elif method == "getblockhash":
            result = PREV_DISPLAY
        else:
            payload = {"result": None, "error": {"code": -32601, "message": "no"},
                       "id": req.get("id")}
            data = json.dumps(payload).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        payload = {"result": result, "error": None, "id": req.get("id")}
        data = json.dumps(payload).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: true
  api_port: {api_port}
  api_bind_address: 127.0.0.1
  blockSpoolDir: "{spool_dir}"
database:
  enabled: false
coins:
  - symbol: DGB
    pool_id: dgb_mock
    enabled: true
    address: ""
    coinbase_text: "Spiral Pool"
    coinbase_script_hex: "{coinbase_script}"
    stratum:
      port: {port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
        allowMinerOverride: true
      connection:
        maxConnections: 16
      version_rolling:
        enabled: true
        mask: 536862720
      job_rebroadcast: 2s
    nodes:
      - id: mock
        host: 127.0.0.1
        port: {rpc_port}
        user: rpcuser
        password: rpcpass
        priority: 0
{coin2}"""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.sock.settimeout(10)
        self.buf = b""

    def send(self, obj):
        self.sock.sendall(json.dumps(obj).encode() + b"\n")

    def read(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise EOFError
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def read_until(self, pred, timeout=15):
        end = time.time() + timeout
        while time.time() < end:
            msg = self.read()
            if pred(msg):
                return msg
        raise TimeoutError


def read_varint(data, pos):
    first = data[pos]
    if first < 0xFD:
        return first, pos + 1
    if first == 0xFD:
        return struct.unpack("<H", data[pos + 1:pos + 3])[0], pos + 3
    if first == 0xFE:
        return struct.unpack("<I", data[pos + 1:pos + 5])[0], pos + 5
    return struct.unpack("<Q", data[pos + 1:pos + 9])[0], pos + 9


def parse_coinbase_outputs(coinbase):
    """Return [(value, script), ...] and the offset after the outputs."""
    pos = 4
    n_in = coinbase[pos]
    pos += 1
    for _ in range(n_in):
        pos += 36
        sl = coinbase[pos]
        pos += 1 + sl + 4
    n_out = coinbase[pos]
    pos += 1
    outs = []
    for _ in range(n_out):
        val = struct.unpack("<Q", coinbase[pos:pos + 8])[0]
        pos += 8
        sl, pos = read_varint(coinbase, pos)
        outs.append((val, coinbase[pos:pos + sl]))
        pos += sl
    return outs, pos


def mine_header(version_val, prev, merkle, ntime, nbits, net_target):
    for n in range(2000000):
        hdr = (struct.pack("<I", version_val) + prev + merkle +
               struct.pack("<I", ntime) + struct.pack("<I", nbits) +
               struct.pack("<I", n))
        if int.from_bytes(sha256d(hdr), "little") <= net_target:
            return n, hdr
    return None, None


def main():
    if len(sys.argv) != 2:
        print("usage: rpc_mock_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server_bin = os.path.abspath(sys.argv[1])
    rpc_port = free_port()
    stratum_port = free_port()
    api_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", rpc_port), MockNode)
    mock_thread = threading.Thread(target=mock.serve_forever, daemon=True)
    mock_thread.start()

    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-rpc-")
    spool_dir = os.path.join(workdir, "spool")
    cfg_path = os.path.join(workdir, "pool.yaml")
    log_path = os.path.join(workdir, "pool.log")
    port2 = free_port()
    port3 = free_port()
    # 256-byte payout script: the config accepts it and the coinbase output
    # length must be a varint (SP-22).
    long_script = "51" * 256
    coin2 = f"""  - symbol: XEC
    pool_id: xec_valid
    enabled: true
    coinbase_script_hex: "{long_script}"
    stratum:
      port: {port2}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 4
    nodes:
      - id: mock
        host: 127.0.0.1
        port: {rpc_port}
        user: "{LONG_USER}"
        password: "{LONG_PASS}"
        priority: 0
  - symbol: XEC
    pool_id: xec_overflow
    enabled: true
    address: ""
    coinbase_text: "{'x' * 122}"
    coinbase_script_hex: "{COINBASE_SCRIPT}"
    stratum:
      port: {port3}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 4
    nodes:
      - id: mock
        host: 127.0.0.1
        port: {rpc_port}
        user: "{LONG_USER}"
        password: "{LONG_PASS}"
        priority: 0
"""
    with open(cfg_path, "w") as f:
        f.write(CONFIG.format(api_port=api_port, port=stratum_port, rpc_port=rpc_port,
                              coinbase_script=COINBASE_SCRIPT, coin2=coin2,
                              spool_dir=spool_dir,
                              user="rpcuser", password="rpcpass"))
    logf = open(log_path, "wb")
    proc = subprocess.Popen([server_bin, "-config", cfg_path], stdout=logf, stderr=logf)

    try:
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                probe = socket.create_connection(("127.0.0.1", stratum_port), timeout=0.5)
                probe.close()
                break
            except OSError:
                if proc.poll() is not None:
                    raise RuntimeError("server exited early")
                time.sleep(0.1)
        else:
            raise RuntimeError("server did not listen")

        c = Client(stratum_port)
        c.send({"id": 1, "method": "mining.subscribe", "params": ["rpc-test/1.0"]})
        sub = c.read_until(lambda m: m.get("id") == 1)
        en1 = sub["result"][1]
        c.read_until(lambda m: m.get("method") == "mining.set_difficulty")
        notify = c.read_until(lambda m: m.get("method") == "mining.notify")
        p = notify["params"]
        job_id, prevhash, coinb1, coinb2, branches, version, nbits, ntime = p[:8]
        check(int(version, 16) == VERSION, "job version from GBT")
        check(int(nbits, 16) == NBITS, "job nbits from GBT")
        check(int(ntime, 16) == NTIME, "job ntime from GBT")
        check(len(branches) >= 1, "merkle branches from the GBT tx list")
        check(branches[0] == TX_HASHES[0].hex(),
              "first merkle branch is the internal-order txid")

        c.send({"id": 10, "method": "mining.configure",
                "params": [["version-rolling"],
                           {"version-rolling.mask": "1fffe000"}]})
        conf = c.read_until(lambda m: m.get("id") == 10)
        mask = int(conf["result"]["version-rolling.mask"], 16)
        # 0x00800000 is set by the daemon (DigiDollar signal) and lies inside
        # the configured mask: it must NOT be advertised as rollable.
        check(conf["result"]["version-rolling"] is True and
              mask == (0x1FFFE000 & ~VERSION),
              "version-rolling negotiated without the daemon-fixed bits")
        check((VERSION & mask) == 0,
              "daemon version bits are outside the advertised mask")
        c.send({"id": 2, "method": "mining.authorize", "params": ["rpc.rig", "x"]})
        check(c.read_until(lambda m: m.get("id") == 2).get("result") is True,
              "authorize accepted")

        coinbase = (bytes.fromhex(coinb1) + bytes.fromhex(en1) + bytes.fromhex(EN2) +
                    bytes.fromhex(coinb2))
        outs, _ = parse_coinbase_outputs(coinbase)
        check(len(outs) == 3, "DGB coinbase: reward + witness + oracle")
        check(outs[0][0] == COINBASE_VALUE, "DGB pool reward keeps coinbasevalue")
        check(outs[1][1].hex() == WITNESS, "witness commitment output")
        if len(outs) == 3:
            check(outs[2][1].hex() == ORACLE,
                  "DigiDollar oracle output copied verbatim, after the witness")
        merkle = sha256d(coinbase)
        for b in branches:
            merkle = sha256d(merkle + bytes.fromhex(b))
        check(merkle == full_merkle_root([sha256d(coinbase)] + TX_HASHES),
              "merkle branches reproduce the full transaction tree")
        prev = b"".join(bytes.fromhex(prevhash)[i:i + 4][::-1] for i in range(0, 32, 4))
        net_target = (NBITS & 0x7FFFFF) << (8 * ((NBITS >> 24) - 3))

        version_bits = 0x00002000
        # Miners OR their bits onto the base version (they never clear it).
        version_val = VERSION | (version_bits & mask)

        def mine_block(en2_hex):
            cb = (bytes.fromhex(coinb1) + bytes.fromhex(en1) +
                  bytes.fromhex(en2_hex) + bytes.fromhex(coinb2))
            mk = sha256d(cb)
            for b in branches:
                mk = sha256d(mk + bytes.fromhex(b))
            n, hdr = mine_header(version_val, prev, mk, int(ntime, 16),
                                 int(nbits, 16), net_target)
            return n, hdr.hex() if hdr is not None else None, cb

        nonce, header_hex, _ = mine_block(EN2)
        check(nonce is not None, "mined a block-level share")
        if nonce is None:
            return 1

        c.send({"id": 3, "method": "mining.submit",
                "params": ["rpc.rig", job_id, EN2, ntime, f"{nonce:08x}",
                           f"{version_bits:08x}"]})
        res = c.read_until(lambda m: m.get("id") == 3)
        check(res.get("result") is True, "share accepted")

        deadline = time.time() + 10
        while len(submitted_blocks) < 1 and time.time() < deadline:
            time.sleep(0.1)
        check(len(submitted_blocks) == 1, "submitblock called once")
        if submitted_blocks:
            block = bytes.fromhex(submitted_blocks[0])
            check(block[:80].hex() == header_hex, "submitted header matches mined header")
            check(block[80] == 1 + len(TX_DATAS), "block tx count = coinbase + template txs")
            segwit_cb = (coinbase[:4] + b"\x00\x01" + coinbase[4:-4] +
                         b"\x01\x20" + b"\x00" * 32 + coinbase[-4:])
            check(block[81:81 + len(segwit_cb)] == segwit_cb,
                  "coinbase is SegWit serialized with the zero reserved value")
            check(block[81 + len(segwit_cb):].hex() == "".join(TX_DATAS),
                  "block contains every template tx in order")
            weight = len(coinbase) * 3 + len(segwit_cb)
            check(weight == 4 * len(coinbase) + 36,
                  "coinbase weight matches the BIP141 formula")
            check(weight < 4_000_000, "coinbase weight below the block limit")
        check("getblocktemplate" in rpc_calls, "getblocktemplate called")

        # A second block-level share with different extranonce2: the mock
        # answers the first submitblock with "inconclusive" (a competing
        # block won the height) and the second with null (accepted).
        EN2B = "0011223344556678"
        nonce2, header_hex2, _ = mine_block(EN2B)
        check(nonce2 is not None, "mined a second block-level share")
        if nonce2 is not None:
            c.send({"id": 4, "method": "mining.submit",
                    "params": ["rpc.rig", job_id, EN2B, ntime, f"{nonce2:08x}",
                               f"{version_bits:08x}"]})
            res = c.read_until(lambda m: m.get("id") == 4)
            check(res.get("result") is True, "second share accepted")
            deadline = time.time() + 10
            while len(submitted_blocks) < 2 and time.time() < deadline:
                time.sleep(0.1)
            check(len(submitted_blocks) == 2, "submitblock called twice")
            if len(submitted_blocks) == 2:
                check(bytes.fromhex(submitted_blocks[1])[:80].hex() == header_hex2,
                      "second submitted header matches mined header")

        # Periodic rebroadcast: an unchanged template must keep the same job and
        # must not be sent with clean_jobs=true (miners would drop in-flight
        # work), and the poll must keep the job_rebroadcast cadence instead of
        # firing every second once the job is older than the interval.
        # Drop anything queued while the block shares were processed so the
        # count below measures only the next 5 seconds (ASan runs are slower
        # and would otherwise accumulate notifies from the earlier phase).
        c.sock.settimeout(0.3)
        try:
            while True:
                c.read()
        except (TimeoutError, EOFError, OSError):
            pass
        c.sock.settimeout(6)
        clean_after = 0
        notify_count = 0
        end = time.time() + 5
        while time.time() < end:
            try:
                m = c.read()
            except (TimeoutError, EOFError):
                break
            if m.get("method") == "mining.notify":
                notify_count += 1
                if m["params"][8]:
                    clean_after += 1
        c.sock.settimeout(10)
        check(clean_after == 0, "periodic rebroadcast does not send clean_jobs")
        check(notify_count <= 3,
              f"rebroadcast keeps the job_rebroadcast cadence (notifies in 5s: {notify_count})")

        # ---- eCash: mandatory MinerFund / StakingRewards coinbase outputs ----
        cx = Client(port2)
        cx.send({"id": 1, "method": "mining.subscribe", "params": ["xec-test/1.0"]})
        subx = cx.read_until(lambda m: m.get("id") == 1)
        en1x = subx["result"][1]
        cx.read_until(lambda m: m.get("method") == "mining.set_difficulty")
        notifyx = cx.read_until(lambda m: m.get("method") == "mining.notify")
        px = notifyx["params"]
        jobx, prevhashx, coinb1x, coinb2x, branchesx, versionx, nbitsx, ntimex = px[:8]
        check(int(versionx, 16) == 0x20000000, "XEC job version from GBT")
        coinbasex = (bytes.fromhex(coinb1x) + bytes.fromhex(en1x) +
                     bytes.fromhex(EN2) + bytes.fromhex(coinb2x))
        outsx, _ = parse_coinbase_outputs(coinbasex)
        check(len(outsx) == 3, "XEC coinbase has pool + MinerFund + StakingRewards")
        check([o[0] for o in outsx] ==
              [COINBASE_VALUE - MF_VALUE - SR_VALUE, MF_VALUE, SR_VALUE],
              "XEC outputs deduct the mandatory amounts from the pool reward")
        check(outsx[1][1].hex() == MF_SCRIPT, "XEC MinerFund script from its address")
        check(outsx[2][1].hex() == SR_SCRIPT, "XEC StakingRewards script verbatim")
        check(outsx[0][1] == bytes.fromhex(long_script),
              "XEC pool payout keeps a 256-byte script (varint length)")
        check(coinbasex[4:6] != b"\x00\x01", "XEC coinbase is legacy (no witness)")
        cx.send({"id": 2, "method": "mining.authorize", "params": ["xec.rig", "x"]})
        check(cx.read_until(lambda m: m.get("id") == 2).get("result") is True,
              "XEC authorize accepted")
        mkx = sha256d(coinbasex)
        for b in branchesx:
            mkx = sha256d(mkx + bytes.fromhex(b))
        prevx = b"".join(bytes.fromhex(prevhashx)[i:i + 4][::-1] for i in range(0, 32, 4))
        noncex, hdrx = mine_header(int(versionx, 16), prevx, mkx, int(ntimex, 16),
                                  int(nbitsx, 16), net_target)
        check(noncex is not None, "mined an XEC block-level share")
        if noncex is not None:
            # Node outage while the block is found: submitblock answers HTTP
            # 500 for a few seconds. The block must be spooled and retried,
            # never lost.
            SUBMIT_FAIL_UNTIL[0] = time.time() + 6
            cx.send({"id": 3, "method": "mining.submit",
                     "params": ["xec.rig", jobx, EN2, ntimex, f"{noncex:08x}"]})
            res = cx.read_until(lambda m: m.get("id") == 3)
            check(res.get("result") is True, "XEC share accepted")
            spooled = []
            deadline = time.time() + 10
            while time.time() < deadline:
                spooled = [f for f in os.listdir(spool_dir) if f.endswith(".blk")]
                if spooled:
                    break
                time.sleep(0.1)
            check(bool(spooled), "found block is spooled while submitblock fails")
            deadline = time.time() + 30
            while len(submitted_blocks) < 3 and time.time() < deadline:
                time.sleep(0.2)
            check(len(submitted_blocks) == 3, "XEC submitblock retried after outage")
            check(not [f for f in os.listdir(spool_dir) if f.endswith(".blk")],
                  "spool file removed after the block was submitted")
            if len(submitted_blocks) == 3:
                bx = bytes.fromhex(submitted_blocks[2])
                check(bx[:80] == hdrx, "XEC submitted header matches mined header")
                check(bx[80] == 2, "XEC block tx count = coinbase + 1")
                check(bx[81:81 + len(coinbasex)] == coinbasex,
                      "XEC block carries the legacy coinbase (no witness)")
        cx.sock.close()

        import urllib.request
        with urllib.request.urlopen(f"http://127.0.0.1:{api_port}/api/pools/xec_valid/stats",
                                    timeout=5) as resp:
            stats = json.loads(resp.read())
        check(stats["acceptedShares"] >= 1, "API shows accepted share")
        check(stats["blocksFound"] >= 1, "API shows found block")
        check(stats["blockHeight"] == HEIGHT, "API block height from template")
        check(stats["networkHashrate"] == 123456.0,
              "/api/pools/<id>/stats networkHashrate from node RPC")
        with urllib.request.urlopen(
                f"http://127.0.0.1:{api_port}/api/pools/xec_valid/network",
                timeout=5) as resp:
            net = json.loads(resp.read())
        check(net["hashrate"] == 123456.0,
              "/api/pools/<id>/network hashrate from node RPC")
        with urllib.request.urlopen(f"http://127.0.0.1:{api_port}/api/stats",
                                    timeout=5) as resp:
            panel = json.loads(resp.read())
        check(panel["node"]["networkhashps"] == 123456.0,
              "panel node.networkhashps from node RPC")
        check(abs(panel["node"]["difficulty"] - 456.5) < 1e-9,
              "panel node.difficulty from node RPC")
        check(panel["node"]["subversion"] == "/Mock:1.0/",
              "panel node.subversion from node RPC")
        check(panel["node"]["connections"] == 7,
              "panel node.connections from node RPC")
        check(panel["node"]["blocks"] == HEIGHT, "panel node.blocks from node RPC")
        check(panel["networkhashps"] == 123456.0,
              "panel root networkhashps mirrors the node")
        c.sock.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()
        mock.shutdown()

    with open(log_path, "rb") as f:
        log = f.read().decode("utf-8", "replace")
    check("block orphaned" in log,
          "inconclusive submitblock is logged as an orphan, not a failure")
    check("block submitted" in log, "pool log records block submission")
    check("scriptSig" in log, "oversized coinbase_text is rejected without crashing")
    check(f"{LONG_USER}:{LONG_PASS}" in auth_seen,
          "max-length RPC credentials encode correctly")
    print(f"\nrpc mock test: {failures} failure(s), log: {log_path}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
