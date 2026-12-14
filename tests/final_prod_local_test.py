#!/usr/bin/env python3
"""Local dry-run tests of tests/final_prod_cutover.sh (no sudo, no production).

Covers all four coins (only the selected coin is disabled, the rest untouched,
backup + rollback block + no secret leaks) plus the auxiliary modes: health
check with mocked coin APIs, panel unit stop/restore with a mocked systemctl,
port retry diagnostics, and the missing TLS key abort.
"""

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PROJECT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(PROJECT, "tests", "final_prod_cutover.sh")
COINS = ("DGB", "BTC", "BCH", "XEC")
failures = 0
SECRETS = ["rpc-secret-pass", "db-secret-pass", "D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z"]


def check(cond, what):
    global failures
    if cond:
        print(f"PASS {what}")
    else:
        print(f"FAIL {what}")
        failures += 1


CONFIG = """\
version: 1
global:
  api_port: 4000
  api_enabled: false
database:
  host: localhost
  port: 5432
  user: dbtest
  password: "db-secret-pass"
  database: sp_test
coins:
  - symbol: DGB
    pool_id: dgb_mainnet
    enabled: true
    address: "D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z"
    stratum:
      port: 3335
      port_v2: 6335
      port_tls: 3445
    nodes:
      - id: primary
        host: 127.0.0.1
        port: 14022
        user: rpcuser
        password: "rpc-secret-pass"
  - symbol: BTC
    pool_id: btc_mainnet
    enabled: true
    address: "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4"
    stratum:
      port: 3334
  - symbol: BCH
    pool_id: bch_mainnet
    enabled: true
    address: "bitcoincash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvcnueldtz"
    stratum:
      port: 3333
  - symbol: XEC
    pool_id: xec_mainnet
    enabled: true
    address: "ecash:qqqqzqsrqszsvpcgpy9qkrqdpc83qygjzvp7gjyhd4"
    stratum:
      port: 3336
"""


def enabled_of(text, coin):
    inside = False
    for line in text.splitlines():
        if line.strip().startswith("- symbol:"):
            inside = line.split(":", 1)[1].strip().upper() == coin
            continue
        if inside and line.strip().startswith("enabled:"):
            return line.split(":", 1)[1].strip().lower() == "true"
    return None


def make_sandbox():
    d = tempfile.mkdtemp(prefix="spiral-cutover-dry-")
    cfg = os.path.join(d, "config-prod.yaml")
    with open(cfg, "w") as f:
        f.write(CONFIG)
    cert = os.path.join(d, "cert.pem")
    key = os.path.join(d, "key.pem")
    for path in (cert, key):
        with open(path, "w") as f:
            f.write("dummy")
    return d, cfg, cert, key


def base_env(sandbox, cert, key):
    env = os.environ.copy()
    env.update({"SP_CUTOVER_DRY_RUN": "1", "SP_CUTOVER_BASE_DIR": sandbox,
                "SP_SERVICE_USER": "e", "SP_SERVICE_GROUP": "e",
                "SP_C_TLS_CERT": cert, "SP_C_TLS_KEY": key})
    return env


def run(env, *args, timeout=180):
    proc = subprocess.run(["bash", SCRIPT, *args], env=env, cwd=PROJECT,
                          capture_output=True, text=True, timeout=timeout)
    return proc, proc.stdout + proc.stderr


class HealthHandler(BaseHTTPRequestHandler):
    payload = {}

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        if self.path != "/api/stats":
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        data = json.dumps(self.payload).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


