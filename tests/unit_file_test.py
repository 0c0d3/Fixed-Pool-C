#!/usr/bin/env python3
"""The shipped systemd unit must run as the non-root spiralpool user with the
documented sandbox, and the logrotate snippet must exist (QW-06/QW-14)."""

import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
failures = 0


def check(cond, what):
    global failures
    print(("PASS " if cond else "FAIL ") + what)
    if not cond:
        failures += 1


def main():
    svc_path = os.path.join(ROOT, "units", "spiral-pool-c@.service")
    with open(svc_path) as f:
        svc = f.read()
    check("User=spiralpool" in svc, "unit runs as User=spiralpool")
    check("Group=spiralpool" in svc, "unit runs as Group=spiralpool")
    check("User=root" not in svc, "unit does not run as root")
    check("NoNewPrivileges=yes" in svc, "NoNewPrivileges")
    check("ProtectSystem=strict" in svc, "ProtectSystem=strict")
    check("PrivateTmp=yes" in svc, "PrivateTmp")
    check("CapabilityBoundingSet=" in svc, "empty capability bounding set")
    check("RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX" in svc,
          "restricted address families")
    check("WatchdogSec=30" in svc, "systemd watchdog enabled")

    lr_path = os.path.join(ROOT, "units", "spiral-pool-c.logrotate")
    check(os.path.exists(lr_path), "logrotate snippet shipped")
    if os.path.exists(lr_path):
        with open(lr_path) as f:
            lr = f.read()
        check("daily" in lr, "logrotate daily")
        check("rotate 14" in lr, "logrotate keeps 14 files")
        check("copytruncate" in lr, "logrotate copytruncate (no signal needed)")

    cfg_path = os.path.join(ROOT, "config", "config.example.yaml")
    with open(cfg_path) as f:
        example = f.read()
    for key in ("api_token", "port_tls", "varDiff", "rateLimit", "ioThreads",
                "maxConnectionsPerIP", "fee_address", "fee_percent",
                "blockSpoolDir"):
        check(key in example, f"config.example.yaml documents {key}")

    alerts_path = os.path.join(ROOT, "units", "spiral-pool-c-alerts.yml")
    check(os.path.exists(alerts_path), "Prometheus alert rules shipped")
    if os.path.exists(alerts_path):
        with open(alerts_path) as f:
            alerts = f.read()
        for rule in ("SpiralJobStale", "SpiralRpcDown", "SpiralDbDropping"):
            check(rule in alerts, f"alert rule {rule}")

    print(f"\nunit file test: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
