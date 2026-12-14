#!/usr/bin/env python3
"""Local test of tests/dgb_parallel_test.sh + stop script against a mock node.

Runs as non-root with SP_DGB_ALLOW_NONROOT=1, a synthetic production config,
a self-signed TLS cert and ephemeral ports. Verifies the three listeners
(V1/TLS/V2), one V1 share, one SV2 share, and that the stop script cleans up.
"""

import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import ThreadingHTTPServer

PROJECT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(PROJECT, "tests"))
from real_node_local_test import MockNode  # noqa: E402

failures = 0
WALLET = "D597kHXGdkwkryF9oGhz9Bp1ypTpD1u99Z"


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


def parse_state(path):
    state = {}
    with open(path) as f:
        for line in f:
            line = line.strip()
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            if v.startswith("'") and v.endswith("'"):
                v = v[1:-1].replace("'\\''", "'")
            elif v.startswith('"') and v.endswith('"'):
                v = v[1:-1]
            else:
                v = v.replace("\\ ", " ").replace("\\\\", "\\")
            state[k] = v
    return state


def main():
    if len(sys.argv) != 4:
        print("usage: dgb_parallel_local_test.py <spiral-pool> <sv2_client> "
              "<sv2_pubkey>", file=sys.stderr)
        return 2
    server = os.path.abspath(sys.argv[1])
    sv2_client = os.path.abspath(sys.argv[2])
    pubkey_tool = os.path.abspath(sys.argv[3])

    mock = ThreadingHTTPServer(("127.0.0.1", 0), MockNode)
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    rpc_port = mock.server_address[1]

    workdir = tempfile.mkdtemp(prefix="spiral-dgb-local-")
    prod_cfg = os.path.join(workdir, "config-prod.yaml")
    cert = os.path.join(workdir, "cert.pem")
    key = os.path.join(workdir, "key.pem")
    log = os.path.join(workdir, "pool.log")
    state = os.path.join(workdir, "pool.state")
    with open(prod_cfg, "w") as f:
        f.write(f"""\
version: 1
coins:
  - symbol: DGB
    pool_id: dgb_mock
    enabled: true
    address: "{WALLET}"
    stratum:
      port: 3333
      extranonce2_size: 8
      difficulty:
        initial: 1.0
    nodes:
      - id: primary
        host: 127.0.0.1
        port: {rpc_port}
        user: mockuser
        password: "mock-pass"
        priority: 0
""")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1",
                    "-subj", "/CN=localhost"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    env = os.environ.copy()
    env.update({
        "SP_DGB_ALLOW_NONROOT": "1",
        "SP_DGB_CONFIG": prod_cfg,
        "SP_DGB_BIN": server,
        "SP_DGB_STRATUM_PORT": str(free_port()),
        "SP_DGB_TLS_PORT": str(free_port()),
        "SP_DGB_V2_PORT": str(free_port()),
        "SP_DGB_API_PORT": str(free_port()),
        "SP_DGB_TLS_CERT": cert,
        "SP_DGB_TLS_KEY": key,
        "SP_DGB_LOG": log,
        "SP_DGB_STATE": state,
        "SP_DGB_SKIP_PROD_CHECK": "1",
        "SP_DGB_PUBKEY_TOOL": pubkey_tool,
    })

    output = []
    try:
        start = subprocess.run(["bash", os.path.join(PROJECT, "tests",
                                                    "dgb_parallel_test.sh")],
                               env=env, cwd=PROJECT, capture_output=True, text=True,
                               timeout=120)
        output.append(start.stdout + start.stderr)
        print(start.stdout + start.stderr)
        check(start.returncode == 0, "start script exits 0")
        check("stratum+tcp://" in start.stdout, "instructions show V1 URL")
        check("stratum+ssl://" in start.stdout, "instructions show TLS URL")
        check("stratum+v2://" not in start.stdout,
              "V2 uses the published stratum2+tcp syntax, not stratum+v2")
        m = re.search(r"stratum2\+tcp://\S+", start.stdout)
        local_url = None
        check(m is not None, "instructions show stratum2+tcp V2 URL")
        if m is not None:
            url = m.group(0)
            check(re.search(r"/[0-9a-f]{64}$", url) is not None,
                  "V2 URL carries the 64-hex authority pubkey path")
            check("<authority-pubkey-hex>" not in url,
                  "authority pubkey was derived (no placeholder)")
            local_url = re.sub(r"//[^/:]+:", "//127.0.0.1:", url, count=1)
            print(f"V2 URL for local test: {local_url}")

        if start.returncode == 0:
            st = parse_state(state)
            pool_cfg = st["POOL_CONFIG"]
            api_port = int(st["API_PORT"])
            v1_port = int(st["STRATUM_PORT"])
            v2_port = int(st["V2_PORT"])

            v1 = subprocess.run(
                [sys.executable, os.path.join(PROJECT, "tests", "real_node_client.py"),
                 "--host", "127.0.0.1", "--port", str(v1_port),
                 "--pool-config", pool_cfg, "--pool-id", st["POOL_ID"],
                 "--api-port", str(api_port)],
                capture_output=True, text=True, timeout=180,
                env={**os.environ, "SP_MINER_PASSWORD": "x;d=100000"})
            output.append(v1.stdout + v1.stderr)
            print(v1.stdout.strip())
            check(v1.returncode == 0, "V1 share accepted through the parallel script")

            if local_url is None:
                check(False, "SV2 share accepted on the 6435-style listener")
            else:
                v2 = subprocess.run([sv2_client, "--url", local_url, "--identity",
                                     f"{WALLET}.rig"],
                                    capture_output=True, text=True, timeout=120)
                output.append(v2.stdout + v2.stderr)
                print(v2.stdout.strip())
                check(v2.returncode == 0 and "PASS share accepted" in v2.stdout,
                      "SV2 share accepted on the 6435-style listener")

        stop = subprocess.run(["bash", os.path.join(PROJECT, "tests",
                                                   "dgb_parallel_stop.sh")],
                              env=env, cwd=PROJECT, capture_output=True, text=True,
                              timeout=120)
        output.append(stop.stdout + stop.stderr)
        print(stop.stdout + stop.stderr)
        check(stop.returncode == 0, "stop script exits 0")
        check(not os.path.exists(state), "state file removed")
        check(not os.path.exists(st["WORKDIR"]) if start.returncode == 0 else True,
              "temporary config dir removed")
        check(not os.path.exists(log), "pool log removed by default")
    finally:
        mock.shutdown()
        # keep the mock config for evidence but never leave the run dirs
        evdir = os.path.join(PROJECT, "evidence", "dgb-parallel")
        os.makedirs(evdir, exist_ok=True)
        with open(os.path.join(evdir, "local-run.log"), "w") as f:
            f.write("\n".join(output))
        shutil.rmtree(workdir, ignore_errors=True)

    print(f"\ndgb parallel local test: {failures} failure(s), "
          f"evidence: {PROJECT}/evidence/dgb-parallel/local-run.log")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
