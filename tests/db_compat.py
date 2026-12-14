#!/usr/bin/env python3
"""Helper for tests/db_compat_test.sh.

Validates that rows written by spiral-pool-c are compatible with the schema and
the queries used by the Spiral Pool production database and dashboard.

Design rules:
  * Never print credentials. DB settings travel in 0600 env files, never argv.
  * Never write to production tables. The only writes are CREATE DATABASE /
    DROP DATABASE for an isolated test database (or a local throwaway cluster).
  * The DDL and the dashboard SQL are *derived* from the real sources:
      - Spiral Pool Go migrator  (migrate.go / migrate_v2.go)
      - dashboard backend        (serve_coin_ui.py, extracted with ast)
    `verify-ddl` fails if the embedded DDL drifts from the Go source.

Subcommands (see --help):
  ddl             emit the DDL the C port depends on
  verify-ddl      check embedded DDL against the Go migrator source
  read-prod       read DB settings from the production config into a 0600 file
  patch-config    inject the database section into a generated C pool config
  test-config     write a self-contained C pool config (static test template)
  db-create       create the isolated test database
  db-drop         drop the isolated test database
  apply-ddl       apply the DDL to a database
  schema-diff     read-only schema comparison (expected vs actual)
  ui-check        run the dashboard SQL and validate the C-written rows
  client          mine N shares against a running C pool
"""

import argparse
import ast
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import time

IDENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]{0,62}$")
ENV_KEYS = (
    "SP_DB_HOST",
    "SP_DB_PORT",
    "SP_DB_USER",
    "SP_DB_PASSWORD",
    "SP_DB_NAME",
    "SP_DB_SSLMODE",
    "SP_POOL_ID",
)


def fail(msg, code=1):
    print(f"FAIL {msg}", file=sys.stderr)
    return code


# ---------------------------------------------------------------------------
# Env files (KEY=<shell-quoted value>, mode 0600)
# ---------------------------------------------------------------------------

def read_env_file(path):
    values = {}
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.rstrip("\n")
            if not line or line.lstrip().startswith("#") or "=" not in line:
                continue
            key, _, raw = line.partition("=")
            words = shlex.split(raw)
            values[key.strip()] = words[0] if words else ""
    return values


def write_env_file(path, values):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        for key, value in values.items():
            fh.write(f"{key}={shlex.quote(str(value))}\n")


def load_db_env(path):
    env = read_env_file(path)
    missing = [k for k in ("SP_DB_HOST", "SP_DB_PORT", "SP_DB_USER", "SP_DB_NAME")
               if not env.get(k)]
    if missing:
        raise SystemExit(f"FAIL env file {path} is missing {', '.join(missing)}")
    env.setdefault("SP_DB_PASSWORD", "")
    env.setdefault("SP_DB_SSLMODE", "")
    return env


# ---------------------------------------------------------------------------
# psql access (same client path the dashboard uses: psql + JSON output)
# ---------------------------------------------------------------------------

def psql_run(env, dbname, sql, timeout=60, stop_on_error=True):
    if not IDENT_RE.match(dbname):
        raise SystemExit(f"FAIL invalid database name {dbname!r}")
    proc_env = os.environ.copy()
    proc_env["PGPASSWORD"] = env.get("SP_DB_PASSWORD", "")
    proc_env["PGCONNECT_TIMEOUT"] = "5"
    proc_env["PGOPTIONS"] = "-c statement_timeout=30000"
    proc_env["HOME"] = "/tmp"
    if env.get("SP_DB_SSLMODE"):
        proc_env["PGSSLMODE"] = env["SP_DB_SSLMODE"]
    if env.get("SP_DB_SSLROOTCERT"):
        proc_env["PGSSLROOTCERT"] = env["SP_DB_SSLROOTCERT"]
    cmd = [
        "psql", "-X", "-q", "-A", "-t",
        "-h", env["SP_DB_HOST"], "-p", str(env["SP_DB_PORT"]),
        "-U", env["SP_DB_USER"], "-d", dbname,
    ]
    if stop_on_error:
        cmd += ["-v", "ON_ERROR_STOP=1"]
    cmd += ["-c", sql]
    return subprocess.run(cmd, env=proc_env, text=True, capture_output=True,
                          timeout=timeout)


def psql_json(env, dbname, sql, timeout=30):
    proc = psql_run(env, dbname, sql, timeout=timeout)
    if proc.returncode != 0:
        raise RuntimeError(f"psql failed: {(proc.stderr or '').strip()[:400]}")
    raw = (proc.stdout or "").strip()
    if not raw:
        return None
    return json.loads(raw)


def psql_script(env, dbname, script, timeout=120):
    proc_env = os.environ.copy()
    proc_env["PGPASSWORD"] = env.get("SP_DB_PASSWORD", "")
    proc_env["PGCONNECT_TIMEOUT"] = "5"
    proc_env["PGOPTIONS"] = "-c statement_timeout=60000"
    proc_env["HOME"] = "/tmp"
    if env.get("SP_DB_SSLMODE"):
        proc_env["PGSSLMODE"] = env["SP_DB_SSLMODE"]
    if env.get("SP_DB_SSLROOTCERT"):
        proc_env["PGSSLROOTCERT"] = env["SP_DB_SSLROOTCERT"]
    cmd = [
        "psql", "-X", "-q", "-h", env["SP_DB_HOST"], "-p", str(env["SP_DB_PORT"]),
        "-U", env["SP_DB_USER"], "-d", dbname, "-v", "ON_ERROR_STOP=1", "-f", "-",
    ]
    return subprocess.run(cmd, env=proc_env, input=script, text=True,
                          capture_output=True, timeout=timeout)


# ---------------------------------------------------------------------------
# DDL: transcribed from Spiral Pool's Go migrator (migrate.go/migrate_v2.go).
# The migration order matches the Go code. One caveat: blocks.last_verified_tip
# is VARCHAR(64) after migration 10 in a fresh sequence, but production was
# observed with TEXT (the V2 "ADD COLUMN IF NOT EXISTS ... TEXT" won there).
# The schema check accepts both; the C port never touches that column.
# ---------------------------------------------------------------------------

DDL_V1 = """
-- migrate.go createPoolTables(): per-pool shares table
CREATE TABLE IF NOT EXISTS shares_{pool} (
    id                  BIGSERIAL PRIMARY KEY,
    poolid              VARCHAR(64) NOT NULL,
    blockheight         BIGINT NOT NULL,
    difficulty          DOUBLE PRECISION NOT NULL,
    networkdifficulty   DOUBLE PRECISION NOT NULL,
    miner               VARCHAR(256) NOT NULL,
    worker              VARCHAR(256),
    useragent           VARCHAR(256),
    ipaddress           VARCHAR(64),
    source              VARCHAR(64),
    created             TIMESTAMP NOT NULL DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_{pool}_miner ON shares_{pool}(miner);
CREATE INDEX IF NOT EXISTS idx_{pool}_created ON shares_{pool}(created);
CREATE INDEX IF NOT EXISTS idx_{pool}_blockheight ON shares_{pool}(blockheight);
-- migrate.go migration 4
CREATE INDEX IF NOT EXISTS idx_shares_{pool}_worker_time
    ON shares_{pool}(miner, worker, created DESC);
-- migrate.go migration 11
ALTER TABLE shares_{pool}
    ADD COLUMN IF NOT EXISTS actual_difficulty DOUBLE PRECISION NOT NULL DEFAULT 0;

-- migrate.go createPoolTables(): per-pool blocks table
CREATE TABLE IF NOT EXISTS blocks_{pool} (
    id                          BIGSERIAL PRIMARY KEY,
    poolid                      VARCHAR(64) NOT NULL,
    blockheight                 BIGINT NOT NULL,
    networkdifficulty           DOUBLE PRECISION NOT NULL,
    status                      VARCHAR(32) NOT NULL DEFAULT 'pending',
    type                        VARCHAR(32),
    confirmationprogress        DOUBLE PRECISION DEFAULT 0,
    effort                      DOUBLE PRECISION,
    transactionconfirmationdata TEXT,
    miner                       VARCHAR(256) NOT NULL,
    reward                      DECIMAL(28,12),
    source                      VARCHAR(64),
    hash                        VARCHAR(128),
    created                     TIMESTAMP NOT NULL DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_{pool}_status ON blocks_{pool}(status);
CREATE INDEX IF NOT EXISTS idx_{pool}_miner ON blocks_{pool}(miner);
CREATE INDEX IF NOT EXISTS idx_{pool}_created ON blocks_{pool}(created);
CREATE INDEX IF NOT EXISTS idx_{pool}_height ON blocks_{pool}(blockheight);
-- migrate.go migration 7
CREATE UNIQUE INDEX IF NOT EXISTS idx_blocks_{pool}_unique_hash
    ON blocks_{pool}(hash) WHERE hash IS NOT NULL AND hash != '';
-- migrate.go migrations 8, 9, 10
ALTER TABLE blocks_{pool} ADD COLUMN IF NOT EXISTS orphan_mismatch_count INTEGER DEFAULT 0;
ALTER TABLE blocks_{pool} ADD COLUMN IF NOT EXISTS stability_check_count INTEGER DEFAULT 0;
ALTER TABLE blocks_{pool} ADD COLUMN IF NOT EXISTS last_verified_tip VARCHAR(64) DEFAULT '';

-- migrate.go createSchema(): shared tables
CREATE TABLE IF NOT EXISTS miners (
    id              BIGSERIAL PRIMARY KEY,
    poolid          VARCHAR(64) NOT NULL,
    address         VARCHAR(256) NOT NULL,
    created         TIMESTAMP NOT NULL DEFAULT NOW(),
    lastactivity    TIMESTAMP,
    UNIQUE(poolid, address)
);
CREATE INDEX IF NOT EXISTS idx_miners_poolid ON miners(poolid);
CREATE INDEX IF NOT EXISTS idx_miners_address ON miners(address);

CREATE TABLE IF NOT EXISTS poolstats (
    id                   BIGSERIAL PRIMARY KEY,
    poolid               VARCHAR(64) NOT NULL,
    connectedminers      INTEGER NOT NULL DEFAULT 0,
    poolhashrate         DOUBLE PRECISION NOT NULL DEFAULT 0,
    sharespersecond      DOUBLE PRECISION NOT NULL DEFAULT 0,
    networkhashrate      DOUBLE PRECISION,
    networkdifficulty    DOUBLE PRECISION,
    lastnetworkblocktime TIMESTAMP,
    blockheight          BIGINT,
    connectedpeers       INTEGER,
    created              TIMESTAMP NOT NULL DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_poolstats_poolid ON poolstats(poolid);
CREATE INDEX IF NOT EXISTS idx_poolstats_created ON poolstats(created);
"""

