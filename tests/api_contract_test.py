#!/usr/bin/env python3
"""Contract test for the DGB dashboard JSON API.

The key lists are the exact fields /opt/dgbstratum/www/dashboard.html reads in
refresh(). /api/pools keeps the C's own format and is only smoke-checked.
"""

import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

PROJECT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(PROJECT, "tests"))
import client_test as ct  # noqa: E402

failures = 0

STATS_ROOT = ["node", "pool", "block_height", "height", "synced", "hashrate1m",
              "hashrate5m", "hashrate15m", "hashrate1hr", "hashrate6hr",
              "hashrate1d", "hashrate7d", "runtime", "lastupdate", "timestamp",
              "accepted", "bestshare", "pooldiff", "diff", "lastshare", "SPS1m",
              "SPS5m", "SPS15m", "networkhashps", "networkdiff", "version",
              "connections", "workers", "users", "blocksfound", "confirmed",
              "orphaned", "pending", "lastblock", "blocks", "found_blocks"]
NODE_KEYS = ["blocks", "synced", "networkhashps", "difficulty", "subversion",
             "connections"]
POOL_KEYS = ["runtime", "lastupdate", "block_height", "height", "synced",
             "hashrate1m", "hashrate5m", "hashrate15m", "hashrate1hr",
             "hashrate6hr", "hashrate1d", "hashrate7d", "accepted", "rejected",
             "bestshare", "pooldiff", "diff", "lastshare", "SPS1m", "SPS5m",
             "SPS15m", "networkhashps", "networkdiff", "version", "connections",
             "workers", "users", "blocksfound", "confirmed", "orphaned",
             "pending", "lastblock", "blocks", "found_blocks"]
WORKER_KEYS = ["worker", "workername", "user", "username", "hashrate1m",
               "hashrate5m", "hashrate15m", "hashrate1hr", "shares", "accepted",
               "bestshare", "lastshare", "difficulty"]
BLOCK_KEYS = ["height", "block_height", "hash", "worker", "miner", "time",
              "timestamp", "status", "confirmation", "confirmations", "coinbase"]

CONFIG = """\
version: 1
global:
  log_level: warn
  api_enabled: true
  api_port: {api}
  api_bind_address: 127.0.0.1
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_contract
    enabled: true
    stratum:
      port: {v1}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
        allowMinerOverride: true
      connection:
        maxConnections: 16
    test_template:
      job_id: job-contract
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
      merkle:
        - "{branch}"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
      height: 12345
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


def get_json(url):
    with urllib.request.urlopen(url, timeout=5) as resp:
        return json.loads(resp.read())


def check_keys(obj, keys, what):
    missing = [k for k in keys if k not in obj]
    check(not missing, f"{what} has all contract keys" +
          (f" (missing {missing})" if missing else ""))


def main():
    if len(sys.argv) != 2:
        print("usage: api_contract_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    workdir = tempfile.mkdtemp(prefix="spiral-api-contract-")
    cfg = os.path.join(workdir, "pool.yaml")
    log = os.path.join(workdir, "pool.log")
    api_port, v1_port = free_port(), free_port()
    with open(cfg, "w") as f:
        f.write(CONFIG.format(api=api_port, v1=v1_port, cb1=ct.CB1, cb2=ct.CB2,
                              branch=ct.BRANCH))
    logf = open(log, "wb")
    proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)
    try:
        base = f"http://127.0.0.1:{api_port}"
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                urllib.request.urlopen(base + "/health", timeout=0.5).read()
                break
            except OSError:
                time.sleep(0.1)
        else:
            raise RuntimeError("API did not listen")

        # A real miner session: subscribe/authorize and submit one share so
        # workers[] and blocks[] are non-empty.
        c = ct.Client("127.0.0.1", v1_port)
        c.send({"id": 1, "method": "mining.subscribe", "params": ["contract/1.0"]})
        sub = c.read_until(lambda m: m.get("id") == 1)
        en1 = sub["result"][1]
        notify = None
        while notify is None:
            m = c.read_line()
            if m.get("method") == "mining.notify":
                notify = m
        c.send({"id": 2, "method": "mining.authorize",
                "params": ["contract.rig", "x"]})
        c.read_until(lambda m: m.get("id") == 2)
        p = notify["params"]
        job_id, prevh, ntime = p[0], bytes.fromhex(p[1]), int(p[7], 16)
        net_target = ct.target_from_bits(int(p[6], 16))
        nonce = ct.mine(en1, prevh, ntime, 0, net_target, True)
        res = c.request("mining.submit",
                        ["contract.rig", job_id, ct.EN2, f"{ntime:08x}",
                         f"{nonce:08x}"])
        check(res.get("result") is True, "share accepted before API queries")

        blocks = []
        deadline = time.time() + 5
        while time.time() < deadline:
            blocks = get_json(base + "/api/blocks")
            if blocks:
                break
            time.sleep(0.1)

        stats = get_json(base + "/api/stats")
        check(isinstance(stats, dict), "/api/stats is an object")
        check_keys(stats, STATS_ROOT, "/api/stats")
        check_keys(stats.get("node", {}), NODE_KEYS, "/api/stats node")
        check(isinstance(stats.get("pool"), dict), "/api/stats pool is an object")
        check(isinstance(stats.get("block_height"), int) and
              stats["block_height"] == 12345,
              "/api/stats block_height is the job height")
        check(all(isinstance(stats.get(k), (int, float)) for k in
                  ("hashrate1m", "hashrate5m", "hashrate15m", "hashrate1hr",
                   "hashrate6hr", "hashrate1d", "hashrate7d", "SPS1m", "SPS5m",
                   "SPS15m", "runtime", "lastupdate", "timestamp")),
              "/api/stats numeric fields")
        check(stats.get("workers", 0) >= 1, "/api/stats workers >= 1")
        check(isinstance(stats.get("runtime"), int) and
              0 <= stats["runtime"] < 600, "/api/stats runtime is real")
        check(stats.get("blocksfound", 0) >= 1, "/api/stats blocksfound >= 1")
        check(stats.get("lastblock") == 12345,
              "/api/stats lastblock is the recorded block height")
        check(stats["node"]["subversion"].startswith("spiral-pool-c/"),
              "node.subversion falls back without RPC")
        check(stats["node"]["difficulty"] > 0,
              "node.difficulty falls back to the job target")

        users = get_json(base + "/api/users")
        check(isinstance(users, dict), "/api/users is an object")
        check_keys(users, ["pool", "workers"], "/api/users")
        check(isinstance(users["workers"], list) and len(users["workers"]) >= 1,
              "/api/users workers non-empty")
        if users["workers"]:
            check_keys(users["workers"][0], WORKER_KEYS, "/api/users worker")
            check(users["workers"][0]["bestshare"] > 0,
                  "/api/users worker bestshare comes from the share ring")
            check(users["workers"][0]["shares"] >= 1,
                  "/api/users worker shares come from the share ring")

        check(isinstance(blocks, list) and len(blocks) >= 1,
              "/api/blocks is a non-empty array")
        if blocks:
            check_keys(blocks[0], BLOCK_KEYS, "/api/blocks entry")

        pool = get_json(base + "/api/pool")
        check(isinstance(pool, dict), "/api/pool is an object")
        check_keys(pool, POOL_KEYS, "/api/pool")

        pools = get_json(base + "/api/pools")
        check(pools.get("software") == "spiral-stratum" and
              isinstance(pools.get("pools"), list),
              "/api/pools keeps the C's own format")
        c.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()
    print(f"\napi contract test: {failures} failure(s), workdir: {workdir}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
