#!/usr/bin/env python3
"""Edit the DGB (or another coin's) fee/coinbase keys without reformatting.

Reads a Spiral-style pool YAML and writes a rendered copy to --out so the
caller can validate it with `spiral-pool-c --check-config` before atomically
replacing the live file. Only structural facts are printed: values are never
echoed (the config may contain RPC/DB passwords).

Subcommands:
  render       --pool-config PATH --out PATH --coin DGB
               [--fee-percent N] [--fee-address ADDR] [--coinbase-text TEXT]
  probe-port   --pool-config PATH --coin DGB
  stratum-tag  --port N --expect-tag TEXT [--host 127.0.0.1]
"""

import argparse
import json
import os
import re
import socket
import sys
import time

from zmq_config import (eol_of, fail, find_coin, indent_of, is_blank_or_comment,
                        read_lines, yaml_scalar)

KEYS = ("coinbase_text", "fee_address", "fee_percent")


def render_value(key, args):
    if key == "fee_percent":
        return "%g" % args.fee_percent
    if key == "fee_address":
        return json.dumps(args.fee_address)  # valid YAML double-quoted scalar
    if key == "coinbase_text":
        return json.dumps(args.coinbase_text)
    raise AssertionError(key)


def set_direct(lines, index, key, wanted):
    """Replace a direct child key, preserving indentation and comment."""
    m = re.match(r"^(\s*)" + re.escape(key) + r":(\s*)(.*)$", lines[index])
    if not m:
        return "unchanged"
    current = yaml_scalar(lines[index], key)
    if current == wanted.strip("\"'"):
        return "unchanged"
    eol = "\r\n" if lines[index].endswith("\r\n") else "\n"
    rest = m.group(3)
    comment = ""
    if "#" in rest:
        comment = " " + rest[rest.index("#"):].rstrip("\r\n")
    lines[index] = f"{m.group(1)}{key}: {wanted}{comment}{eol}"
    return "replaced"


def cmd_render(args):
    if args.fee_percent is not None and not 0 <= args.fee_percent < 100:
        return fail(f"fee_percent {args.fee_percent:g} must be >= 0 and < 100")
    if args.fee_address is not None and not (
            0 < len(args.fee_address) < 256):
        return fail("fee_address must be non-empty and shorter than 256")
    if args.coinbase_text is not None and len(args.coinbase_text) >= 128:
        return fail("coinbase_text must be shorter than 128 bytes")
    lines = read_lines(args.pool_config)
    coin = find_coin(lines, args.coin)
    if coin is None:
        return fail(f"coin {args.coin} not found in {args.pool_config}")
    coin_start, dash, coin_end = coin
    child = dash + 2
    changed = []
    missing = []
    for key in KEYS:
        if (key == "fee_percent" and args.fee_percent is None) or \
                (key == "fee_address" and args.fee_address is None) or \
                (key == "coinbase_text" and args.coinbase_text is None):
            continue
        found = None
        for i in range(coin_start + 1, coin_end):
            if is_blank_or_comment(lines[i]):
                continue
            if indent_of(lines[i]) == child and re.match(r"^\s*" + key + r":",
                                                        lines[i]):
                found = i
                break
        if found is None:
            missing.append(key)
            continue
        if set_direct(lines, found, key, render_value(key, args)) == "replaced":
            changed.append(key)

    if missing:
        # A missing final newline would concatenate the inserted key onto the
        # last line (invalid YAML), same guard as the node conf editor.
        if lines and not lines[-1].endswith(("\n", "\r\n")):
            lines[-1] += eol_of(lines)
        # Insert before the first nested section so the keys stay readable,
        # otherwise at the end of the coin block (still a direct child).
        anchor = coin_end
        for i in range(coin_start + 1, coin_end):
            if is_blank_or_comment(lines[i]):
                continue
            if indent_of(lines[i]) == child and re.match(
                    r"^\s*(stratum|nodes|test_template):", lines[i]):
                anchor = i
                break
        eol = eol_of(lines)
        block = []
        for key in missing:
            if (key == "fee_percent" and args.fee_percent is None) or \
                    (key == "fee_address" and args.fee_address is None) or \
                    (key == "coinbase_text" and args.coinbase_text is None):
                continue
            block.append(f"{' ' * child}{key}: {render_value(key, args)}{eol}")
            changed.append(key + "(added)")
        lines[anchor:anchor] = block

    with open(args.out, "w", encoding="utf-8", newline="") as fh:
        fh.writelines(lines)
    # Keep the live config's mode/owner on the rendered file; the caller
    # renames it over the original only after validation.
    st = os.stat(args.pool_config)
    os.chmod(args.out, st.st_mode & 0o7777)
    try:
        os.chown(args.out, st.st_uid, st.st_gid)
    except PermissionError:
        pass
    print(f"fee-changed={1 if changed else 0}")
    print(f"fee-keys={','.join(changed) if changed else '-'}")
    return 0


def cmd_probe_port(args):
    lines = read_lines(args.pool_config)
    coin = find_coin(lines, args.coin)
    if coin is None:
        return fail(f"coin {args.coin} not found")
    coin_start, dash, coin_end = coin
    child = dash + 2
    stratum = None
    for i in range(coin_start + 1, coin_end):
        if is_blank_or_comment(lines[i]):
            continue
        if indent_of(lines[i]) == child and re.match(r"^\s*stratum:", lines[i]):
            stratum = i
            break
    if stratum is None:
        print("")
        return 0
    send = indent_of(lines[stratum]) + 2
    for i in range(stratum + 1, coin_end):
        if is_blank_or_comment(lines[i]):
            continue
        if indent_of(lines[i]) <= indent_of(lines[stratum]):
            break
        if indent_of(lines[i]) == send and re.match(r"^\s*port:", lines[i]):
            value = yaml_scalar(lines[i], "port") or ""
            if value.isdigit():
                print(value)
                return 0
    print("")
    return 0


def cmd_stratum_tag(args):
    """Subscribe to the live pool and check the first notify's coinb1 for the
    expected coinbase tag. Read-only: one short session, no authorize."""
    try:
        sock = socket.create_connection((args.host, args.port), timeout=5)
    except OSError as exc:
        print(f"probe: cannot connect to {args.host}:{args.port}: {exc}",
              file=sys.stderr)
        return 1
    want = args.expect_tag.encode().hex()
    deadline = time.time() + 8
    try:
        fh = sock.makefile("rwb")
        fh.write(json.dumps({"id": 1, "method": "mining.subscribe",
                             "params": ["spiral-fee-probe/1.0"]}).encode() + b"\n")
        fh.flush()
        while time.time() < deadline:
            line = fh.readline()
            if not line:
                break
            try:
                msg = json.loads(line)
            except json.JSONDecodeError:
                continue
            if msg.get("method") != "mining.notify":
                continue
            params = msg.get("params") or []
            coinb1 = params[2].lower() if len(params) > 2 else ""
            if want in coinb1:
                return 0
            return 1
    finally:
        sock.close()
    return 1


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("render")
    p.add_argument("--pool-config", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--coin", default="DGB")
    p.add_argument("--fee-percent", type=float)
    p.add_argument("--fee-address")
    p.add_argument("--coinbase-text")
    p.set_defaults(func=cmd_render)

    p = sub.add_parser("probe-port")
    p.add_argument("--pool-config", required=True)
    p.add_argument("--coin", default="DGB")
    p.set_defaults(func=cmd_probe_port)

    p = sub.add_parser("stratum-tag")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--expect-tag", required=True)
    p.set_defaults(func=cmd_stratum_tag)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