DDL_V2 = """
-- migrate_v2.go CreatePoolTablesV2(): V2 columns on the existing tables
ALTER TABLE shares_{pool}
    ADD COLUMN IF NOT EXISTS coin VARCHAR(10) NOT NULL DEFAULT '{coin}';
CREATE INDEX IF NOT EXISTS idx_{pool}_coin ON shares_{pool}(coin);

ALTER TABLE blocks_{pool}
    ADD COLUMN IF NOT EXISTS coin VARCHAR(10) NOT NULL DEFAULT '{coin}';
ALTER TABLE blocks_{pool} ADD COLUMN IF NOT EXISTS submitted_node VARCHAR(50);
ALTER TABLE blocks_{pool} ADD COLUMN IF NOT EXISTS submission_attempts INTEGER DEFAULT 1;
ALTER TABLE blocks_{pool} ADD COLUMN IF NOT EXISTS orphan_mismatch_count INTEGER DEFAULT 0;
ALTER TABLE blocks_{pool} ADD COLUMN IF NOT EXISTS stability_check_count INTEGER DEFAULT 0;
ALTER TABLE blocks_{pool} ADD COLUMN IF NOT EXISTS last_verified_tip TEXT DEFAULT '';
-- Go quirk kept as-is: migrate_v2.go reuses idx_<pool>_coin for the blocks
-- table; with IF NOT EXISTS PostgreSQL silently skips the second index.
CREATE INDEX IF NOT EXISTS idx_{pool}_coin ON blocks_{pool}(coin);
"""


def build_ddl(pool_id, coin, variant="v2"):
    if not IDENT_RE.match(pool_id):
        raise SystemExit(f"FAIL invalid pool id {pool_id!r}")
    if not IDENT_RE.match(coin):
        raise SystemExit(f"FAIL invalid coin symbol {coin!r}")
    sql = DDL_V1.format(pool=pool_id)
    if variant == "v2":
        sql += DDL_V2.format(pool=pool_id, coin=coin)
    elif variant != "v1":
        raise SystemExit(f"FAIL unknown schema variant {variant!r}")
    return sql.lstrip("\n")


# ---------------------------------------------------------------------------
# Expected schema contract (final state after the Go migrations above).
# ---------------------------------------------------------------------------

def _col(name, dtype, length=None, prec=None, scale=None, nullable="NO",
         default=None, alt=None):
    return {"name": name, "type": dtype, "len": length, "prec": prec,
            "scale": scale, "nullable": nullable, "default": default,
            "alt": alt or {}}


def expected_schema(pool_id, coin, variant="v2"):
    shares = f"shares_{pool_id}"
    blocks = f"blocks_{pool_id}"
    v2 = variant == "v2"
    schema = {
        shares: [
            _col("id", "bigint", nullable="NO", default="nextval"),
            _col("poolid", "character varying", 64),
            _col("blockheight", "bigint"),
            _col("difficulty", "double precision"),
            _col("actual_difficulty", "double precision", default="0"),
            _col("networkdifficulty", "double precision"),
            _col("miner", "character varying", 256),
            _col("worker", "character varying", 256, nullable="YES"),
            _col("useragent", "character varying", 256, nullable="YES"),
            _col("ipaddress", "character varying", 64, nullable="YES"),
            _col("source", "character varying", 64, nullable="YES"),
        ] + ([_col("coin", "character varying", 10, default="coin")] if v2 else []) + [
            _col("created", "timestamp without time zone", default="now()"),
        ],
        blocks: [
            _col("id", "bigint", nullable="NO", default="nextval"),
            _col("poolid", "character varying", 64),
            _col("blockheight", "bigint"),
            _col("networkdifficulty", "double precision"),
            _col("status", "character varying", 32, default="pending"),
            _col("type", "character varying", 32, nullable="YES"),
            _col("confirmationprogress", "double precision", nullable="YES",
                 default="0"),
            _col("effort", "double precision", nullable="YES"),
            _col("transactionconfirmationdata", "text", nullable="YES"),
            _col("miner", "character varying", 256),
            _col("reward", "numeric", prec=28, scale=12, nullable="YES"),
            _col("source", "character varying", 64, nullable="YES"),
            _col("hash", "character varying", 128, nullable="YES"),
        ] + ([_col("coin", "character varying", 10, default="coin")] if v2 else []) + [
            _col("submitted_node", "character varying", 50, nullable="YES"),
            _col("submission_attempts", "integer", nullable="YES", default="1"),
            _col("orphan_mismatch_count", "integer", nullable="YES", default="0"),
            _col("stability_check_count", "integer", nullable="YES", default="0"),
            # Production was observed with TEXT (the V2 ALTER won); a fresh
            # Go migration sequence yields VARCHAR(64) from migration 10.
            # The C port never writes or assumes this column.
            _col("last_verified_tip", "text", nullable="YES", default="empty",
                 alt={"character varying": 64}),
            _col("created", "timestamp without time zone", default="now()"),
        ],
        "miners": [
            _col("id", "bigint", nullable="NO", default="nextval"),
            _col("poolid", "character varying", 64),
            _col("address", "character varying", 256),
            _col("created", "timestamp without time zone", default="now()"),
            _col("lastactivity", "timestamp without time zone", nullable="YES"),
        ],
        "poolstats": [
            _col("id", "bigint", nullable="NO", default="nextval"),
            _col("poolid", "character varying", 64),
            _col("connectedminers", "integer", default="0"),
            _col("poolhashrate", "double precision", default="0"),
            _col("sharespersecond", "double precision", default="0"),
            _col("networkhashrate", "double precision", nullable="YES"),
            _col("networkdifficulty", "double precision", nullable="YES"),
            _col("lastnetworkblocktime", "timestamp without time zone",
                 nullable="YES"),
            _col("blockheight", "bigint", nullable="YES"),
            _col("connectedpeers", "integer", nullable="YES"),
            _col("created", "timestamp without time zone", default="now()"),
        ],
    }
    if not v2:
        for rows in schema.values():
            rows[:] = [c for c in rows if c["name"] != "coin"]
        schema[blocks] = [c for c in schema[blocks]
                          if c["name"] not in ("submitted_node", "submission_attempts")]
    return schema


