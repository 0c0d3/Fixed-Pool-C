#!/usr/bin/env python3
"""End-to-end share-rate soak for spiral-pool-c.

Starts the pool with a static test template, runs the C load generator for a
soak period, and reports:
  - achieved shares/s (accepted responses) and rejects/errors
  - latency p50/p99/max (client side, send -> matching response)
  - average CPU cores and peak RSS of the pool process
  - thread count of the pool process
  - the pool's own accepted counter via the API (cross-check)

The shares are mined for real at a tiny difficulty: the pool-side cost of a
share (one SHA256d + target compare) does not depend on difficulty, so the
measured rate is the rate the pool would validate at any difficulty. What the
test does NOT reproduce is the miner's hash search (documented in
docs/EHS-DESIGN.md).

Usage:
  load_test.py --server build/spiral-pool --loadgen build/loadgen
               [--conns 72] [--rate 3550] [--duration 60] [--tag baseline]
               [--outdir evidence/ehs] [--log-level warn] [--keep]
"""

import argparse
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

CB1 = ("0100000001000000000000000000000000000000000000000000000000000000"
       "0000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c")
CB2 = ("ffffffff01e8030000000000001976a91400000000000000000000000000000000"
       "000000000088ac00000000")
BRANCH = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"

CONFIG = """\
version: 1
global:
  log_level: {log_level}
  log_format: text
  api_enabled: true
  api_port: {api_port}
  api_bind_address: "127.0.0.1"
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_load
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
          enabled: {vardiff}
          minDiff: 0.000000001
          maxDiff: 1
          targetTime: 10
          retargetTime: 30
      connection:
        maxConnections: 4096
        maxConnectionsPerIP: 4096
        timeout: 300s
{rate_limit}      ioThreads: {io_threads}
      job_rebroadcast: 10s
      banning:
        enabled: false
    test_template:
      job_id: job-load
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
      merkle:
        - "{branch}"
      version: "20000000"
      nbits: "1d00ffff"
      ntime: "65b00000"
"""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def wait_port(port, proc, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"server exited early (rc={proc.returncode})")
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=0.5)
            s.close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"server did not listen on {port}")


CLK_TCK = os.sysconf("SC_CLK_TCK")


def proc_snapshot(pid):
    """Returns (cpu_seconds, rss_kb, threads)."""
    try:
        with open(f"/proc/{pid}/stat", "rb") as f:
            fields = f.read().rsplit(b")", 1)[1].split()
        utime = int(fields[11])
        stime = int(fields[12])
        threads = int(fields[17])
        rss_pages = int(fields[21])
        with open(f"/proc/{pid}/status", "rb") as f:
            rss_kb = 0
            for line in f:
                if line.startswith(b"VmRSS:"):
                    rss_kb = int(line.split()[1])
        del rss_pages
        return (utime + stime) / CLK_TCK, rss_kb, threads
    except (OSError, IndexError, ValueError):
        return None


