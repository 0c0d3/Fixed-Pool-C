#!/usr/bin/env python3
"""Edit DGB node/pool configuration for ZMQ hashblock notifications.

The pool config is a Spiral-style YAML file that may contain secrets, so this
helper never prints config lines or values it did not change: it only reports
structural facts (coin, node ids/hosts, how many keys it inserted/replaced).
Edits are line-based to keep comments, ordering and formatting intact; the
result is validated afterwards by `spiral-pool-c --check-config`.

Subcommands:
  pool-show  --pool-config PATH --coin DGB
  pool-apply --pool-config PATH --coin DGB --endpoint tcp://127.0.0.1:28332
             [--node-id ID] [--dry-run]
  node-show  --node-conf PATH
  node-apply --node-conf PATH --endpoint tcp://127.0.0.1:28332 [--dry-run]
"""

import argparse
import re
import sys


def fail(msg):
    print(f"FAIL {msg}", file=sys.stderr)
    return 1


def read_lines(path):
    with open(path, "r", encoding="utf-8", newline="") as fh:
        return fh.read().splitlines(keepends=True)


def write_lines(path, lines):
    with open(path, "w", encoding="utf-8", newline="") as fh:
        fh.writelines(lines)


def indent_of(line):
    return len(line) - len(line.lstrip(" "))


def is_blank_or_comment(line):
    s = line.strip()
    return not s or s.startswith("#")


def eol_of(lines):
    for line in lines:
        if line.endswith("\r\n"):
            return "\r\n"
        if line.endswith("\n"):
            return "\n"
    return "\n"


def block_end(lines, start, parent_indent, limit=None):
    """First line after `start` at indent <= parent_indent (YAML dedent)."""
    end = len(lines) if limit is None else limit
    for i in range(start + 1, end):
        if is_blank_or_comment(lines[i]):
            continue
        if indent_of(lines[i]) <= parent_indent:
            return i
    return end


def list_items(lines, start, end, dash_indent):
    items = []
    for i in range(start, end):
        m = re.match(r"^(\s*)-\s", lines[i])
        if m and len(m.group(1)) == dash_indent:
            items.append(i)
    return items


def yaml_scalar(line, key):
    """Value of `key: value` (quotes and trailing comment removed), or None."""
    m = re.match(r"^\s*" + re.escape(key) + r":\s*(.*)$", line)
    if not m:
        return None
    value = m.group(1).strip()
    if value.startswith("#"):
        return ""
    if value and value[0] in "\"'":
        quote = value[0]
        end = value.find(quote, 1)
        value = value[1:end] if end > 0 else value[1:]
    else:
        value = value.split("#", 1)[0].strip()
    return value


def find_coin(lines, coin):
    pat = re.compile(r"^(\s*)-\s+symbol:\s*(.+?)\s*$")
    for i, line in enumerate(lines):
        m = pat.match(line)
        if not m:
            continue
        value = m.group(2).split("#", 1)[0].strip().strip("\"'")
        if value.upper() == coin.upper():
            dash = len(m.group(1))
            return i, dash, block_end(lines, i, dash)
    return None


def find_nodes(lines, coin_start, coin_end):
    for i in range(coin_start, coin_end):
        m = re.match(r"^(\s*)nodes:\s*(.*)$", lines[i])
        if m:
            rest = m.group(2).split("#", 1)[0].strip()
            if rest in ("", "[]"):
                return i, len(m.group(1)), rest
            return i, len(m.group(1)), rest
    return None


def node_ranges(lines, coin_start, coin_end):
    found = find_nodes(lines, coin_start, coin_end)
    if not found:
        return [], None
    nodes_i, nodes_indent, rest = found
    if rest:
        return [], nodes_i  # inline value: nothing we can edit safely
    end = block_end(lines, nodes_i, nodes_indent, coin_end)
    items = list_items(lines, nodes_i + 1, end, nodes_indent)
    if not items:
        # A sequence may be indented deeper than its parent key.
        for i in range(nodes_i + 1, end):
            m = re.match(r"^(\s*)-\s", lines[i])
            if m and not is_blank_or_comment(lines[i]):
                items = list_items(lines, nodes_i + 1, end, len(m.group(1)))
                break
    ranges = []
    for start in items:
        ranges.append((start, block_end(lines, start, indent_of(lines[start]))))
    return ranges, nodes_i


