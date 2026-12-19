#!/usr/bin/env python3
"""Decide whether a pool /health body is acceptable for one pool.

Exit 0 when the body is degraded only because of *other* pools:
  - reasons must be present (an empty/malformed 503 is not trusted),
  - the pool id must be known (fail closed when it is empty),
  - no reason may be `db_down` or refer to this pool (`*:<pool-id>`).
Prints a one-line explanation when accepting a sibling-only degradation.

    health_check.py BODY.json POOL_ID
"""

import json
import sys


def main():
    if len(sys.argv) < 2:
        return 1
    try:
        doc = json.load(open(sys.argv[1]))
    except Exception:
        return 1
    pool = sys.argv[2] if len(sys.argv) > 2 else ""
    reasons = doc.get("reasons") or []
    if not pool or not reasons:
        return 1
    mine = [r for r in reasons if r == "db_down" or r.endswith(":" + pool)]
    if mine:
        return 1
    print("verify: API is degraded for other pools only: " + ", ".join(reasons))
    return 0


if __name__ == "__main__":
    sys.exit(main())