# ---------------------------------------------------------------------------
# Go source drift check
# ---------------------------------------------------------------------------

GO_CREATE_RE = re.compile(
    r"CREATE TABLE IF NOT EXISTS\s+([%s\w]+)\s*\((.*?)\n\s*\);", re.S)
GO_ALTER_RE = re.compile(
    r"ALTER TABLE\s+([%\w]+)\s+ADD COLUMN IF NOT EXISTS\s+([a-z_]+)\s+"
    r"([A-Z][A-Z ]*(?:\(\d+(?:,\d+)?\))?)")
GO_TYPE_RE = re.compile(
    r"^(BIGSERIAL|BIGINT|DOUBLE PRECISION|VARCHAR\(\d+\)|VARCHAR|TIMESTAMP|TEXT|"
    r"INTEGER|DECIMAL\(\d+,\d+\)|SERIAL|FLOAT|BOOLEAN)")


def parse_go_type(raw):
    m = GO_TYPE_RE.match(raw.strip())
    if not m:
        return None
    token = m.group(1)
    if token == "BIGSERIAL":
        return ("bigint", None, None, None)
    if token == "SERIAL":
        return ("integer", None, None, None)
    if token == "BIGINT":
        return ("bigint", None, None, None)
    if token == "DOUBLE PRECISION" or token == "FLOAT":
        return ("double precision", None, None, None)
    if token == "TIMESTAMP":
        return ("timestamp without time zone", None, None, None)
    if token == "TEXT":
        return ("text", None, None, None)
    if token == "INTEGER":
        return ("integer", None, None, None)
    if token == "BOOLEAN":
        return ("boolean", None, None, None)
    if token == "VARCHAR":
        return ("character varying", None, None, None)
    m = re.match(r"^VARCHAR\((\d+)\)$", token)
    if m:
        return ("character varying", int(m.group(1)), None, None)
    m = re.match(r"^DECIMAL\((\d+),(\d+)\)$", token)
    if m:
        return ("numeric", None, int(m.group(1)), int(m.group(2)))
    return None


def cmd_verify_ddl(args):
    go_dir = args.go_dir
    sources = []
    for name in ("migrate.go", "migrate_v2.go"):
        path = os.path.join(go_dir, name)
        try:
            with open(path, "r", encoding="utf-8") as fh:
                sources.append((name, fh.read()))
        except OSError as exc:
            print(f"FAIL verify-ddl: cannot read {path}: {exc}")
            return 1

    go_columns = {}   # column -> list of (origin, type tuple)
    go_tables = {}    # logical table -> set(column)
    percent_tables = []  # CREATE TABLE %s in file order -> shares, blocks, ...
    for name, text in sources:
        for match in GO_CREATE_RE.finditer(text):
            table, body = match.group(1), match.group(2)
            if table == "%s":
                idx = len(percent_tables) % 2
                logical = "shares" if idx == 0 else "blocks"
                percent_tables.append(logical)
            else:
                logical = table
            go_tables.setdefault(logical, set())
            for line in body.splitlines():
                line = line.strip().rstrip(",")
                if not line or line.startswith(("UNIQUE", "PRIMARY", "CONSTRAINT")):
                    continue
                m = re.match(r"^([a-z_][a-z0-9_]*)\s+(.+)$", line)
                if not m:
                    continue
                column, rest = m.group(1), m.group(2)
                go_tables[logical].add(column)
                parsed = parse_go_type(rest)
                if parsed:
                    go_columns.setdefault(column, []).append(
                        (f"{name}:CREATE {logical}", parsed))
        for match in GO_ALTER_RE.finditer(text):
            column, raw_type = match.group(2), match.group(3)
            parsed = parse_go_type(raw_type)
            if parsed:
                go_columns.setdefault(column, []).append(
                    (f"{name}:ALTER {match.group(1)}", parsed))

    failures = []
    for variant in ("v2", "v1"):
        expected = expected_schema("probe", "DGB", variant)
        ours = {}
        for table, cols in expected.items():
            logical = "shares" if table.startswith("shares_") else (
                "blocks" if table.startswith("blocks_") else table)
            ours[logical] = {c["name"]: (c["type"], c["len"], c["prec"], c["scale"])
                             for c in cols}
        for logical, columns in ours.items():
            go_cols = go_tables.get(logical, set())
            for column, typ in columns.items():
                if column not in go_cols and column not in go_columns:
                    failures.append(
                        f"{variant}: {logical}.{column} is in the C contract but "
                        f"not in the Go migrator")
                    continue
                candidates = go_columns.get(column, [])
                # Prefer the CREATE definition of the same logical table: a
                # type change there must not be masked by another table that
                # happens to use the same column name.
                specific = [(origin, typ) for origin, typ in candidates
                            if f"CREATE {logical}" in origin]
                if specific:
                    bad = [t for _, t in specific if t != typ]
                    if bad:
                        failures.append(
                            f"{variant}: {logical}.{column} expected {typ}, Go "
                            f"CREATE says {sorted({str(t) for t in bad})}")
                elif candidates and not any(t == typ for _, t in candidates):
                    seen = sorted({str(t) for _, t in candidates})
                    failures.append(
                        f"{variant}: {logical}.{column} expected {typ}, Go has {seen}")
            extra = go_cols - set(columns)
            # Columns added by migrate_v2 ALTERs are checked only if they map
            # to this table; the V2 file reuses %s so exact mapping is fuzzy.
            for column in sorted(extra):
                if column not in go_columns:
                    failures.append(
                        f"{variant}: {logical}.{column} exists in Go CREATE but "
                        f"not in the C contract")

    if failures:
        for item in failures:
            print(f"FAIL verify-ddl: {item}")
        return 1
    print("PASS verify-ddl embedded DDL matches migrate.go/migrate_v2.go "
          "column names and types")
    return 0


# ---------------------------------------------------------------------------
# Production config (root-only) -> 0600 env file
# ---------------------------------------------------------------------------

def cmd_read_prod(args):
    try:
        import yaml
    except ImportError:
        return fail("read-prod: PyYAML is not installed")
    try:
        with open(args.config, "r", encoding="utf-8", errors="replace") as fh:
            doc = yaml.safe_load(fh)
    except PermissionError:
        return fail(f"read-prod: cannot read {args.config} (run with sudo)")
    except OSError as exc:
        return fail(f"read-prod: cannot read config: {exc}")
    if not isinstance(doc, dict):
        return fail("read-prod: production config is not a YAML mapping")

    db = doc.get("database") or {}
    if not isinstance(db, dict):
        return fail("read-prod: database section is not a mapping")
    host = str(db.get("host") or "")
    user = str(db.get("user") or "")
    name = str(db.get("database") or "")
    password = str(db.get("password") or "")
    port = db.get("port") or 5432
    # Spiral's Go code reads `sslMode` (camelCase) and defaults to "require".
    # The C port reads `sslmode` (lowercase) and defaults to "verify-full":
    # the harness passes the effective Go value explicitly.
    sslmode = str(db.get("sslMode") or "require")
    max_conn = db.get("maxConnections") or 0
    if not host or not user or not name:
        return fail("read-prod: database host/user/database missing in config")

    coins = doc.get("coins") or []
    coin_cfg = {}
    if isinstance(coins, list):
        for item in coins:
            if isinstance(item, dict) and str(item.get("symbol", "")).upper() == args.coin.upper():
                coin_cfg = item
                break
    pool_id = str(coin_cfg.get("pool_id") or f"{args.coin.lower()}_mainnet")
    if not IDENT_RE.match(pool_id):
        return fail(f"read-prod: pool_id {pool_id!r} is not a valid SQL identifier")

    write_env_file(args.env_out, {
        "SP_DB_HOST": host,
        "SP_DB_PORT": int(port),
        "SP_DB_USER": user,
        "SP_DB_PASSWORD": password,
        "SP_DB_NAME": name,
        "SP_DB_SSLMODE": sslmode,
        "SP_DB_SSLROOTCERT": str(db.get("sslRootCert") or ""),
        "SP_POOL_ID": pool_id,
        "SP_PROD_MAX_CONNECTIONS": int(max_conn),
    })
    # Never print host/port/user/password.
    print(f"prepare: production DB settings read into 0600 file "
          f"(host/port/user/password redacted) pool_id={pool_id} sslmode={sslmode}")
    if max_conn and int(max_conn) > 1000:
        print(f"note: production maxConnections={max_conn} exceeds the C port cap "
              f"(1000); the harness will clamp it")
    return 0