def node_summary(lines, start, end):
    node_id = host = ""
    for i in range(start, end):
        m = re.match(r"^\s*(?:-\s+)?id:\s*(.*)$", lines[i])
        if node_id == "" and m:
            node_id = m.group(1).split("#", 1)[0].strip().strip("\"'")
        m = re.match(r"^\s*(?:-\s+)?host:\s*(.*)$", lines[i])
        if host == "" and m:
            host = m.group(1).split("#", 1)[0].strip().strip("\"'")
    return node_id, host


def set_key(lines, key, value, start, end, parent_indent):
    """Replace key under a parent block, or report that it must be inserted."""
    pat = re.compile(r"^(\s*)" + re.escape(key) + r":(\s*)(.*)$")
    for i in range(start, end):
        m = pat.match(lines[i])
        if m and len(m.group(1)) > parent_indent:
            comment = ""
            rest = m.group(3)
            if "#" in rest:
                comment = " " + rest[rest.index("#"):].rstrip("\r\n")
            current = rest.split("#", 1)[0].strip().strip("\"'")
            if current == value.strip("\"'"):
                return "unchanged"
            eol = "\r\n" if lines[i].endswith("\r\n") else "\n"
            lines[i] = f"{m.group(1)}{key}: {value}{comment}{eol}"
            return "replaced"
    return "insert"


def edit_zmq_block(lines, zmq_i, zmq_end, endpoint):
    changed = []
    zmq_indent = indent_of(lines[zmq_i])
    eol = eol_of(lines)
    for key, value in (("enabled", "true"), ("endpoint", f'"{endpoint}"')):
        action = set_key(lines, key, value, zmq_i + 1, zmq_end, zmq_indent)
        if action == "unchanged":
            continue
        if action == "replaced":
            changed.append(key)
            continue
        pos = zmq_i + 1
        if key == "endpoint":
            while pos < zmq_end and re.match(r"^\s*enabled:", lines[pos]):
                pos += 1
        lines.insert(pos, f"{' ' * (zmq_indent + 2)}{key}: {value}{eol}")
        zmq_end += 1
        changed.append(key + "(added)")
    return changed


def cmd_pool_apply(args):
    endpoint = args.endpoint
    if not re.match(r"^(tcp|ipc)://\S+$", endpoint):
        return fail(f"invalid endpoint {endpoint!r} (expected tcp://host:port)")
    lines = read_lines(args.pool_config)
    coin = find_coin(lines, args.coin)
    if coin is None:
        return fail(f"coin {args.coin} not found in {args.pool_config}")
    coin_start, _dash, coin_end = coin
    ranges, nodes_i = node_ranges(lines, coin_start, coin_end)
    if nodes_i is None:
        return fail(f"coin {args.coin} has no nodes: block")
    if not ranges:
        return fail(f"coin {args.coin} has no node entries under nodes:")
    summaries = [node_summary(lines, s, e) for s, e in ranges]
    if args.node_id:
        selected = [(s, e) for (s, e), (nid, _h) in zip(ranges, summaries)
                    if nid == args.node_id]
        if not selected:
            return fail(f"node id {args.node_id!r} not found for coin {args.coin}")
    else:
        hosts = {h for _nid, h in summaries if h}
        if len(summaries) > 1 and len(hosts) > 1:
            return fail("multiple nodes on different hosts: pass --node-id "
                        "(the ZMQ endpoint is per node host)")
        selected = ranges
    changed_any = False
    for s, e in reversed(selected):
        zmq_i = None
        for i in range(s, e):
            if re.match(r"^\s*zmq:\s*(#.*)?$", lines[i]):
                zmq_i = i
                break
        if zmq_i is not None:
            zend = block_end(lines, zmq_i, indent_of(lines[zmq_i]), e)
            changed = edit_zmq_block(lines, zmq_i, zend, endpoint)
            if changed:
                changed_any = True
                print(f"pool: node {node_summary(lines, s, e)[0] or '?'}: zmq "
                      f"{', '.join(changed)}")
            else:
                print(f"pool: node {node_summary(lines, s, e)[0] or '?'}: "
                      "zmq already configured")
        else:
            last = s
            child = None
            for i in range(s + 1, e):
                if is_blank_or_comment(lines[i]):
                    continue
                last = i
                ind = indent_of(lines[i])
                if child is None or ind < child:
                    child = ind
            if child is None:
                child = indent_of(lines[s]) + 2
            eol = eol_of(lines)
            block = [f"{' ' * child}zmq:{eol}",
                     f"{' ' * child}  enabled: true{eol}",
                     f"{' ' * child}  endpoint: \"{endpoint}\"{eol}"]
            lines[last + 1:last + 1] = block
            changed_any = True
            print(f"pool: node {node_summary(lines, s, e)[0] or '?'}: zmq added")
    print(f"pool-changed={1 if changed_any else 0}")
    if args.dry_run:
        print("pool: dry run, no file written")
        return 0
    write_lines(args.pool_config, lines)
    print(f"pool: wrote {args.pool_config}")
    return 0


