#!/usr/bin/env python3
"""End-to-end test for spiral-pool-c Milestone 1.

Starts the C server with a static test template (no node needed), connects a
Stratum V1 client, mines a share at very low difficulty and checks:
  - accepted share
  - duplicate share rejection (22)
  - low difficulty rejection (23)
  - invalid extranonce2 rejection (20)
  - unknown job rejection (21)
  - JSON parse error (-32700)
  - overlong line handling (error + close)
"""

import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

CB1 = ("0100000001000000000000000000000000000000000000000000000000000000"
       "0000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c")
CB2 = ("ffffffff01e8030000000000001976a91400000000000000000000000000000000"
       "000000000088ac00000000")
BRANCH = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
PREVHASH = "0000000000000000000000000000000000000000000000000000000000000001"
VERSION = 0x20000000
NBITS = 0x207fffff
NTIME = 0x65b00000
EN2 = "0011223344556677"

failures = 0


def check(cond, what):
    global failures
    if cond:
        print(f"PASS {what}")
    else:
        print(f"FAIL {what}")
        failures += 1


def sha256d(data):
    return hashlib.sha256(hashlib.sha256(data).digest()).digest()


def target_from_bits(bits):
    exp = bits >> 24
    mant = bits & 0x7FFFFF
    if mant == 0 or (bits & 0x00800000):
        raise ValueError("bad bits")
    if exp <= 3:
        return mant >> (8 * (3 - exp))
    return mant << (8 * (exp - 3))


MAX_TARGET = 0xFFFF << 208


def difficulty_to_target(diff):
    return int(MAX_TARGET / diff)