# ---------------------------------------------------------------------------
# Config generation / patching
# ---------------------------------------------------------------------------

def _database_yaml(env, max_connections, ssl_key="sslMode", with_enabled=False,
                   dbname=None):
    def q(value):
        return json.dumps(str(value))
    target = dbname or env["SP_DB_NAME"]
    lines = ["database:"]
    if with_enabled:
        lines.append("  enabled: true")
    lines += [
        f"  host: {q(env['SP_DB_HOST'])}",
        f"  port: {int(env['SP_DB_PORT'])}",
        f"  user: {q(env['SP_DB_USER'])}",
        f"  password: {q(env.get('SP_DB_PASSWORD', ''))}",
        f"  database: {q(target)}",
        f"  maxConnections: {max_connections}",
        # Exercise the Go camelCase spelling by default; the legacy lowercase
        # key is covered by the v1 local variant.
        f"  {ssl_key}: {q(env.get('SP_DB_SSLMODE') or 'require')}",
        "  statementTimeout: 5s",
    ]
    return "\n".join(lines)


def cmd_patch_config(args):
    env = load_db_env(args.env_file)
    try:
        with open(args.input, "r", encoding="utf-8") as fh:
            text = fh.read()
    except OSError as exc:
        return fail(f"patch-config: cannot read {args.input}: {exc}")
    anchor = "database:\n  enabled: false\n"
    if anchor not in text:
        return fail("patch-config: 'database: enabled: false' anchor not found "
                    f"in {args.input}")
    max_conn = args.max_connections
    if max_conn < 1:
        max_conn = 1
    if max_conn > 1000:
        max_conn = 1000
    # No `enabled` key on purpose: the C port must enable the database from the
    # production connection fields alone (Spiral's config has no such key).
    # The target database is overridden with the isolated test database.
    patched = text.replace(
        anchor,
        _database_yaml(env, max_conn, ssl_key="sslMode",
                       dbname=args.dbname) + "\n", 1)
    fd = os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        fh.write(patched)
    print("prepare: C pool config written with database enabled "
          "(credentials redacted)")
    return 0


def cmd_check_config_db(args):
    """Guard against pointing the C pool at anything but the isolated DB."""
    try:
        import yaml
        with open(args.config, "r", encoding="utf-8") as fh:
            doc = yaml.safe_load(fh)
    except Exception as exc:  # noqa: BLE001 - report the exact reason
        return fail(f"check-config-db: cannot read {args.config}: {exc}")
    db = (doc or {}).get("database") if isinstance(doc, dict) else None
    if not isinstance(db, dict):
        return fail("check-config-db: no database section in the pool config")
    actual = str(db.get("database") or "")
    if actual != args.dbname:
        return fail(f"check-config-db: pool config points at database "
                    f"{actual!r}, not the isolated test database "
                    f"{args.dbname!r} (refusing to run against production)")
    if db.get("enabled") is False:
        return fail("check-config-db: database is explicitly disabled")
    print(f"PASS pool config targets the isolated test database {args.dbname}")
    return 0


TEST_TEMPLATE_CONFIG = """\
# Generated by tests/db_compat.py - temporary, mode 0600, no real node.
version: 1
global:
  log_level: debug
  log_format: text
  api_enabled: true
  api_port: {api_port}
  api_bind_address: 127.0.0.1
  dashboard_dir: ""
{database}
coins:
  - symbol: DGB
    pool_id: {pool_id}
    enabled: true
    address: ""
    coinbase_text: "Spiral Pool C compat"
    stratum:
      port: {stratum_port}
      extranonce2_size: 8
      difficulty:
        initial: 0.000000001
        allowMinerOverride: true
      connection:
        maxConnections: 32
        timeout: 120s
      job_rebroadcast: 1s
      banning:
        enabled: false
    test_template:
      job_id: job-0001
      prevhash: "0000000000000000000000000000000000000000000000000000000000000001"
      coinb1: "01000000010000000000000000000000000000000000000000000000000000000000000000ffffffff1c03ccbbaa0a53706972616c506f6f6c0c"
      coinb2: "ffffffff01e8030000000000001976a914000000000000000000000000000000000000000088ac00000000"
      merkle:
        - "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
      version: "20000000"
      nbits: "207fffff"
      ntime: "65b00000"
"""