def api_stats(api_port):
    try:
        with urllib.request.urlopen(
                f"http://127.0.0.1:{api_port}/api/stats", timeout=3) as r:
            data = json.load(r)
        return {
            "accepted": data.get("accepted"),
            "rejected": data.get("rejected"),
            "connections": data.get("connections"),
        }
    except Exception as exc:  # noqa: BLE001 - diagnostics only
        return {"error": str(exc)}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--loadgen", required=True)
    ap.add_argument("--conns", type=int, default=72)
    ap.add_argument("--rate", type=float, default=3550.0)
    ap.add_argument("--duration", type=float, default=60.0)
    ap.add_argument("--warmup", type=float, default=1.0)
    ap.add_argument("--tag", default="run")
    ap.add_argument("--outdir", default="")
    ap.add_argument("--log-level", default="warn")
    ap.add_argument("--rate-limit", type=int, default=0,
                    help="per-session messages/s (0 = pool default)")
    ap.add_argument("--io-threads", type=int, default=1)
    ap.add_argument("--vardiff", choices=["true", "false"], default="false")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    server = os.path.abspath(args.server)
    loadgen = os.path.abspath(args.loadgen)
    workdir = tempfile.mkdtemp(prefix=f"spiral-load-{args.tag}-")
    cfg_path = os.path.join(workdir, "pool.yaml")
    log_path = os.path.join(workdir, "pool.log")
    port = free_port()
    api_port = free_port()
    rate_limit = (f"        rateLimit: {args.rate_limit}\n"
                  if args.rate_limit > 0 else "")
    with open(cfg_path, "w") as f:
        f.write(CONFIG.format(log_level=args.log_level, api_port=api_port,
                              port=port, vardiff=args.vardiff,
                              rate_limit=rate_limit,
                              io_threads=args.io_threads, cb1=CB1, cb2=CB2,
                              branch=BRANCH))
    logf = open(log_path, "wb")
    proc = subprocess.Popen([server, "-config", cfg_path],
                            stdout=logf, stderr=logf)
    result = {"tag": args.tag, "conns": args.conns, "rate_target": args.rate,
              "duration": args.duration}
    try:
        wait_port(port, proc)
        base = proc_snapshot(proc.pid)
        if base is None:
            raise RuntimeError("cannot read /proc for the pool")
        py = subprocess.Popen(
            [loadgen, "--port", str(port), "--conns", str(args.conns),
             "--rate", str(args.rate), "--duration", str(args.duration),
             "--warmup", str(args.warmup), "--worker-prefix", "load"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        peak_rss = 0
        max_threads = 0
        lg_cpu = 0.0
        lg_base = proc_snapshot(py.pid)
        lg_last = lg_base
        t0 = time.time()
        while py.poll() is None:
            snap = proc_snapshot(proc.pid)
            if snap is not None:
                peak_rss = max(peak_rss, snap[1])
                max_threads = max(max_threads, snap[2])
            lsnap = proc_snapshot(py.pid)
            if lsnap is not None:
                lg_last = lsnap
            time.sleep(0.2)
        out, err = py.communicate(timeout=30)
        elapsed = time.time() - t0
        end = proc_snapshot(proc.pid)
        if lg_base is not None and lg_last is not None:
            lg_cpu = lg_last[0] - lg_base[0]
        if err.strip():
            print(f"loadgen stderr: {err.strip()}", file=sys.stderr)
        lg = {}
        for line in out.splitlines():
            line = line.strip()
            if line.startswith("{"):
                lg = json.loads(line)
        result.update({
            "loadgen": lg,
            "pool_cpu_s": round((end[0] - base[0]) if end else -1, 3),
            "pool_cores_avg": round(((end[0] - base[0]) / elapsed)
                                    if end and elapsed > 0 else -1, 3),
            "loadgen_cpu_s": round(lg_cpu, 3),
            "loadgen_cores_avg": round(lg_cpu / elapsed if elapsed > 0 else -1, 3),
            "pool_rss_peak_kb": peak_rss,
            "pool_threads_max": max_threads,
            "wall_s": round(elapsed, 3),
            "api": api_stats(api_port),
        })
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        logf.close()

    log = open(log_path, "rb").read().decode("utf-8", "replace")
    result["pool_log_rejects"] = log.count("share rejected")
    result["pool_log_accepted"] = log.count("share accepted")
    if not args.keep:
        result["workdir"] = workdir

    line = json.dumps(result, sort_keys=True)
    print(line)
    if args.outdir:
        os.makedirs(args.outdir, exist_ok=True)
        with open(os.path.join(args.outdir, f"{args.tag}.json"), "w") as f:
            f.write(line + "\n")
        with open(os.path.join(args.outdir, f"{args.tag}.log"), "w") as f:
            f.write(log)
    if proc.returncode not in (0, -15):
        print(f"pool exited with {proc.returncode}", file=sys.stderr)
        return 1
    lg = result.get("loadgen") or {}
    if lg.get("errors", 1) != 0 or lg.get("rejected", 1) != 0:
        print(f"load had errors/rejects: {lg}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
