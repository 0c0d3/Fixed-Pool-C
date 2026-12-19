#!/usr/bin/env python3
"""API regressions for SPC-02 (fail-closed bind), SPC-13 (token + CORS) and
SPC-21 (dashboard symlinks / size)."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

failures = 0

CB1 = ("0100000001000000000000000000000000000000000000000000000000000000"
       "0000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c")
CB2 = ("ffffffff01e8030000000000001976a91400000000000000000000000000000000"
       "000000000088ac00000000")

CONFIG = """\
version: 1
global:
  log_level: debug
  api_enabled: true
  api_port: {api_port}
  api_bind_address: "{bind}"
  api_token: "{token}"
  api_cors_origin: "{cors}"
  dashboard_dir: {dash}
database:
  enabled: false
coins:
  - symbol: XEC
    pool_id: xec_api
    enabled: true
    stratum:
      port: {port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
      connection:
        maxConnections: 8
    test_template:
      job_id: job-api
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "{cb1}"
      coinb2: "{cb2}"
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


def write_config(workdir, bind, token="", cors="", dash=None):
    cfg = os.path.join(workdir, "pool.yaml")
    with open(cfg, "w") as f:
        f.write(CONFIG.format(api_port=free_port(), bind=bind, token=token, cors=cors,
                              dash=dash or workdir, port=free_port(), cb1=CB1, cb2=CB2))
    return cfg


def start(server, cfg, logpath):
    logf = open(logpath, "wb")
    proc = subprocess.Popen([server, "-config", cfg], stdout=logf, stderr=logf)
    return proc, logf


def wait_api(port, proc, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=0.3)
            s.close()
            return True
        except OSError:
            if proc.poll() is not None:
                return False
            time.sleep(0.1)
    return False


def get(url, headers=None, method="GET"):
    req = urllib.request.Request(url, headers=headers or {}, method=method)
    try:
        with urllib.request.urlopen(req, timeout=5) as resp:
            return resp.status, resp.read(), dict(resp.headers)
    except urllib.error.HTTPError as e:
        return e.code, e.read(), dict(e.headers)
    except OSError as e:
        return None, str(e).encode(), {}


def main():
    if len(sys.argv) != 2:
        print("usage: api_test.py <path-to-spiral-pool>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    workdir = tempfile.mkdtemp(prefix="spiral-pool-c-api-")

    # --- SPC-02: non-IPv4 bind must fail closed, not fall back to 0.0.0.0 ---
    cfg = write_config(workdir, "::1")
    logpath = os.path.join(workdir, "invalid.log")
    proc, logf = start(server, cfg, logpath)
    try:
        rc = proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.terminate()
        rc = proc.wait(timeout=10)
    logf.close()
    log = open(logpath, "rb").read().decode("utf-8", "replace")
    check(rc != 0, "invalid api_bind_address exits with error")
    check("not an IPv4 address" in log, "invalid bind reports an explicit error")

    # --- SPC-13/21: valid bind, no token, no CORS ---
    dash = os.path.join(workdir, "dash")
    os.makedirs(dash, exist_ok=True)
    with open(os.path.join(dash, "dashboard.html"), "w") as f:
        f.write("<html>ok</html>")
    try:
        os.symlink("/etc/passwd", os.path.join(dash, "secret.txt"))
        have_symlink = True
    except OSError:
        have_symlink = False
    api_port = free_port()
    stratum_port = free_port()
    cfg = write_config(workdir, "127.0.0.1", dash=dash)
    # rewrite with a fixed api port
    with open(cfg, "w") as f:
        f.write(CONFIG.format(api_port=api_port, bind="127.0.0.1", token="", cors="",
                              dash=dash, port=stratum_port, cb1=CB1, cb2=CB2))
    logpath = os.path.join(workdir, "plain.log")
    proc, logf = start(server, cfg, logpath)
    try:
        check(wait_api(api_port, proc), "API listens on configured IPv4 address")
        status, body, headers = get(f"http://127.0.0.1:{api_port}/api/pools")
        check(status == 200, "GET /api/pools without token -> 200")
        try:
            pools = json.loads(body).get("pools") or [{}]
            check(pools[0].get("explorerUrl") == "https://explorer.e.cash/",
                  "/api/pools exposes the default XEC explorer URL")
        except ValueError:
            check(False, "/api/pools returns JSON")
        check("Access-Control-Allow-Origin" not in headers,
              "no CORS header by default")
        status, _, _ = get(f"http://127.0.0.1:{api_port}/health")
        check(status == 200, "GET /health public")
        status, _, _ = get(f"http://127.0.0.1:{api_port}/live")
        check(status == 200, "GET /live public")
        status, _, _ = get(f"http://127.0.0.1:{api_port}/ready")
        check(status == 200, "GET /ready public")
        status, body, _ = get(f"http://127.0.0.1:{api_port}/metrics")
        text = body.decode("utf-8", "replace")
        check(status == 200 and "sp_shares_total{" in text and
              "sp_job_age_seconds{" in text and "sp_rpc_up{" in text,
              "GET /metrics exposes Prometheus metrics")
        lines_ok = all(" " in line for line in text.splitlines()
                       if line and not line.startswith("#"))
        check(lines_ok, "/metrics lines are name/labels/value")
        status, body, _ = get(f"http://127.0.0.1:{api_port}/dashboard.html")
        check(status == 200 and b"ok" in body, "dashboard file served")
        if have_symlink:
            status, _, _ = get(f"http://127.0.0.1:{api_port}/secret.txt")
            check(status == 404, "dashboard symlink is not served")
        # json-c accepts invalid UTF-8 in a worker name; the API must still
        # emit valid UTF-8 JSON (PostgreSQL and the dashboard assume it).
        sess = socket.create_connection(("127.0.0.1", stratum_port), timeout=5)
        try:
            sess.sendall(b'{"id":1,"method":"mining.subscribe","params":["utf8"]}\n')
            sess.sendall(b'{"id":2,"method":"mining.authorize","params":["w\xff\xfe","x"]}\n')
            time.sleep(0.3)
            status, body, _ = get(f"http://127.0.0.1:{api_port}/api/users")
            try:
                json.loads(body.decode("utf-8"))
                utf8_ok = True
            except (UnicodeDecodeError, json.JSONDecodeError):
                utf8_ok = False
            check(status == 200 and utf8_ok,
                  "/api/users is valid UTF-8 JSON with a non-UTF-8 worker name")
        finally:
            sess.close()
    finally:
        proc.terminate()
        proc.wait(timeout=10)
        logf.close()

    # --- SPC-13: token auth + explicit CORS ---
    api_port = free_port()
    cfg = write_config(workdir, "127.0.0.1", token="s3cret",
                       cors="http://dash.example", dash=dash)
    with open(cfg, "w") as f:
        f.write(CONFIG.format(api_port=api_port, bind="127.0.0.1", token="s3cret",
                              cors="http://dash.example", dash=dash, port=free_port(),
                              cb1=CB1, cb2=CB2))
    logpath = os.path.join(workdir, "token.log")
    proc, logf = start(server, cfg, logpath)
    try:
        check(wait_api(api_port, proc), "API listens with token configured")
        base = f"http://127.0.0.1:{api_port}"
        status, _, _ = get(base + "/api/pools")
        check(status == 401, "missing token -> 401")
        status, _, headers = get(base + "/api/pools", {"X-API-Key": "s3cret"})
        check(status == 200, "X-API-Key token -> 200")
        check(headers.get("Access-Control-Allow-Origin") == "http://dash.example",
              "CORS echoes the configured origin")
        status, _, _ = get(base + "/api/pools",
                          {"Authorization": "Bearer s3cret"})
        check(status == 200, "Bearer token -> 200")
        status, _, _ = get(base + "/api/pools", {"X-API-Key": "wrong"})
        check(status == 401, "wrong token -> 401")
        # A browser CORS preflight never carries credentials: it must be
        # answered (204 + allow headers) even with a token configured.
        status, _, headers = get(base + "/api/pools",
                                 {"Origin": "http://dash.example",
                                  "Access-Control-Request-Method": "GET",
                                  "Access-Control-Request-Headers": "x-api-key"},
                                 method="OPTIONS")
        check(status == 204, "CORS preflight without token -> 204")
        check(headers.get("Access-Control-Allow-Methods") == "GET, OPTIONS",
              "preflight advertises methods")
        check(headers.get("Access-Control-Allow-Headers") is not None,
              "preflight advertises headers")
        check(headers.get("Access-Control-Allow-Origin") == "http://dash.example",
              "preflight echoes the configured origin")
        status, _, _ = get(base + "/health")
        check(status == 200, "health stays public with token enabled")
    finally:
        proc.terminate()
        proc.wait(timeout=10)
        logf.close()

    print(f"\napi test: {failures} failure(s), workdir: {workdir}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
