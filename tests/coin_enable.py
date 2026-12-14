#!/usr/bin/env python3
"""Enable/disable ONE coin in a Spiral YAML config, preserving everything else.

Line-based edit: only the `enabled:` line inside the coin's block changes, so
comments, ordering, credentials and other coins stay byte-identical.
Prints a non-secret summary (coin, old/new value, line number).
"""

import argparse
import os
import re
import sys
import tempfile


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", required=True)
    ap.add_argument("--coin", required=True)
    ap.add_argument("--enable", choices=["0", "1"])
    ap.add_argument("--check", action="store_true",
                    help="only verify the current value, do not write")
    ap.add_argument("--expect", choices=["0", "1"],
                    help="with --check: expected value")
    args = ap.parse_args()
    if not args.check and args.enable is None:
        ap.error("--enable is required unless --check is used")

    want = args.enable == "1"
    with open(args.config, "r", encoding="utf-8") as f:
        lines = f.readlines()

    block_start = None
    block_indent = 0
    for i, line in enumerate(lines):
        m = re.match(r"^(\s*)-\s+symbol:\s*[\"']?([A-Za-z0-9_-]+)", line)
        if not m:
            continue
        if m.group(2).upper() == args.coin.upper():
            block_start = i
            block_indent = len(m.group(1))
            break
    if block_start is None:
        print(f"coin_enable: coin {args.coin} not found", file=sys.stderr)
        return 1

    block_end = len(lines)
    for i in range(block_start + 1, len(lines)):
        m = re.match(r"^(\s*)-\s+symbol:", lines[i])
        if m and len(m.group(1)) <= block_indent:
            block_end = i
            break

    enabled_idx = None
    for i in range(block_start, block_end):
        if re.match(r"^\s+enabled:\s*(true|false)\b", lines[i]):
            enabled_idx = i
            break
    if enabled_idx is None:
        print(f"coin_enable: no enabled: line in {args.coin} block", file=sys.stderr)
        return 1

    m = re.match(r"^(\s*enabled:\s*)(true|false)(.*)$", lines[enabled_idx].rstrip("\n"))
    current = m.group(2) == "true"
    if args.check:
        if args.expect is not None and current != (args.expect == "1"):
            print(f"coin_enable: {args.coin} enabled={str(current).lower()}, "
                  f"expected {args.expect}", file=sys.stderr)
            return 1
        print(f"coin_enable: {args.coin} enabled={str(current).lower()}")
        return 0
    if current == want:
        print(f"coin_enable: {args.coin} already enabled={str(want).lower()}")
        return 0

    newline = m.group(1) + ("true" if want else "false") + m.group(3) + "\n"
    lines[enabled_idx] = newline

    d = os.path.dirname(os.path.abspath(args.config))
    fd, tmp = tempfile.mkstemp(prefix=".coin-enable-", dir=d)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.writelines(lines)
        st = os.stat(args.config)
        os.chmod(tmp, st.st_mode & 0o7777)
        try:
            os.chown(tmp, st.st_uid, st.st_gid)
        except PermissionError:
            pass  # non-root sandbox run
        os.replace(tmp, args.config)
    except Exception:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise
    print(f"coin_enable: {args.coin} enabled={str(current).lower()} -> "
          f"{str(want).lower()} (line {enabled_idx + 1})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
