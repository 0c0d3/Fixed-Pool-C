#!/usr/bin/env python3
"""Extract deployment settings from a Spiral pool YAML without printing them.

Only stdlib is used (no PyYAML dependency on the production host). Values are
written shell-quoted to --env-out (mode 0600) for the deploy script to source:
PostgreSQL connection settings plus the selected coin's pool id, stratum port
and API address. Passwords never reach stdout.

    db_config.py --pool-config /etc/spiral-pool-c/dgb.yaml --coin DGB --env-out FILE
"""

import argparse
import os
import re
import shlex
import sys

from zmq_config import (block_end, find_coin, indent_of, is_blank_or_comment,
                        read_lines, yaml_scalar)


def find_block(lines, key, start=0, end=None):
    end = len(lines) if end is None else end
    for i in range(start, end):
        if is_blank_or_comment(lines[i]):
            continue
        if re.match(r"^\s*" + re.escape(key) + r":", lines[i]):
            return i, block_end(lines, i, indent_of(lines[i]), end)
    return None


def child(lines, start, end, key):
    for i in range(start + 1, end):
        if is_blank_or_comment(lines[i]):
            continue
        if re.match(r"^\s*" + re.escape(key) + r":", lines[i]):
            return yaml_scalar(lines[i], key)
    return None


def child_first(lines, start, end, keys):
    for key in keys:
        value = child(lines, start, end, key)
        if value not in (None, ""):
            return value
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--pool-config", required=True)
    ap.add_argument("--coin", default="DGB")
    ap.add_argument("--env-out", required=True)
    args = ap.parse_args()

    try:
        lines = read_lines(args.pool_config)
    except OSError as exc:
        print(f"db-env: cannot read {args.pool_config}: {exc}", file=sys.stderr)
        return 1

    db = find_block(lines, "database")
    values = {}
    if db is not None:
        start, end = db
        enabled = child(lines, start, end, "enabled")
        host = child(lines, start, end, "host") or ""
        user = child(lines, start, end, "user") or ""
        name = child(lines, start, end, "database") or ""
        implicit = bool(host and user and name)
        on = implicit if enabled in (None, "") else enabled.lower() == "true"
        values.update({
            "SP_DB_ENABLED": "1" if on else "0",
            "PGHOST": host,
            "PGPORT": child(lines, start, end, "port") or "5432",
            "PGUSER": user,
            "PGPASSWORD": child(lines, start, end, "password") or "",
            "PGDATABASE": name,
            "PGSSLMODE": child_first(lines, start, end, ["sslMode", "sslmode"]) or
                         "prefer",
            "PGSSLROOTCERT": child_first(lines, start, end,
                                        ["sslRootCert", "sslrootcert"]) or "",
        })
    else:
        values["SP_DB_ENABLED"] = "0"

    coin = find_coin(lines, args.coin)
    if coin is None:
        print(f"db-env: coin {args.coin} not found in {args.pool_config}",
              file=sys.stderr)
        return 1
    coin_start, dash, coin_end = coin
    child_indent = dash + 2
    pool_id = ""
    for i in range(coin_start + 1, coin_end):
        if is_blank_or_comment(lines[i]):
            continue
        if indent_of(lines[i]) == child_indent and re.match(r"^\s*pool_id:", lines[i]):
            pool_id = yaml_scalar(lines[i], "pool_id") or ""
            break
    stratum = find_block(lines, "stratum", coin_start, coin_end)
    stratum_port = ""
    if stratum is not None:
        stratum_port = child(lines, stratum[0], stratum[1], "port") or ""
    values["SP_POOL_ID"] = pool_id
    values["SP_STRATUM_PORT"] = stratum_port

    api = find_block(lines, "api_enabled")
    api_port = find_block(lines, "api_port")
    api_bind = find_block(lines, "api_bind_address")
    values["SP_API_ENABLED"] = "1" if api is not None and \
        (yaml_scalar(lines[api[0]], "api_enabled") or "").lower() == "true" else "0"
    values["SP_API_PORT"] = (yaml_scalar(lines[api_port[0]], "api_port") or ""
                             if api_port is not None else "")
    values["SP_API_BIND"] = (yaml_scalar(lines[api_bind[0]], "api_bind_address") or ""
                             if api_bind is not None else "")

    fd = os.open(args.env_out, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        for key, value in values.items():
            if value == "":
                continue
            fh.write(f"{key}={shlex.quote(value)}\n")
    os.chmod(args.env_out, 0o600)
    print(f"db-env: wrote {sum(1 for v in values.values() if v != '')} key(s) to "
          f"{args.env_out} (values not printed)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
