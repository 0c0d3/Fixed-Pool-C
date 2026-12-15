#!/usr/bin/env python3
"""Compare the C and Go differential harness outputs case by case.

Both files contain one canonical line per case: case=N key=value key=value...
Any key whose value differs is reported (long hex values are abbreviated).
Exit code 1 when at least one case differs.
"""
import sys


def parse(path):
    cases = {}
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            fields = {}
            for part in line.split(" "):
                if "=" not in part:
                    continue
                k, v = part.split("=", 1)
                fields[k] = v
            if "case" not in fields:
                continue
            cases[int(fields["case"])] = fields
    return cases


def short(v, limit=48):
    if len(v) <= limit:
        return v
    return f"{v[:limit]}...({len(v)} chars)"


def main():
    if len(sys.argv) != 3:
        print("usage: diff_compare.py <c_out.txt> <go_out.txt>", file=sys.stderr)
        return 2
    c = parse(sys.argv[1])
    g = parse(sys.argv[2])
    mismatches = 0
    for idx in sorted(set(c) | set(g)):
        cf = c.get(idx)
        gf = g.get(idx)
        if cf is None:
            print(f"case {idx}: missing from C output")
            mismatches += 1
            continue
        if gf is None:
            print(f"case {idx}: missing from Go output")
            mismatches += 1
            continue
        for key in sorted(set(cf) | set(gf)):
            cv = cf.get(key, "<missing>")
            gv = gf.get(key, "<missing>")
            if cv != gv:
                mismatches += 1
                print(f"case {idx} {key}:\n  C : {short(cv)}\n  Go: {short(gv)}")
    total = len(set(c) | set(g))
    print(f"cases={total} mismatching_fields={mismatches}")
    return 0 if mismatches == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