def cmd_pool_show(args):
    lines = read_lines(args.pool_config)
    coin = find_coin(lines, args.coin)
    if coin is None:
        return fail(f"coin {args.coin} not found")
    coin_start, _dash, coin_end = coin
    ranges, _nodes_i = node_ranges(lines, coin_start, coin_end)
    for s, e in ranges:
        nid, host = node_summary(lines, s, e)
        enabled = endpoint = ""
        for i in range(s, e):
            if re.match(r"^\s*enabled:", lines[i]):
                enabled = yaml_scalar(lines[i], "enabled") or ""
            if re.match(r"^\s*endpoint:", lines[i]):
                endpoint = yaml_scalar(lines[i], "endpoint") or ""
        print(f"node {nid or '?'} host={host or '?'} zmq_enabled={enabled or '-'} "
              f"zmq_endpoint={endpoint or '-'}")
    return 0


def cmd_node_apply(args):
    endpoint = args.endpoint
    if not re.match(r"^(tcp|ipc)://\S+$", endpoint):
        return fail(f"invalid endpoint {endpoint!r}")
    lines = read_lines(args.node_conf)
    eol = eol_of(lines)
    replaced = 0
    changed = False
    for i, line in enumerate(lines):
        m = re.match(r"^(\s*)zmqpubhashblock\s*=\s*(.*)$", line)
        if m:
            replaced += 1
            if m.group(2).strip() != endpoint:
                lines[i] = f"{m.group(1)}zmqpubhashblock={endpoint}{eol}"
                changed = True
    if replaced == 0:
        if lines and not lines[-1].endswith(("\n", "\r\n")):
            lines[-1] += eol
        lines.append(f"# spiral-pool-c: instant block notifications (managed){eol}")
        lines.append(f"zmqpubhashblock={endpoint}{eol}")
        changed = True
    if args.dry_run:
        print(f"node: dry run, would set zmqpubhashblock ({replaced} existing line(s))")
        print(f"node-changed={1 if changed else 0}")
        return 0
    write_lines(args.node_conf, lines)
    print(f"node: zmqpubhashblock set ({replaced} existing line(s) replaced)")
    print(f"node-changed={1 if changed else 0}")
    return 0


def cmd_node_show(args):
    lines = read_lines(args.node_conf)
    for line in lines:
        m = re.match(r"^\s*zmqpubhashblock\s*=\s*(.*)$", line)
        if m:
            print(f"zmqpubhashblock={m.group(1).strip()}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("pool-show")
    p.add_argument("--pool-config", required=True)
    p.add_argument("--coin", default="DGB")
    p.set_defaults(func=cmd_pool_show)

    p = sub.add_parser("pool-apply")
    p.add_argument("--pool-config", required=True)
    p.add_argument("--coin", default="DGB")
    p.add_argument("--endpoint", required=True)
    p.add_argument("--node-id", default="")
    p.add_argument("--dry-run", action="store_true")
    p.set_defaults(func=cmd_pool_apply)

    p = sub.add_parser("node-show")
    p.add_argument("--node-conf", required=True)
    p.set_defaults(func=cmd_node_show)

    p = sub.add_parser("node-apply")
    p.add_argument("--node-conf", required=True)
    p.add_argument("--endpoint", required=True)
    p.add_argument("--dry-run", action="store_true")
    p.set_defaults(func=cmd_node_apply)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