class AnyHandler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        data = json.dumps({"pools": [{"id": "dgb",
                                     "poolStats": {"blockHeight": 1}}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def start_any():
    srv = ThreadingHTTPServer(("127.0.0.1", 0), AnyHandler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, srv.server_address[1]


def start_health(payload):
    handler = type("H", (HealthHandler,), {"payload": payload})
    srv = ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, srv.server_address[1]


def main():
    evidence = []

    # ---- 1. dry-run for each coin -------------------------------------
    for coin in COINS:
        sandbox, cfg, cert, key = make_sandbox()
        try:
            env = base_env(sandbox, cert, key)
            proc, out = run(env, "--coin", coin)
            print(out)
            check(proc.returncode == 0, f"{coin}: dry-run exits 0")
            check(f"cutover {coin}: Go -> C (dry-run)" in out,
                  f"{coin}: header names the coin")
            with open(cfg) as f:
                edited = f.read()
            check(enabled_of(edited, coin) is False, f"{coin}: selected coin disabled")
            for other in COINS:
                if other != coin:
                    check(enabled_of(edited, other) is True,
                          f"{coin}: {other} still enabled")
            check("ROLLBACK" in out, f"{coin}: rollback block printed")
            check((os.stat(cfg).st_mode & 0o777) == 0o640,
                  f"{coin}: config mode 640 after edit")
            backups = []
            for root, _dirs, files in os.walk(sandbox):
                for name in files:
                    if name == "config-prod.yaml" and root != sandbox:
                        backups.append(os.path.join(root, name))
            check(len(backups) == 1, f"{coin}: config backed up")
            if backups:
                with open(backups[0]) as f:
                    check(enabled_of(f.read(), coin) is True,
                          f"{coin}: backup still has the coin enabled")
            for secret in SECRETS:
                check(secret not in out, f"{coin}: no leak of {secret[:8]}...")
            evidence.append(f"===== dry-run {coin} =====\n{out}")
        finally:
            shutil.rmtree(sandbox, ignore_errors=True)

    # ---- 1a. another coin already cut over must not abort -------------
    sandbox, cfg, cert, key = make_sandbox()
    sleeper = None
    api_srv = None
    try:
        env = base_env(sandbox, cert, key)
        lines = []
        inside = False
        for line in open(cfg).read().splitlines(keepends=True):
            if line.strip().startswith("- symbol:"):
                inside = line.split(":", 1)[1].strip().upper() == "DGB"
            if inside and line.strip().startswith("enabled:"):
                line = line.replace("true", "false")
            lines.append(line)
        with open(cfg, "w") as f:
            f.writelines(lines)
        os.makedirs(os.path.join(sandbox, "c-state"), exist_ok=True)
        sleeper = subprocess.Popen(["sleep", "30"])
        with open(os.path.join(sandbox, "c-state", "dgb.pid"), "w") as f:
            f.write(str(sleeper.pid))
        api_srv, api_port = start_any()
        env["SP_DGB_API_PORT"] = str(api_port)
        proc, out = run(env, "--coin", "BTC")
        print(out)
        evidence.append("===== BTC cut with DGB already on C =====\n" + out)
        check(proc.returncode == 0, "cutting BTC with DGB already on C does not abort")
        check("DGB already served by pool C" in out,
              "DGB already-cut-over is reported")
        check("BTC enabled=true -> false" in out or "BTC enabled=false" in out,
              "BTC is disabled in the plan")
    finally:
        if sleeper is not None:
            sleeper.terminate()
            sleeper.wait()
        if api_srv is not None:
            api_srv.shutdown()
            api_srv.server_close()
        shutil.rmtree(sandbox, ignore_errors=True)

    # negative: a disabled coin with no C pool must abort
    sandbox, cfg, cert, key = make_sandbox()
    try:
        env = base_env(sandbox, cert, key)
        lines = []
        inside = False
        for line in open(cfg).read().splitlines(keepends=True):
            if line.strip().startswith("- symbol:"):
                inside = line.split(":", 1)[1].strip().upper() == "DGB"
            if inside and line.strip().startswith("enabled:"):
                line = line.replace("true", "false")
            lines.append(line)
        with open(cfg, "w") as f:
            f.writelines(lines)
        proc, out = run(env, "--coin", "BTC")
        check(proc.returncode != 0 and "no C pool is serving it" in out,
              "disabled coin without a C pool aborts")
    finally:
        shutil.rmtree(sandbox, ignore_errors=True)

    # ---- 1b. already-cut-over detection -------------------------------
    sandbox, cfg, cert, key = make_sandbox()
    try:
        env = base_env(sandbox, cert, key)
        text = open(cfg).read()
        lines = []
        inside = False
        for line in text.splitlines(keepends=True):
            if line.strip().startswith("- symbol:"):
                inside = line.split(":", 1)[1].strip().upper() == "DGB"
            if inside and line.strip().startswith("enabled:"):
                line = line.replace("true", "false")
            lines.append(line)
        with open(cfg, "w") as f:
            f.writelines(lines)
        proc, out = run(env, "--coin", "DGB")
        print(out)
        evidence.append("===== already disabled =====\n" + out)
        check(proc.returncode == 0 and "already disabled" in out,
              "already-disabled coin is detected without breaking")

        with open(cfg, "w") as f:
            f.write(CONFIG)
        os.makedirs(os.path.join(sandbox, "c-state"), exist_ok=True)
        sleeper = subprocess.Popen(["sleep", "30"])
        with open(os.path.join(sandbox, "c-state", "dgb.pid"), "w") as f:
            f.write(str(sleeper.pid))
        proc2, out2 = run(env, "--coin", "DGB")
        sleeper.terminate()
        sleeper.wait()
        print(out2)
        evidence.append("===== already running =====\n" + out2)
        check(proc2.returncode == 0 and "already cut over" in out2,
              "already-running C pool is detected without breaking")
    finally:
        shutil.rmtree(sandbox, ignore_errors=True)

    # ---- 2. auxiliary modes (mocked APIs/panel/ports) ------------------
    sandbox, cfg, cert, key = make_sandbox()
    extra = []
    try:
        env = base_env(sandbox, cert, key)
        servers = []

        # health check with mocked per-coin APIs
        health_env = dict(env)
        health_env.update({"SP_GO_HEALTH_TIMEOUT": "8", "SP_GO_HEALTH_INTERVAL": "1"})
        for coin, payload in (("BTC", {"synced": True, "block_height": 100}),
                              ("BCH", {"synced": True, "block_height": 100}),
                              ("XEC", {"synced": True, "block_height": 100})):
            srv, port = start_health(payload)
            servers.append(srv)
            health_env[f"SP_{coin}_API_PORT"] = str(port)
        health, health_out = run(health_env, "--coin", "DGB", "--health-only")
        print(health_out)
        extra.append("===== health-only =====\n" + health_out)
        check(health.returncode == 0, "health check passes with mocked coin APIs")
        check("synced=true" in health_out, "health check parses synced/height")
        check("global API disabled" in health_out,
              "api_enabled=false skips the global endpoint")
        for srv in servers:
            srv.shutdown()
            srv.server_close()
        servers.clear()

        bad_env = dict(env)
        bad_env.update({"SP_GO_HEALTH_TIMEOUT": "4", "SP_GO_HEALTH_INTERVAL": "1"})
        for coin, payload in (("BTC", {"synced": False, "block_height": 0}),
                              ("BCH", {"synced": True, "block_height": 100}),
                              ("XEC", {"synced": True, "block_height": 100})):
            srv, port = start_health(payload)
            servers.append(srv)
            bad_env[f"SP_{coin}_API_PORT"] = str(port)
        bad_health, bad_health_out = run(bad_env, "--coin", "DGB", "--health-only")
        print(bad_health_out)
        extra.append("===== health-only (unhealthy BTC) =====\n" + bad_health_out)
        check(bad_health.returncode != 0, "unhealthy coin API fails the check")
        check("BTC: unhealthy" in bad_health_out,
              "unhealthy coin is named in the output")
        for srv in servers:
            srv.shutdown()
            srv.server_close()
        servers.clear()

        # panel unit stop/restore with a mocked systemctl
        def real_ui_active():
            return subprocess.run(["systemctl", "is-active", "--quiet",
                                   "dgbstratum-ui.service"],
                                  capture_output=True).returncode == 0

        real_before = real_ui_active()
        ui_active = os.path.join(sandbox, "ui-active")
        ui_log = os.path.join(sandbox, "systemctl.log")
        fake = os.path.join(sandbox, "systemctl")
        open(ui_active, "w").close()
        with open(fake, "w") as f:
            f.write(f"""#!/usr/bin/env bash
echo "$*" >> "{ui_log}"
case "$1" in
  is-active) [ -f "{ui_active}" ] && exit 0 || exit 3 ;;
  is-enabled) echo enabled; exit 0 ;;
  stop) rm -f "{ui_active}"; exit 0 ;;
  start) touch "{ui_active}"; exit 0 ;;
  *) exit 0 ;;
esac
""")
        os.chmod(fake, 0o755)
        ui_env = dict(env)
        ui_env.update({"SP_SYSTEMCTL": fake,
                       "SP_PANEL_SERVICE": "dgbstratum-ui.service"})
        ui, ui_out = run(ui_env, "--coin", "DGB", "--ui-only")
        print(ui_out)
        extra.append("===== ui-only (active) =====\n" + ui_out)
        if os.path.exists(ui_log):
            extra.append("systemctl calls:\n" + open(ui_log).read())
        check(ui.returncode == 0, "ui-only exits 0")
        check("stopping dgbstratum-ui.service" in ui_out, "active UI unit is stopped")
        check("restoring dgbstratum-ui.service" in ui_out, "UI unit is restored")
        check(os.path.exists(ui_active), "UI unit active state restored")
        seq = open(ui_log).read().splitlines() if os.path.exists(ui_log) else []
        check(any(l.startswith("stop ") for l in seq) and
              any(l.startswith("start ") for l in seq), "stop then start recorded")
        check(real_ui_active() == real_before,
              "real dgbstratum-ui.service untouched")

        os.unlink(ui_active)
        os.unlink(ui_log)
        ui2, ui2_out = run(ui_env, "--coin", "DGB", "--ui-only")
        extra.append("===== ui-only (inactive) =====\n" + ui2_out)
        check(ui2.returncode == 0 and "is not active" in ui2_out and
              "restoring dgbstratum-ui.service" not in ui2_out,
              "inactive UI unit is not restarted")

        # C-shaped API response for a coin already served by the C pool
        servers3 = []
        try:
            cenv = dict(env)
            cenv.update({"SP_GO_HEALTH_TIMEOUT": "6", "SP_GO_HEALTH_INTERVAL": "1"})
            for coin, payload in (
                    ("DGB", {"pools": [{"id": "dgb",
                                        "poolStats": {"blockHeight": 123}}]}),
                    ("BCH", {"synced": True, "block_height": 100}),
                    ("XEC", {"synced": True, "block_height": 100})):
                srv, port = start_health(payload)
                servers3.append(srv)
                cenv[f"SP_{coin}_API_PORT"] = str(port)
            r3, r3_out = run(cenv, "--coin", "BTC", "--health-only")
            print(r3_out)
            extra.append("===== health-only (DGB served by C) =====\n" + r3_out)
            check(r3.returncode == 0 and "C pool blockHeight=123" in r3_out,
                  "health check accepts the C pool API shape")
        finally:
            for srv in servers3:
                srv.shutdown()
                srv.server_close()

        # port retry: frees after ~2.5s -> continues
        held = socket.socket()
        held.bind(("127.0.0.1", 0))
        held.listen(1)
        held_port = held.getsockname()[1]

        def release_held():
            time.sleep(2.5)
            held.close()

        threading.Thread(target=release_held, daemon=True).start()
        retry, retry_out = run(ui_env, "--port-check-only", str(held_port))
        extra.append("===== port-check-only (frees) =====\n" + retry_out)
        check(retry.returncode == 0 and "port check" in retry_out,
              "port freed after a few seconds continues the cutover")

        held2 = socket.socket()
        held2.bind(("127.0.0.1", 0))
        held2.listen(1)
        held2_port = held2.getsockname()[1]
        busy_env = dict(ui_env)
        busy_env.update({"SP_PORT_WAIT_SECONDS": "2", "SP_PORT_KILL_RETRY": "1"})
        busy, busy_out = run(busy_env, "--port-check-only", str(held2_port))
        held2.close()
        extra.append("===== port-check-only (busy) =====\n" + busy_out)
        check(busy.returncode != 0 and "still busy" in busy_out,
              "port kept busy fails with the holder diagnostics")

        # missing TLS key aborts early
        bad_tls = dict(env)
        bad_tls["SP_C_TLS_KEY"] = os.path.join(sandbox, "missing.key")
        bad, bad_out = run(bad_tls, "--coin", "DGB")
        extra.append("===== missing TLS key =====\n" + bad_out)
        check(bad.returncode != 0, "missing TLS key aborts the cutover")
        check("TLS file not readable" in bad_out,
              "missing TLS key reports the exact reason")
    finally:
        shutil.rmtree(sandbox, ignore_errors=True)

    evdir = os.path.join(PROJECT, "evidence", "cutover")
    os.makedirs(evdir, exist_ok=True)
    with open(os.path.join(evdir, "dry-run.log"), "w") as f:
        f.write("\n".join(evidence + extra))
    print(f"\ncutover dry-run test: {failures} failure(s), "
          f"evidence: {evdir}/dry-run.log")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
