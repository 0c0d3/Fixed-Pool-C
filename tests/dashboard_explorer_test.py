#!/usr/bin/env python3
"""Tests the dashboard's explorer link guard (dashboard/explorer.js).

Runs under node when available; skips cleanly otherwise so `make test` keeps
working on hosts without a JS runtime."""

import json
import os
import shutil
import subprocess
import sys

CASES = [
    ("https://chainz.cryptoid.info/dgb/", "https://chainz.cryptoid.info/dgb/"),
    ("http://example.org/x?a=1", "http://example.org/x?a=1"),
    ("javascript:alert(1)", None),
    ("JavaScript:alert(1)", None),
    ("data:text/html,<script>alert(1)</script>", None),
    ("vbscript:msgbox(1)", None),
    ("ftp://example.org/", None),
    ("http://", None),
    ("https://", None),
    ("//example.org/", None),
    ("https://exa mple.org/", None),
    ("", None),
    (None, None),
]

JS = """
const {safeExplorerUrl} = require(process.argv[1]);
const cases = JSON.parse(process.argv[2]);
let bad = 0;
for (const [input, want] of cases) {
  const got = safeExplorerUrl(input);
  if (got !== want) {
    console.log(`FAIL ${JSON.stringify(input)} -> ${JSON.stringify(got)}, want ${JSON.stringify(want)}`);
    bad++;
  }
}
if (bad) process.exit(1);
console.log("PASS dashboard explorer URL guard (javascript:/data: rejected)");
"""


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    script = os.path.join(root, "dashboard", "explorer.js")
    node = shutil.which("node") or shutil.which("nodejs")
    if node is None:
        print("SKIP dashboard explorer test: node not found")
        return 0
    if not os.path.exists(script):
        print(f"FAIL dashboard explorer test: {script} missing")
        return 1
    proc = subprocess.run([node, "-e", JS, script, json.dumps(CASES)],
                          capture_output=True, text=True, timeout=30)
    sys.stdout.write(proc.stdout)
    sys.stderr.write(proc.stderr)
    return proc.returncode


if __name__ == "__main__":
    sys.exit(main())