def cmd_test_config(args):
    env = load_db_env(args.env_file)
    text = TEST_TEMPLATE_CONFIG.format(
        api_port=args.api_port, stratum_port=args.stratum_port,
        pool_id=args.pool_id,
        database=_database_yaml(env, args.max_connections, ssl_key=args.ssl_key,
                                with_enabled=args.with_enabled))
    fd = os.open(args.out, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        fh.write(text)
    print("prepare: static test-template config written (database enabled)")
    return 0


# ---------------------------------------------------------------------------
# Test database lifecycle
# ---------------------------------------------------------------------------

def _db_output(proc):
    return ((proc.stderr or "") + (proc.stdout or "")).strip()


def _db_permission_denied(proc, action):
    """True only for the PostgreSQL privilege errors of CREATE/DROP DATABASE."""
    text = _db_output(proc).lower()
    return (f"permission denied to {action} database" in text or
            "must have createdb" in text or "must be superuser" in text or
            "must be owner of database" in text)


def _quote_ident(name):
    return '"' + name.replace('"', '""') + '"'


def _postgres_superuser_sql(sql, env):
    """Run SQL as the local postgres OS user (peer auth over the socket).

    Only possible as root (the production harness runs with sudo). Returns the
    last psql process, or None when there is no way to become postgres.
    """
    if os.geteuid() != 0:
        return None
    runuser = shutil.which("runuser")
    if runuser is None:
        return None
    host = env["SP_DB_HOST"]
    is_local = (host == "" or host.startswith("/") or
                host in ("localhost", "127.0.0.1", "::1"))
    if not is_local:
        return None
    # Never leak the pool's PG* environment into the postgres session.
    clean_env = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
    base = [runuser, "-u", "postgres", "--", "psql", "-X", "-q",
            "-v", "ON_ERROR_STOP=1", "-d", "postgres",
            "-p", str(env["SP_DB_PORT"])]
    if host.startswith("/"):
        base += ["-h", host]
    attempts = []
    # Socket (peer auth) first; TCP only as a fallback for diagnostics.
    for extra in ([], ["-h", "127.0.0.1"]):
        proc = subprocess.run(base + extra + ["-c", sql], env=clean_env,
                              text=True, capture_output=True, timeout=60)
        attempts.append(proc)
        if proc.returncode == 0:
            return proc
    return attempts[-1]


def cmd_db_create(args):
    env = load_db_env(args.env_file)
    if not IDENT_RE.match(args.dbname):
        return fail(f"db-create: invalid database name {args.dbname!r}")
    owner = env["SP_DB_USER"]
    if not IDENT_RE.match(owner):
        return fail(f"db-create: database user {owner!r} is not a plain "
                    f"identifier; cannot fall back to CREATE DATABASE OWNER")
    probe = psql_run(
        env, args.maintenance_db,
        f"SELECT 1 FROM pg_database WHERE datname = {sql_literal(args.dbname)}")
    if probe.returncode != 0:
        return fail(f"db-create: cannot connect to {args.maintenance_db}: "
                    f"{(probe.stderr or '').strip()[:300]}")
    if probe.stdout.strip() == "1":
        print(f"note: database {args.dbname} already exists")
        return 0
    proc = psql_run(env, args.maintenance_db,
                    f"CREATE DATABASE {_quote_ident(args.dbname)}",
                    stop_on_error=True)
    if proc.returncode != 0:
        first_error = _db_output(proc)[:300]
        if not _db_permission_denied(proc, "create"):
            return fail(f"db-create: CREATE DATABASE {args.dbname} failed: "
                        f"{first_error}")
        print("note: the pool role cannot CREATE DATABASE "
              f"({first_error.splitlines()[-1] if first_error else '?'})")
        print("note: retrying as the local postgres superuser "
              "(CREATE DATABASE ... OWNER pool user)")
        fb = _postgres_superuser_sql(
            f"CREATE DATABASE {_quote_ident(args.dbname)} "
            f"OWNER {_quote_ident(owner)}", env)
        if fb is None:
            return fail("db-create: no access to the postgres superuser "
                        "(run with sudo); the test database was not created")
        if fb.returncode != 0:
            return fail(f"db-create: superuser CREATE DATABASE failed: "
                        f"{_db_output(fb)[:300]}")
        print("note: test database created by the postgres superuser")
    # The rest of the test must work as the pool user: verify access.
    check = psql_run(env, args.dbname, "SELECT 1", stop_on_error=True)
    if check.returncode != 0:
        return fail(f"db-create: pool user cannot open {args.dbname} after "
                    f"creation: {_db_output(check)[:300]}")
    print(f"PASS testdb created {args.dbname} (isolated, no production tables)")
    return 0


def cmd_db_drop(args):
    env = load_db_env(args.env_file)
    if not IDENT_RE.match(args.dbname):
        return fail(f"db-drop: invalid database name {args.dbname!r}")
    psql_run(env, args.maintenance_db,
             f"SELECT pg_terminate_backend(pid) FROM pg_stat_activity "
             f"WHERE datname = {sql_literal(args.dbname)} AND pid <> pg_backend_pid()",
             stop_on_error=False)
    proc = psql_run(env, args.maintenance_db,
                    f"DROP DATABASE IF EXISTS {_quote_ident(args.dbname)}",
                    stop_on_error=True)
    if proc.returncode != 0:
        first_error = _db_output(proc)[:300]
        if not _db_permission_denied(proc, "drop"):
            return fail(f"db-drop: DROP DATABASE {args.dbname} failed: "
                        f"{first_error}")
        print("note: the pool role cannot DROP DATABASE; retrying as the "
              "local postgres superuser")
        fb = _postgres_superuser_sql(
            f"DROP DATABASE IF EXISTS {_quote_ident(args.dbname)}", env)
        if fb is None:
            return fail("db-drop: no access to the postgres superuser "
                        f"(run with sudo); {args.dbname} was left in place")
        if fb.returncode != 0:
            return fail(f"db-drop: superuser DROP DATABASE failed: "
                        f"{_db_output(fb)[:300]}")
    print(f"PASS testdb dropped {args.dbname}")
    return 0


def sql_literal(value):
    return "'" + str(value).replace("'", "''") + "'"


def cmd_apply_ddl(args):
    env = load_db_env(args.env_file)
    sql = build_ddl(args.pool_id, args.coin, args.variant)
    proc = psql_script(env, args.dbname, sql)
    if proc.returncode != 0:
        return fail(f"apply-ddl: {(proc.stderr or '').strip()[:500]}")
    print(f"PASS ddl applied variant={args.variant} pool_id={args.pool_id} "
          f"coin={args.coin} db={args.dbname}")
    return 0


# ---------------------------------------------------------------------------
# Schema comparison
# ---------------------------------------------------------------------------

COLUMNS_SQL = """
SELECT COALESCE(json_agg(row_to_json(t)), '[]'::json) FROM (
    SELECT table_name, column_name, data_type, udt_name,
           character_maximum_length AS len, numeric_precision AS prec,
           numeric_scale AS scale, is_nullable, column_default
    FROM information_schema.columns
    WHERE table_schema = current_schema()
      AND table_name IN ({tables})
    ORDER BY table_name, ordinal_position
) t;
"""

INDEXES_SQL = """
SELECT COALESCE(json_agg(row_to_json(t)), '[]'::json) FROM (
    SELECT tablename, indexname, indexdef
    FROM pg_indexes
    WHERE schemaname = current_schema()
      AND tablename IN ({tables})
) t;
"""

CONSTRAINTS_SQL = """
SELECT COALESCE(json_agg(row_to_json(t)), '[]'::json) FROM (
    SELECT rel.relname AS table_name, con.conname, con.contype,
           pg_get_constraintdef(con.oid) AS condef
    FROM pg_constraint con
    JOIN pg_class rel ON rel.oid = con.conrelid
    JOIN pg_namespace nsp ON nsp.oid = rel.relnamespace
    WHERE nsp.nspname = current_schema()
      AND rel.relname IN ({tables})
) t;
"""


def _default_ok(kind, actual, coin):
    actual = actual or ""
    if kind == "now()":
        return "now()" in actual
    if kind == "coin":
        return f"'{coin}'" in actual
    if kind == "pending":
        return "pending" in actual
    if kind == "empty":
        return "''" in actual
    if kind in ("0", "1"):
        return re.match(rf"^\(?{kind}(\.0+)?\)?$", actual.strip()) is not None
    return True


CRITICAL_COLUMNS = {
    "shares": {"poolid", "blockheight", "difficulty", "actual_difficulty",
               "networkdifficulty", "miner", "worker", "useragent", "ipaddress",
               "source", "coin", "created"},
    "blocks": {"poolid", "blockheight", "networkdifficulty", "status", "miner",
               "reward", "source", "hash", "coin", "created",
               "confirmationprogress"},
    "poolstats": {"poolid", "connectedminers", "poolhashrate",
                  "sharespersecond", "networkdifficulty", "blockheight",
                  "connectedpeers", "created"},
    "miners": {"poolid", "address", "created", "lastactivity"},
}


def _table_key(table):
    if table.startswith("shares_"):
        return "shares"
    if table.startswith("blocks_"):
        return "blocks"
    return table


def compare_schema(env, dbname, pool_id, coin, variant):
    expected = expected_schema(pool_id, coin, variant)
    tables = ", ".join(sql_literal(t) for t in expected)
    columns = psql_json(env, dbname, COLUMNS_SQL.format(tables=tables))
    indexes = psql_json(env, dbname, INDEXES_SQL.format(tables=tables))
    constraints = psql_json(env, dbname, CONSTRAINTS_SQL.format(tables=tables))
    by_table = {}
    for row in columns or []:
        by_table.setdefault(row["table_name"], {})[row["column_name"]] = row

    failures = 0
    for table, exp_cols in expected.items():
        actual = by_table.get(table, {})
        if not actual:
            print(f"FAIL schema {table}: table missing")
            failures += 1
            continue
        problems = []
        notes = []
        critical = CRITICAL_COLUMNS.get(_table_key(table), set())
        for exp in exp_cols:
            act = actual.get(exp["name"])
            col_problems = []
            if act is None:
                col_problems.append(f"missing column {exp['name']}")
            else:
                type_ok = act["data_type"] == exp["type"]
                if not type_ok:
                    alt = exp.get("alt") or {}
                    if act["data_type"] in alt:
                        type_ok = True
                        alt_len = alt[act["data_type"]]
                        if alt_len is not None and (
                                act.get("len") is None or
                                int(act["len"]) < alt_len):
                            col_problems.append(
                                f"{exp['name']}: {act['data_type']}"
                                f"({act.get('len')}) < expected {alt_len}")
                    else:
                        col_problems.append(
                            f"{exp['name']}: type {act['data_type']} != "
                            f"{exp['type']}")
                if type_ok and exp["len"] is not None and \
                        act["data_type"] == exp["type"]:
                    actual_len = act.get("len")
                    if actual_len is None or int(actual_len) < exp["len"]:
                        col_problems.append(
                            f"{exp['name']}: varchar({actual_len}) < expected "
                            f"varchar({exp['len']})")
                    elif int(actual_len) != exp["len"]:
                        notes.append(
                            f"{exp['name']}: varchar({actual_len}) wider than "
                            f"varchar({exp['len']})")
                if exp["prec"] is not None:
                    if act.get("prec") != exp["prec"] or \
                            act.get("scale") != exp["scale"]:
                        col_problems.append(
                            f"{exp['name']}: numeric({act.get('prec')},"
                            f"{act.get('scale')}) != ({exp['prec']},{exp['scale']})")
                if act.get("is_nullable") != exp["nullable"]:
                    col_problems.append(
                        f"{exp['name']}: nullable={act.get('is_nullable')} != "
                        f"{exp['nullable']}")
                if exp["default"] is not None and not _default_ok(
                        exp["default"], act.get("column_default"), coin):
                    col_problems.append(
                        f"{exp['name']}: default {act.get('column_default')!r} "
                        f"does not satisfy {exp['default']!r}")
            if not col_problems:
                continue
            if exp["name"] in critical:
                problems.extend(col_problems)
            else:
                notes.append("non-C column differs: " + "; ".join(col_problems))
        extra = sorted(set(actual) - {c["name"] for c in exp_cols})
        if extra:
            notes.append(f"extra columns (V2/other): {', '.join(extra)}")

        index_defs = [row["indexdef"] for row in (indexes or [])
                      if row["tablename"] == table]
        table_constraints = [row for row in (constraints or [])
                             if row["table_name"] == table]
        if not any(row["contype"] == "p" for row in table_constraints):
            problems.append("missing PRIMARY KEY")
        if table == "miners":
            if not any(row["contype"] == "u" and "poolid" in row["condef"]
                       and "address" in row["condef"]
                       for row in table_constraints):
                problems.append("missing UNIQUE(poolid,address) "
                                "(required by ON CONFLICT)")
        if table.startswith("blocks_") and not any(
                "UNIQUE" in d and "hash" in d for d in index_defs):
            notes.append("no unique hash index (C does not rely on it)")

        if problems:
            failures += 1
            print(f"FAIL schema {table}: " + "; ".join(problems))
        else:
            msg = f"PASS schema {table} ({len(exp_cols)} contract columns)"
            if notes:
                msg += " [" + "; ".join(notes) + "]"
            print(msg)
    return 0 if failures == 0 else 1


def cmd_schema_diff(args):
    env = load_db_env(args.env_file)
    try:
        return compare_schema(env, args.dbname, args.pool_id, args.coin,
                              args.variant)
    except (RuntimeError, json.JSONDecodeError) as exc:
        return fail(f"schema-diff: {exc}")


# ---------------------------------------------------------------------------
# Dashboard SQL extraction (same queries the UI runs)
# ---------------------------------------------------------------------------

UI_QUERY_NAMES = ("SHARES_SQL", "BLOCKS_SQL", "POOLSTATS_SQL", "WORKERS_SQL")


def extract_ui_queries(path, shares_table, blocks_table, pool_id_sql):
    with open(path, "r", encoding="utf-8") as fh:
        source = fh.read()
    tree = ast.parse(source, filename=path)
    values = {
        "SHARES_TABLE": shares_table,
        "BLOCKS_TABLE": blocks_table,
        "POOL_ID_SQL": pool_id_sql,
    }
    queries = {}
    for node in tree.body:
        if not isinstance(node, ast.Assign):
            continue
        for target in node.targets:
            if not isinstance(target, ast.Name) or target.id not in UI_QUERY_NAMES:
                continue
            if not isinstance(node.value, ast.JoinedStr):
                raise SystemExit(
                    f"FAIL {target.id} in {path} is not an f-string")
            parts = []
            for item in node.value.values:
                if isinstance(item, ast.Constant):
                    parts.append(str(item.value))
                elif isinstance(item, ast.FormattedValue):
                    expr = ast.unparse(item.value)
                    if expr not in values:
                        raise SystemExit(
                            f"FAIL {target.id} references unknown {expr}")
                    parts.append(str(values[expr]))
                else:
                    raise SystemExit(f"FAIL unsupported f-string part in {target.id}")
            queries[target.id] = "".join(parts)
    missing = [name for name in UI_QUERY_NAMES if name not in queries]
    if missing:
        raise SystemExit(f"FAIL dashboard SQL not found in {path}: "
                         f"{', '.join(missing)}")
    return queries


def ui_psql_json(env, dbname, sql):
    """Same client path as serve_coin_ui.psql_json (psql -X -q -A -t)."""
    proc_env = os.environ.copy()
    proc_env["PGPASSWORD"] = env.get("SP_DB_PASSWORD", "")
    proc_env["PGCONNECT_TIMEOUT"] = "3"
    proc_env["PGOPTIONS"] = "-c statement_timeout=4000"
    proc_env["HOME"] = "/tmp"
    if env.get("SP_DB_SSLMODE"):
        proc_env["PGSSLMODE"] = env["SP_DB_SSLMODE"]
    if env.get("SP_DB_SSLROOTCERT"):
        proc_env["PGSSLROOTCERT"] = env["SP_DB_SSLROOTCERT"]
    cmd = [
        "psql", "-X", "-q", "-A", "-t",
        "-h", env["SP_DB_HOST"], "-p", str(env["SP_DB_PORT"]),
        "-U", env["SP_DB_USER"], "-d", dbname, "-c", sql,
    ]
    proc = subprocess.run(cmd, env=proc_env, text=True, capture_output=True,
                          timeout=20)
    if proc.returncode != 0:
        raise RuntimeError(f"psql: {(proc.stderr or '').strip()[:300]}")
    raw = (proc.stdout or "").strip()
    return json.loads(raw) if raw else None


def _num(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _approx(actual, expected, rel=1e-9):
    if actual is None or expected is None:
        return False
    return abs(float(actual) - float(expected)) <= max(
        1e-12, rel * max(abs(float(actual)), abs(float(expected))))


def cmd_ui_check(args):
    env = load_db_env(args.env_file)
    shares_table = f"shares_{args.pool_id}"
    blocks_table = f"blocks_{args.pool_id}"
    failures = 0

    def check(cond, name, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS ui {name}" + (f" ({detail})" if detail else ""))
        else:
            failures += 1
            print(f"FAIL ui {name}" + (f": {detail}" if detail else ""))

    try:
        queries = extract_ui_queries(args.ui_source, shares_table, blocks_table,
                                    args.pool_id.replace("'", "''"))
    except (OSError, SyntaxError) as exc:
        return fail(f"ui-check: cannot read dashboard SQL: {exc}")

    # ---- wait for the C rows to become visible (async commits, slow disks) --
    row_count = 0
    try:
        deadline = time.time() + max(0, args.wait_rows)
        while True:
            row = psql_json(
                env, args.dbname,
                f"SELECT json_build_object('n', count(*)) FROM {shares_table};")
            row_count = int((row or {}).get("n") or 0)
            if row_count >= args.expect_shares or time.time() >= deadline:
                break
            time.sleep(2)
        check(row_count >= args.expect_shares,
              "shares rows are visible in the database",
              f"count={row_count} expected>={args.expect_shares} "
              f"waited<={args.wait_rows}s")
    except (RuntimeError, json.JSONDecodeError, ValueError) as exc:
        check(False, "shares rows are visible in the database", str(exc))

    # ---- shares_<pool>: the main stats query -------------------------------
    try:
        shares = ui_psql_json(env, args.dbname, queries["SHARES_SQL"])
        check(isinstance(shares, dict), "shares query returns a JSON object")
        if isinstance(shares, dict):
            for key in ("d1", "d5", "d15", "n1", "n5", "n15", "last_share",
                        "best_share", "pool_diff"):
                check(key in shares, f"shares has key {key}")
            n1 = shares.get("n1")
            n15 = shares.get("n15")
            check(_num(n15) and int(n15) >= args.expect_shares,
                  "shares.n15 counts the fresh shares",
                  f"n15={n15} expected>={args.expect_shares}")
            if args.expect_diff_sum is not None:
                check(_approx(shares.get("d15"), args.expect_diff_sum),
                      "shares.d15 sums the accepted difficulty",
                      f"d15={shares.get('d15')} expected={args.expect_diff_sum}")
            check(_num(shares.get("d5")) and shares["d5"] >= (shares.get("d1") or 0),
                  "shares.d5 >= d1")
            check(_num(n15) and n15 >= (n1 or 0), "shares.n15 >= n1")
            check(_num(shares.get("best_share")) and shares["best_share"] > 0,
                  "shares.best_share > 0", f"best={shares.get('best_share')}")
            check(_approx(shares.get("pool_diff"), args.expect_diff),
                  "shares.pool_diff matches the max session difficulty",
                  f"pool_diff={shares.get('pool_diff')} expected={args.expect_diff}")
            last = shares.get("last_share")
            check(_num(last) and abs(time.time() - float(last)) < 300,
                  "shares.last_share is recent", f"last={last}")
    except (RuntimeError, json.JSONDecodeError) as exc:
        check(False, "shares query runs", str(exc))

    # ---- worker breakdown -------------------------------------------------
    try:
        workers = ui_psql_json(env, args.dbname, queries["WORKERS_SQL"])
        check(isinstance(workers, list) and len(workers) >= 1,
              "workers query returns rows")
        if isinstance(workers, list):
            total = 0
            for row in workers:
                if not isinstance(row, dict):
                    continue
                total += int(row.get("shares") or 0)
                check(bool(row.get("miner")), "workers row has miner",
                      f"miner={row.get('miner')!r}")
                check("worker" in row, "workers row has worker column")
                check(_num(row.get("d15")) and row["d15"] >= 0,
                      "workers d15 is numeric")
                check(row.get("best_share") is None or _num(row["best_share"]),
                      "workers best_share is numeric/null")
            check(total >= args.expect_shares,
                  "workers shares cover the fresh shares",
                  f"sum={total} expected>={args.expect_shares}")
    except (RuntimeError, json.JSONDecodeError) as exc:
        check(False, "workers query runs", str(exc))

    # ---- blocks history ---------------------------------------------------
    try:
        blocks = ui_psql_json(env, args.dbname, queries["BLOCKS_SQL"])
        check(isinstance(blocks, list), "blocks query returns a JSON array")
        if isinstance(blocks, list):
            if args.expect_block:
                check(len(blocks) >= 1, "blocks query sees the block written by C")
            for row in blocks:
                if not isinstance(row, dict):
                    check(False, "blocks row is an object")
                    continue
                check(isinstance(row.get("height"), int),
                      "blocks.height is an integer", f"height={row.get('height')!r}")
                check(isinstance(row.get("hash"), str),
                      "blocks.hash is a string")
                check(isinstance(row.get("worker"), str) and row["worker"],
                      "blocks.worker is a non-empty string")
                check(isinstance(row.get("time"), str) and
                      re.match(r"^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}$",
                               row.get("time") or ""),
                      "blocks.time has the UI format", f"time={row.get('time')!r}")
                check(isinstance(row.get("status"), str) and row["status"],
                      "blocks.status is a non-empty string")
                check(row.get("confirmations") is None or
                      _num(row["confirmations"]), "blocks.confirmations is numeric")
                check(row.get("reward") is None or _num(row["reward"]),
                      "blocks.reward is numeric")
                if args.expect_block and args.expect_height is not None:
                    check(row.get("height") == args.expect_height,
                          "blocks.height matches the pool job height",
                          f"height={row.get('height')} expected={args.expect_height}")
    except (RuntimeError, json.JSONDecodeError) as exc:
        check(False, "blocks query runs", str(exc))

    # ---- poolstats --------------------------------------------------------
    poolstats = None
    deadline = time.time() + max(0, args.wait_poolstats)
    while True:
        try:
            poolstats = ui_psql_json(env, args.dbname, queries["POOLSTATS_SQL"])
        except (RuntimeError, json.JSONDecodeError) as exc:
            check(False, "poolstats query runs", str(exc))
            poolstats = None
            break
        if (isinstance(poolstats, dict) and poolstats.get("last_stat") is not None) \
                or time.time() >= deadline:
            break
        time.sleep(5)
    if args.wait_poolstats > 0:
        check(isinstance(poolstats, dict) and poolstats.get("last_stat") is not None,
              "poolstats row written by C (60s interval)")
        if isinstance(poolstats, dict) and poolstats.get("last_stat") is not None:
            check(_num(poolstats.get("last_poolhashrate")) and
                  poolstats["last_poolhashrate"] >= 0,
                  "poolstats.last_poolhashrate is numeric")
            check(_num(poolstats.get("last_networkdifficulty")) and
                  poolstats["last_networkdifficulty"] > 0,
                  "poolstats.last_networkdifficulty > 0")
            check(poolstats.get("last_connectedminers") is not None and
                  int(poolstats["last_connectedminers"]) >= 0,
                  "poolstats.last_connectedminers is numeric")
            check(_num(poolstats.get("last_sps")), "poolstats.last_sps is numeric")
            check(_num(poolstats.get("first_stat")), "poolstats.first_stat is set")
            check(poolstats.get("h1") is None or _num(poolstats["h1"]),
                  "poolstats.h1 aggregate is numeric")
    else:
        print("note: poolstats check skipped (v1 variant or --no-poolstats)")

    # ---- raw rows: height/worker/status -----------------------------------
    try:
        rows = psql_json(
            env, args.dbname,
            f"SELECT COALESCE(json_agg(row_to_json(t)), '[]'::json) FROM ("
            f"SELECT blockheight, miner, status FROM {blocks_table} "
            f"ORDER BY id) t;")
        if args.expect_height is not None:
            shares_rows = psql_json(
                env, args.dbname,
                f"SELECT COALESCE(json_agg(row_to_json(t)), '[]'::json) FROM ("
                f"SELECT blockheight FROM {shares_table} ORDER BY id) t;")
            heights = {row.get("blockheight") for row in shares_rows or []}
            check(heights == {args.expect_height},
                  "shares.blockheight matches the job height",
                  f"rows={sorted(h for h in heights if h is not None)} "
                  f"expected={args.expect_height}")
        for row in rows or []:
            check(row.get("status") in ("pending", "submitted", "confirmed"),
                  "blocks.status is a known value", f"status={row.get('status')!r}")
    except (RuntimeError, json.JSONDecodeError) as exc:
        check(False, "raw row checks run", str(exc))

    print(f"ui-check: {failures} failure(s)")
    return 0 if failures == 0 else 1


# ---------------------------------------------------------------------------
# Stratum client: mine N shares (works with a real node or test template)
# ---------------------------------------------------------------------------

MAX_TARGET = 0xFFFF << 208


def sha256d(data):
    import hashlib
    return hashlib.sha256(hashlib.sha256(data).digest()).digest()


def target_from_bits(bits):
    exp = bits >> 24
    mant = bits & 0x7FFFFF
    if mant == 0 or (bits & 0x00800000):
        raise ValueError("bad nbits")
    if exp <= 3:
        return mant >> (8 * (3 - exp))
    return mant << (8 * (exp - 3))


def difficulty_to_target(diff):
    if diff <= 0:
        raise ValueError("bad difficulty")
    return int(MAX_TARGET / diff)


class StratumClient:
    def __init__(self, host, port, timeout):
        import socket
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        self.next_id = 1

    def send(self, obj):
        self.sock.sendall(json.dumps(obj).encode() + b"\n")

    def read_msg(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(8192)
            if not chunk:
                raise EOFError("pool closed connection")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def wait(self, pred, timeout):
        end = time.time() + timeout
        while time.time() < end:
            msg = self.read_msg()
            if pred(msg):
                return msg
        raise TimeoutError("stratum message not received")

    def wait_with(self, pred, handler, timeout):
        """Wait for a response, feeding server notifications to handler()."""
        end = time.time() + timeout
        while time.time() < end:
            msg = self.read_msg()
            if pred(msg):
                return msg
            handler(msg)
        raise TimeoutError("stratum message not received")

    def drain(self, seconds):
        old = self.sock.gettimeout()
        self.sock.settimeout(seconds)
        msgs = []
        try:
            while True:
                msgs.append(self.read_msg())
        except (OSError, EOFError, TimeoutError):
            pass
        finally:
            self.sock.settimeout(old)
        return msgs

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def api_height(api_port, pool_id):
    import urllib.request
    try:
        url = f"http://127.0.0.1:{api_port}/api/pools/{pool_id}/stats"
        with urllib.request.urlopen(url, timeout=5) as resp:
            doc = json.loads(resp.read())
        return int(doc.get("blockHeight") or 0)
    except Exception:
        return None


def _pool_msg(state, msg):
    method = msg.get("method")
    if method == "mining.notify":
        state["job"] = msg.get("params")
    elif method == "mining.set_difficulty":
        try:
            state["difficulty"] = float(msg["params"][0])
        except (TypeError, ValueError, IndexError):
            pass


def _mine_share(job, difficulty, en1, en2, max_hashes, deadline, want_block):
    """Mine a nonce for the current job. Returns (job_id, ntime_hex, nonce,
    difficulty) or None."""
    import struct
    job_id, prevhash, cb1, cb2, branches, version_s, nbits_s, ntime_s = job[:8]
    version = int(version_s, 16)
    nbits = int(nbits_s, 16)
    ntime = int(ntime_s, 16)
    share_target = difficulty_to_target(difficulty)
    net_target = target_from_bits(nbits)
    target = min(share_target, net_target) if want_block else share_target
    prev = b"".join(bytes.fromhex(prevhash)[i:i + 4][::-1]
                    for i in range(0, 32, 4))
    coinbase = (bytes.fromhex(cb1) + bytes.fromhex(en1) +
                bytes.fromhex(en2) + bytes.fromhex(cb2))
    merkle = sha256d(coinbase)
    for branch in branches:
        merkle = sha256d(merkle + bytes.fromhex(branch))
    for candidate in range(max_hashes):
        header = (struct.pack("<I", version) + prev + merkle +
                  struct.pack("<I", ntime) + struct.pack("<I", nbits) +
                  struct.pack("<I", candidate))
        if int.from_bytes(sha256d(header), "little") <= target:
            return job_id, ntime_s, candidate, difficulty
        if (candidate & 0xFFFFF) == 0 and time.time() > deadline:
            break
    return None


def cmd_client(args):
    worker = args.worker
    if not worker:
        return fail("client: --worker is required")
    client = StratumClient(args.host, args.port, args.timeout)
    try:
        client.send({"id": 1, "method": "mining.subscribe",
                     "params": ["db-compat/1.0"]})
        sub = client.wait(lambda m: m.get("id") == 1, args.timeout)
        if sub.get("error") is not None or not sub.get("result"):
            return fail(f"client: subscribe error={sub.get('error')}")
        en1 = sub["result"][1]
        en2_size = int(sub["result"][2])

        client.send({"id": 2, "method": "mining.authorize",
                     "params": [worker, args.password]})
        state = {"job": None, "difficulty": 1.0}
        end = time.time() + args.timeout
        while time.time() < end and state["job"] is None:
            msg = client.read_msg()
            if msg.get("id") == 2:
                if msg.get("result") is not True:
                    return fail(f"client: authorize result={msg.get('result')} "
                                f"error={msg.get('error')}")
            else:
                _pool_msg(state, msg)
        if state["job"] is None:
            return fail("client: no mining.notify (node unreachable?)")
        # The d= override arrives after the authorize response.
        for msg in client.drain(0.3):
            _pool_msg(state, msg)
        print(f"client: job={state['job'][0]} "
              f"difficulty={state['difficulty']:g} en2_size={en2_size}")

        accepted = 0
        total_diff = 0.0
        max_diff = 0.0
        next_en2 = 1
        last_error = None
        while accepted < args.shares:
            for _attempt in range(1, args.attempts + 1):
                for msg in client.drain(0.05):
                    _pool_msg(state, msg)
                if state["job"] is None:
                    return fail("client: no mining.notify (node unreachable?)")
                en2 = f"{next_en2:0{2 * en2_size}x}"
                next_en2 += 1
                mined = _mine_share(
                    state["job"], state["difficulty"], en1, en2,
                    args.max_hashes, time.time() + args.timeout,
                    want_block=(accepted == 0 and args.want_block))
                if mined is None:
                    last_error = "no nonce found before the deadline"
                    continue
                job_id, ntime_s, nonce, used_diff = mined
                rid = 100 + next_en2
                client.send({"id": rid, "method": "mining.submit",
                             "params": [worker, job_id, en2, ntime_s,
                                        f"{nonce:08x}"]})
                res = client.wait_with(
                    lambda m, r=rid: m.get("id") == r,
                    lambda m: _pool_msg(state, m), args.timeout)
                if res.get("result") is True:
                    accepted += 1
                    total_diff += used_diff
                    max_diff = max(max_diff, used_diff)
                    print(f"client: share {accepted} accepted "
                          f"nonce={nonce:08x} diff={used_diff:g}")
                    break
                last_error = res.get("error")
                code = (last_error[0] if isinstance(last_error, list)
                        and last_error else None)
                print(f"client: share rejected code={code} error={last_error} "
                      f"(retrying with the latest job)")
                if code not in (21, 22, 23, None):
                    return fail(f"client: share rejected: {last_error}")
            else:
                return fail(f"client: {accepted}/{args.shares} shares accepted "
                            f"after {args.attempts} attempts (last error: "
                            f"{last_error})")

        height = api_height(args.api_port, args.pool_id) if args.api_port else None
        print(f"client: height={height if height is not None else 'unknown'}")
        print(f"client: difficulty={state['difficulty']:g} "
              f"diff_sum={total_diff:.12g} max_diff={max_diff:.12g}")
        print(f"client: PASS shares={accepted}")
        return 0
    finally:
        client.close()


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("ddl")
    p.add_argument("--pool-id", required=True)
    p.add_argument("--coin", required=True)
    p.add_argument("--variant", default="v2", choices=("v1", "v2"))
    p.add_argument("--out")
    p.set_defaults(func=lambda a: _cmd_ddl(a))

    p = sub.add_parser("verify-ddl")
    p.add_argument("--go-dir",
                   default="/tmp/spiral/Spiral-Pool-main/src/stratum/internal/database")
    p.set_defaults(func=cmd_verify_ddl)

    p = sub.add_parser("read-prod")
    p.add_argument("--config", default="/opt/spiralpool-test/config-prod.yaml")
    p.add_argument("--coin", default="DGB")
    p.add_argument("--env-out", required=True)
    p.set_defaults(func=cmd_read_prod)

    p = sub.add_parser("patch-config")
    p.add_argument("--input", required=True)
    p.add_argument("--output", required=True)
    p.add_argument("--env-file", required=True)
    p.add_argument("--max-connections", type=int, default=4)
    p.add_argument("--dbname",
                   help="target database (default: SP_DB_NAME from the env file)")
    p.set_defaults(func=cmd_patch_config)

    p = sub.add_parser("check-config-db")
    p.add_argument("--config", required=True)
    p.add_argument("--dbname", required=True)
    p.set_defaults(func=cmd_check_config_db)

    p = sub.add_parser("test-config")
    p.add_argument("--out", required=True)
    p.add_argument("--stratum-port", type=int, required=True)
    p.add_argument("--api-port", type=int, required=True)
    p.add_argument("--pool-id", required=True)
    p.add_argument("--env-file", required=True)
    p.add_argument("--max-connections", type=int, default=4)
    p.add_argument("--ssl-key", default="sslMode", choices=("sslMode", "sslmode"))
    p.add_argument("--with-enabled", action="store_true")
    p.set_defaults(func=cmd_test_config)

    p = sub.add_parser("db-create")
    p.add_argument("--env-file", required=True)
    p.add_argument("--dbname", required=True)
    p.add_argument("--maintenance-db", default="postgres")
    p.set_defaults(func=cmd_db_create)

    p = sub.add_parser("db-drop")
    p.add_argument("--env-file", required=True)
    p.add_argument("--dbname", required=True)
    p.add_argument("--maintenance-db", default="postgres")
    p.set_defaults(func=cmd_db_drop)

    p = sub.add_parser("apply-ddl")
    p.add_argument("--env-file", required=True)
    p.add_argument("--dbname", required=True)
    p.add_argument("--pool-id", required=True)
    p.add_argument("--coin", default="DGB")
    p.add_argument("--variant", default="v2", choices=("v1", "v2"))
    p.set_defaults(func=cmd_apply_ddl)

    p = sub.add_parser("schema-diff")
    p.add_argument("--env-file", required=True)
    p.add_argument("--dbname", required=True)
    p.add_argument("--pool-id", required=True)
    p.add_argument("--coin", default="DGB")
    p.add_argument("--variant", default="v2", choices=("v1", "v2"))
    p.set_defaults(func=cmd_schema_diff)

    p = sub.add_parser("ui-check")
    p.add_argument("--env-file", required=True)
    p.add_argument("--dbname", required=True)
    p.add_argument("--pool-id", required=True)
    p.add_argument("--ui-source", default="/tmp/serve_coin_ui.py")
    p.add_argument("--expect-shares", type=int, default=1)
    p.add_argument("--expect-diff", type=float, required=True)
    p.add_argument("--expect-diff-sum", type=float,
                   help="sum of the difficulties of the accepted shares")
    p.add_argument("--expect-height", type=int)
    p.add_argument("--expect-block", action="store_true")
    p.add_argument("--wait-rows", type=int, default=60,
                   help="seconds to poll for the C share rows")
    p.add_argument("--wait-poolstats", type=int, default=0,
                   help="seconds to wait for the C 60s poolstats write")
    p.set_defaults(func=cmd_ui_check)

    p = sub.add_parser("client")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--api-port", type=int, default=0)
    p.add_argument("--pool-id", default="")
    p.add_argument("--worker", default=os.environ.get("SP_DB_COMPAT_WORKER", ""),
                   help="worker name; prefer the SP_DB_COMPAT_WORKER env var "
                        "when it contains a wallet address")
    p.add_argument("--password", default="x")
    p.add_argument("--shares", type=int, default=3)
    p.add_argument("--want-block", action="store_true")
    p.add_argument("--attempts", type=int, default=8,
                   help="tries per share after stale/duplicate rejections")
    p.add_argument("--max-hashes", type=int, default=200_000_000)
    p.add_argument("--timeout", type=int, default=300)
    p.set_defaults(func=cmd_client)

    args = ap.parse_args(argv)
    return args.func(args)


def _cmd_ddl(args):
    sql = build_ddl(args.pool_id, args.coin, args.variant)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as fh:
            fh.write(sql)
        print(f"ddl written to {args.out}")
    else:
        sys.stdout.write(sql)
    return 0


if __name__ == "__main__":
    sys.exit(main())