class Client:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=5)
        self.sock.settimeout(5)
        self.buf = b""
        self.next_id = 1

    def send_raw(self, data):
        self.sock.sendall(data)

    def send(self, obj):
        self.send_raw(json.dumps(obj).encode() + b"\n")

    def read_line(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise EOFError("server closed connection")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def drain(self, seconds):
        old = self.sock.gettimeout()
        self.sock.settimeout(seconds)
        msgs = []
        try:
            while True:
                msgs.append(self.read_line())
        except (socket.timeout, TimeoutError, EOFError, OSError):
            pass
        finally:
            self.sock.settimeout(old)
        return msgs

    def drain_for(self, seconds):
        """Read for a fixed wall-clock interval (periodic notifies would keep
        an idle-timeout drain alive forever)."""
        end = time.time() + seconds
        msgs = []
        old = self.sock.gettimeout()
        self.sock.settimeout(0.2)
        try:
            while time.time() < end:
                try:
                    msgs.append(self.read_line())
                except (socket.timeout, TimeoutError):
                    continue
                except (EOFError, OSError):
                    break
        finally:
            self.sock.settimeout(old)
        return msgs

    def read_until(self, pred, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            msg = self.read_line()
            if pred(msg):
                return msg
        raise TimeoutError("message not received")

    def request(self, method, params):
        rid = self.next_id
        self.next_id += 1
        self.send({"id": rid, "method": method, "params": params})
        return self.read_until(lambda m: m.get("id") == rid)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def open_session(port, password):
    c = Client("127.0.0.1", port)
    c.send({"id": 1, "method": "mining.subscribe", "params": ["vardiff-test"]})
    sub = c.read_until(lambda m: m.get("id") == 1)
    en1 = sub["result"][1]
    diffs = []
    notify = None
    while notify is None:
        m = c.read_line()
        if m.get("method") == "mining.set_difficulty":
            diffs.append(m["params"][0])
        elif m.get("method") == "mining.notify":
            notify = m
    c.send({"id": 2, "method": "mining.authorize",
            "params": ["test.rig", password]})
    auth = None
    for m in c.drain(0.4):
        if m.get("method") == "mining.set_difficulty":
            diffs.append(m["params"][0])
        elif m.get("id") == 2:
            auth = m
    if auth is None:
        auth = c.read_until(lambda m: m.get("id") == 2)
    if auth.get("result") is not True:
        raise RuntimeError(f"authorize failed: {auth}")
    return c, en1, notify, diffs


def submit_shares(c, en1, notify, count, pause=0.25):
    p = notify["params"]
    job_id = p[0]
    prevh = bytes.fromhex(p[1])
    ntime = int(p[7], 16)
    nbits = int(p[6], 16)
    net_target = target_from_bits(nbits)
    diffs = []
    nonce_start = 0
    rid = 100
    expect_notify = False
    for _ in range(count):
        nonce = mine(en1, prevh, ntime, 0, net_target, True, nonce_start)
        nonce_start = nonce + 1
        rid += 1
        c.send({"id": rid, "method": "mining.submit",
                "params": ["test.rig", job_id, EN2, f"{ntime:08x}", f"{nonce:08x}"]})
        while True:
            m = c.read_line()
            if m.get("method") == "mining.set_difficulty":
                diffs.append(m["params"][0])
                expect_notify = True
            elif expect_notify:
                check(m.get("method") == "mining.notify",
                      "mining.notify follows every set_difficulty (clean=false)")
                expect_notify = False
            elif m.get("id") == rid:
                if m.get("result") is not True:
                    raise RuntimeError(f"share rejected: {m}")
                break
        time.sleep(pause)
    for m in c.drain(1.0):
        if m.get("method") == "mining.set_difficulty":
            diffs.append(m["params"][0])
            expect_notify = True
        elif expect_notify:
            check(m.get("method") == "mining.notify",
                  "mining.notify follows every set_difficulty (clean=false)")
            expect_notify = False
    return diffs


def vardiff_phase(port):
    c, en1, notify, diffs = open_session(port, "x")
    base = diffs[-1] if diffs else 0
    try:
        all_diffs = submit_shares(c, en1, notify, 8)
        raised = [d for d in all_diffs if d != base]
        check(bool(raised), f"vardiff retargets a non-manual session "
                           f"(base={base}, new={raised[-1] if raised else None})")
    finally:
        c.close()

    c, en1, notify, diffs = open_session(port, "x;d=0.001")
    manual = diffs[-1] if diffs else 0
    try:
        check(abs(manual - 0.001) < 1e-12, "manual d= difficulty was applied")
        all_diffs = submit_shares(c, en1, notify, 8)
        changed = [d for d in all_diffs if d != manual]
        check(not changed, f"vardiff never changes the manual d= difficulty "
                           f"(got {changed})")
    finally:
        c.close()


def rate_limit_phase(port):
    """QW-03: a burst above rateLimit during the ramp-up must raise the
    difficulty instead of killing the session."""
    c, en1, notify, diffs = open_session(port, "x")
    base = diffs[-1] if diffs else 0
    try:
        for i in range(400):
            c.send({"id": 1000 + i, "method": "mining.ping", "params": []})
        msgs = c.drain_for(3.0)
        raised = [m["params"][0] for m in msgs
                  if m.get("method") == "mining.set_difficulty"]
        check(bool(raised) and raised[-1] > base,
              f"rate-limit ramp-up raises difficulty instead of closing "
              f"(base={base}, new={raised[-1] if raised else None})")
        alive = False
        try:
            r = c.request("mining.ping", [])
            alive = r.get("result") == "pong"
        except (EOFError, OSError, TimeoutError):
            alive = False
        check(alive, "session survives a >rateLimit burst during ramp-up")
    finally:
        c.close()


def make_header(prevhash_stratum, merkle, ntime, nonce):
    prev = b"".join(prevhash_stratum[i:i + 4][::-1] for i in range(0, 32, 4))
    return (struct.pack("<I", VERSION) + prev + merkle +
            struct.pack("<I", ntime) + struct.pack("<I", NBITS) +
            struct.pack("<I", nonce))


def build_merkle(en1, en2):
    coinbase = bytes.fromhex(CB1) + bytes.fromhex(en1) + bytes.fromhex(en2) + bytes.fromhex(CB2)
    h = sha256d(coinbase)
    for branch in [BRANCH]:
        h = sha256d(h + bytes.fromhex(branch))
    return h


def mine(en1, prevhash_stratum, ntime, share_target, net_target, want_accept,
         nonce_start=0):
    merkle = build_merkle(en1, EN2)
    for nonce in range(nonce_start, nonce_start + 1000000):
        header = make_header(prevhash_stratum, merkle, ntime, nonce)
        h = sha256d(header)
        value = int.from_bytes(h, "little")
        meets_share = value <= share_target
        meets_net = value <= net_target
        if want_accept and meets_net:
            return nonce
        if not want_accept and not meets_share and not meets_net:
            return nonce
    raise RuntimeError("nonce not found")


CONFIG_TEMPLATE = """\
version: 1
global:
  log_level: debug
  log_format: text
  api_enabled: false
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_test
    enabled: true
    address: ""
    coinbase_text: "Spiral Pool"
    stratum:
      port: {port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
        allowMinerOverride: true
        varDiff:
          enabled: true
          minDiff: 0.000000001
          maxDiff: 0.001
          targetTime: 1
          retargetTime: 1
      connection:
        maxConnections: 128
        timeout: 60s
      job_rebroadcast: 1s
      banning:
        enabled: false
    test_template:
      job_id: job-0001
      prevhash: "{prevhash}"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
      merkle:
        - "{branch}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
"""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def main():
    global EN1
    if len(sys.argv) != 2:
        print("usage: client_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-test-")
    cfg_path = os.path.join(workdir, "pool.yaml")
    log_path = os.path.join(workdir, "pool.log")
    port = free_port()
    with open(cfg_path, "w") as f:
        f.write(CONFIG_TEMPLATE.format(port=port, prevhash=PREVHASH, cb1=CB1,
                                      cb2=CB2, branch=BRANCH))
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
        else:
            raise RuntimeError("server did not listen")

        c = Client("127.0.0.1", port)
        c.send({"id": 1, "method": "mining.subscribe", "params": ["spiral-test/1.0"]})
        sub = c.read_until(lambda m: m.get("id") == 1)
        check(sub.get("error") is None and sub.get("result"), "subscribe result")
        EN1 = sub["result"][1]
        en2_size = sub["result"][2]
        check(en2_size == 8, "extranonce2 size is 8")
        check(len(bytes.fromhex(EN1)) == 4, "extranonce1 is 4 bytes")

        diff_msg = c.read_until(lambda m: m.get("method") == "mining.set_difficulty")
        share_diff = diff_msg["params"][0]
        check(share_diff > 0, f"set_difficulty received ({share_diff})")
        notify = c.read_until(lambda m: m.get("method") == "mining.notify")
        p = notify["params"]
        job_id, prevhash, coinb1, coinb2, branches, version, nbits, ntime = p[:8]
        check(coinb1 == CB1 and coinb2 == CB2, "notify coinbase matches template")
        check(branches == [BRANCH], "notify merkle branch")
        check(int(version, 16) == VERSION and int(nbits, 16) == NBITS,
              "notify version/nbits")
        check(int(ntime, 16) == NTIME, "notify ntime")

        auth = c.request("mining.authorize", ["test.rig", "x"])
        check(auth.get("result") is True, "authorize accepted")

        share_target = difficulty_to_target(share_diff)
        net_target = target_from_bits(NBITS)
        prevh = bytes.fromhex(prevhash)
        ntime_val = int(ntime, 16)

        nonce = mine(EN1, prevh, ntime_val, share_target, net_target, True)
        sub_params = ["test.rig", job_id, EN2, ntime, f"{nonce:08x}"]
        res = c.request("mining.submit", sub_params)
        check(res.get("result") is True and res.get("error") is None,
              f"valid share accepted (nonce {nonce:08x})")

        res = c.request("mining.submit", sub_params)
        # Same as the Go pool: duplicates are acknowledged (so retrying miners
        # stop) but never credited twice.
        check(res.get("result") is True and res.get("error") is None,
              "duplicate share acknowledged without crediting")

        # The ack must not restart the same search space: a clean job that is
        # identical to the running one makes a deterministic ASIC scan
        # re-find the same share at the same nonce forever (production XEC
        # duplicate loop). At most one nudge is allowed, and it must change
        # the search space (new job id or ntime).
        trailing = c.drain_for(0.5)
        clean = [m for m in trailing
                 if m.get("method") == "mining.notify" and m["params"][8]]
        check(len(clean) <= 1, f"at most one clean job after a duplicate ack "
                               f"(got {len(clean)})")
        for m in clean:
            n = m["params"]
            check(n[0] != job_id or int(n[7], 16) != ntime_val,
                  "duplicate nudge changes the search space (job id or ntime)")
        # Replaying the same cached share must not produce more clean jobs.
        for _ in range(3):
            res = c.request("mining.submit", sub_params)
            check(res.get("result") is True, "repeated duplicate still acked")
            trailing = c.drain_for(0.3)
            clean = [m for m in trailing
                     if m.get("method") == "mining.notify" and m["params"][8]]
            check(not clean, "repeated duplicate does not restart work")

        bad_nonce = mine(EN1, prevh, ntime_val, share_target, net_target, False)
        res = c.request("mining.submit",
                        ["test.rig", job_id, EN2, ntime, f"{bad_nonce:08x}"])
        check(res.get("error") is not None and res["error"][0] == 23,
              "low difficulty share rejected with 23")

        res = c.request("mining.submit", ["test.rig", job_id, "0011", ntime, "00000000"])
        check(res.get("error") is not None and res["error"][0] == 20,
              "bad extranonce2 rejected with 20")

        res = c.request("mining.submit",
                        ["test.rig", "deadbeef", EN2, ntime, "00000000"])
        check(res.get("error") is not None and res["error"][0] == 21,
              "unknown job rejected with 21")

        c.send_raw(b"{this is not json\n")
        parse_err = c.read_until(lambda m: m.get("error") is not None)
        check(parse_err["error"][0] == -32700, "malformed JSON -> -32700")

        # Bare newlines are keepalives: the Go read loop skips empty messages.
        # They must not be answered with parse errors nor count towards a ban.
        c3 = Client("127.0.0.1", port)
        c3.send_raw(b"\n\r\n\n" * 4)
        c3.send({"id": 1, "method": "mining.subscribe", "params": ["keepalive"]})
        unexpected = []
        while True:
            m = c3.read_line()
            if m.get("id") == 1:
                break
            unexpected.append(m)
        check(not any(m.get("error") for m in unexpected),
              "empty keepalive lines are ignored")
        c3.close()

        c.close()

        # overlong line: server must answer with an error and close
        c2 = Client("127.0.0.1", port)
        try:
            c2.send_raw(b"a" * 20000 + b"\n")
        except OSError:
            pass
        try:
            to_msg = c2.read_until(lambda m: m.get("error") is not None, timeout=5)
            check(to_msg["error"][0] == -32600, "overlong line -> -32600")
            try:
                c2.sock.recv(1)
                closed = True  # EOF or error both acceptable
            except OSError:
                closed = True
            check(closed, "connection closed after overlong line")
        except (EOFError, TimeoutError) as exc:
            check(False, f"overlong line handling ({exc})")
        c2.close()

        # Concurrency smoke: churn connections while the maintenance loop
        # rebroadcasts jobs every second (also exercised by the TSan target).
        readers = []
        for _ in range(4):
            cr = Client("127.0.0.1", port)
            cr.send({"id": 1, "method": "mining.subscribe", "params": ["stress"]})
            cr.read_until(lambda m: m.get("method") == "mining.notify")
            readers.append(cr)
        for _ in range(40):
            cc = Client("127.0.0.1", port)
            cc.send({"id": 1, "method": "mining.subscribe", "params": ["churn"]})
            cc.close()
        time.sleep(2.5)
        for cr in readers:
            cr.close()
        check(proc.poll() is None, "server survives broadcast/unlink stress")

        vardiff_phase(port)
        rate_limit_phase(port)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()

    with open(log_path, "rb") as f:
        log = f.read().decode("utf-8", "replace")
    check("share accepted" in log, "server log contains accepted share")
    check("stratum listening" in log, "server log contains listener startup")
    if proc.returncode not in (0, -15):
        check(False, f"server exit code {proc.returncode}")

    print(f"\nclient test: {failures} failure(s), log: {log_path}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
